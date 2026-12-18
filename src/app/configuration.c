#include "configuration.h"
#include "broker/configured.h"
#include "broker/files.h"
#include "broker/model_pacing.h"
#include "broker/service.h"
#include "cli/diag.h"
#include "config/export.h"
#include "config/load.h"
#include "config/prepared.h"
#include "gpu_check.h"
#include "output.h"
#include "reactor/dispatch.h"
#include "reactor/syscalls.h"
#include "scene/box_tree.h"
#include "scene/presentation.h"
#include "scene/styles.h"
#include "scene/view.h"
#include "source/proof.h"
#include "system/epoch.h"
#include "system/paths.h"
#include "wallpaper.h"
#include "worker/supervisor.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <signal.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/pidfd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static void fatal_transport(int error)
{
    /* A broken reactor cannot prove an outstanding kernel borrow has ended.
     * Do not reclaim its buffers and continue in this process. */
    fprintf(stderr, "gaybar: configuration transport failed: %s (%d)\n",
            error >= -4095 ? strerror(-error) : "native error", error);
    _Exit(1);
}

static const char *shown_config_path(const struct gb_configuration_options *options)
{
    if (!options)
        return "<config>";
    if (options->display_path && *options->display_path)
        return options->display_path;
    return (options->path && *options->path) ? options->path : "<config>";
}

static uint8_t *read_origin_source_bounded(const struct gb_config_origin *origin, uint32_t limit,
                                           uint32_t *out_len)
{
    *out_len = 0;
    if (!origin || origin->directory < 0 || !origin->name || !*origin->name || !limit)
        return nullptr;
    int fd = openat(origin->directory, origin->name, O_RDONLY | O_CLOEXEC | O_NOCTTY);
    if (fd < 0)
        return nullptr;
    struct stat st = {};
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        (uint64_t)st.st_size > limit) {
        (void)close(fd);
        return nullptr;
    }
    size_t cap = (size_t)st.st_size;
    uint8_t *buf = malloc(cap);
    if (!buf) {
        (void)close(fd);
        return nullptr;
    }
    size_t got = 0;
    while (got < cap) {
        ssize_t n = read(fd, buf + got, cap - got);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n == 0)
            break;
        got += (size_t)n;
    }
    (void)close(fd);
    *out_len = (uint32_t)got;
    return buf;
}

static const char *hint_for_config_error(int code, const char *detail)
{
    if (detail) {
        if (strstr(detail, "presentation style property") ||
            strstr(detail, "style or typography") || strstr(detail, "box layout"))
            return "verify [theme] and style = { ... } property names and types";
        if (strstr(detail, "WebAssembly module"))
            return "use 'bundle:modules/<name>.wasm' or check the relative module path";
        if (strstr(detail, "exclusive_edge"))
            return "match 'exclusive_edge' to 'edge' or omit 'exclusive_edge' to follow 'edge'";
        if (strstr(detail, "container layout kind"))
            return "inline containers support layout = 'row', 'column', 'grid', 'overlay', "
                   "'scroll', 'triband', or 'fits'";
        if (strstr(detail, "missing "))
            return "ensure all Gaybar helper binaries are installed alongside libexec/gaybar";
        if (strstr(detail, "block grant seed"))
            return "verify 'seed' names an existing non-empty 512-byte-aligned image (e.g. "
                   "'bundle:workspace/workspace.ext4')";
    }
    if (code == -ENOENT && !detail)
        return "pass '--allow-missing-files' to 'gaybar check' if relative grant files are "
               "created at runtime";
    return nullptr;
}

static void report_span_error(const char *path, struct gb_bytes source, uint32_t start,
                              uint32_t end, int code, const char *detail)
{
    const char *msg = (detail && *detail) ? detail
                      : code >= -4095     ? strerror(-code)
                                          : "native error";
    const char *hint = hint_for_config_error(code, detail);
    if (!start && !end) {
        gb_diag_error("%s: %s", path ? path : "<config>", msg);
        if (hint)
            gb_diag_tip("%s", hint);
        return;
    }
    gb_diag_span(path, source, start, end, msg, hint);
}

static void report_node_error(const char *path, const struct gb_declarations *d, uint32_t node_id,
                              int code, const char *detail)
{
    uint32_t start = 0, end = 0;
    if (d && node_id != GB_SCHEMA_NONE) {
        struct gb_config_value v = {};
        if (!gb_config_get(gb_declarations_input(d), node_id, &v)) {
            start = v.start;
            end = v.end;
        }
    }
    report_span_error(path, d ? gb_declarations_source(d) : (struct gb_bytes){}, start, end, code,
                      detail);
}

struct file_probe {
    struct gb_event_sink sink;
    struct gb_reactor *reactor;
    uint64_t owner;
    gb_source source;
    gb_ticket ticket;
    struct statx stx;
    int fd, error;
    bool done;
};

static int probe_event(void *ctx, const struct gb_io_event *e)
{
    struct file_probe *p = ctx;
    if (e->owner != p->owner || e->ticket != p->ticket || (e->flags & IORING_CQE_F_MORE))
        return -EPROTO;
    if (e->result < 0) {
        p->error = e->result;
    } else if (p->fd < 0 && !p->source) {
        int r = gb_reactor_take_descriptor(p->reactor, p->owner, p->ticket, &p->fd);
        if (r < 0)
            return r;
    }
    p->ticket = 0;
    p->done = true;
    return gb_reactor_retire(p->reactor, p->owner, e->ticket);
}

static int drive_until(struct gb_reactor *r, struct gb_services *services, struct gb_worker *worker,
                       const bool *done, uint64_t end)
{
    while (!*done) {
        int work = 0;
        if (worker) {
            int w = gb_worker_progress(worker);
            if (w < 0)
                return w;
            work |= w > 0;
        }
        if (services) {
            int s = gb_services_progress(services);
            if (s < 0)
                return s;
            struct gb_service_result sr;
            while ((s = gb_services_next(services, &sr)) > 0) {
                work = 1;
                int ack = gb_services_ack(services, sr.owner, sr.capability, sr.operation);
                if (ack < 0)
                    return ack;
            }
            if (s < 0)
                return s;
        }
        if (*done)
            break;
        uint64_t now;
        int rc = gb_sys_monotonic(&now);
        if (rc < 0)
            return rc;
        if (now >= end)
            return -ETIMEDOUT;
        uint64_t wait = work ? 0 : end;
        if (services && wait) {
            rc = gb_services_wait_deadline(services, wait, &wait);
            if (rc < 0)
                return rc;
        }
        struct gb_io_event events[32];
        size_t count = 0;
        rc = gb_reactor_poll(r, events, 32, wait, &count);
        for (size_t i = 0; i < count; ++i) {
            int d = gb_event_dispatch(&events[i]);
            if (d < 0)
                fatal_transport(d);
        }
        if (rc < 0)
            fatal_transport(rc);
    }
    return 0;
}

static int check_deadline(uint64_t duration, uint64_t *deadline)
{
    uint64_t now;
    int error = gb_sys_monotonic(&now);
    if (error)
        return error;
    return ckd_add(deadline, now, duration) || *deadline == UINT64_MAX ? -EOVERFLOW : 0;
}

static int check_wallpaper(struct gb_reactor *ring, uint64_t owner, struct gb_bytes plan, int dir,
                           bool allow_missing, uint64_t deadline)
{
    int child = gb_wall_probe_start(plan, dir, allow_missing);
    if (child < 0)
        return child;
    struct file_probe probe = {.sink = {probe_event}, .reactor = ring, .owner = owner, .fd = -1};
    int r = gb_reactor_source_adopt(ring, owner, child, &probe.source);
    if (!r)
        r = gb_reactor_watch(ring, owner, probe.source, POLLIN, false, &probe, &probe.ticket);
    if (!r)
        r = drive_until(ring, nullptr, nullptr, &probe.done, deadline);
    if (!r)
        r = probe.error;
    if (r) {
        int pidfd = child;
        if (probe.source && gb_reactor_source_borrow(ring, owner, probe.source, &pidfd))
            fatal_transport(-ESTALE);
        (void)pidfd_send_signal(pidfd, SIGKILL, nullptr, 0);
        if (probe.ticket && drive_until(ring, nullptr, nullptr, &probe.done, UINT64_MAX))
            fatal_transport(-EIO);
    }
    if (probe.source && gb_reactor_source_take(ring, owner, probe.source, &child))
        fatal_transport(-ESTALE);
    siginfo_t status = {};
    while (waitid(P_PIDFD, (id_t)child, &status, WEXITED) < 0) {
        if (errno == EINTR)
            continue;
        if (!r)
            r = -errno;
        break;
    }
    (void)close(child);
    return r ? r : status.si_code == CLD_EXITED ? -status.si_status : -EIO;
}

static int open_verified_file(struct gb_reactor *r, uint64_t owner, gb_source dir_source,
                              const struct gb_file_requirement *req, uint64_t end, int *out_fd,
                              struct statx *out_stx)
{
    *out_fd = -1;
    struct file_probe p = {
        .sink = {probe_event}, .reactor = r, .owner = owner, .fd = -1, .done = false};
    struct open_how how = req->how;
    int rc = gb_reactor_openat2(r, owner, dir_source, req->path, &how, true, &p, &p.ticket);
    if (rc < 0)
        return rc;
    rc = drive_until(r, nullptr, nullptr, &p.done, end);
    if (rc < 0) {
        gb_ticket cancel = 0;
        bool canceled = false;
        if (p.ticket && !gb_reactor_cancel(r, owner, p.ticket, &p, &cancel)) {
            while (p.ticket) {
                struct gb_io_event ev[16];
                size_t n = 0;
                if (gb_reactor_poll(r, ev, 16, UINT64_MAX, &n) < 0)
                    fatal_transport(-EIO);
                for (size_t i = 0; i < n; ++i) {
                    if (ev[i].ticket == cancel) {
                        if (gb_reactor_retire(r, owner, cancel) < 0)
                            fatal_transport(-EIO);
                        cancel = 0;
                    } else if (gb_event_dispatch(&ev[i]) < 0) {
                        fatal_transport(-EIO);
                    }
                }
            }
            while (cancel) {
                struct gb_io_event ev[16];
                size_t n = 0;
                if (gb_reactor_poll(r, ev, 16, UINT64_MAX, &n) < 0)
                    fatal_transport(-EIO);
                for (size_t i = 0; i < n; ++i)
                    if (ev[i].ticket == cancel) {
                        if (gb_reactor_retire(r, owner, cancel) < 0)
                            fatal_transport(-EIO);
                        cancel = 0;
                    } else if (gb_event_dispatch(&ev[i]) < 0) {
                        fatal_transport(-EIO);
                    }
            }
            canceled = true;
        }
        if (!canceled && p.ticket)
            fatal_transport(rc);
        if (p.fd >= 0)
            (void)close(p.fd);
        return rc;
    }
    if (p.error < 0)
        return p.error;
    rc = gb_reactor_source_adopt(r, owner, p.fd, &p.source);
    if (rc < 0) {
        (void)close(p.fd);
        return rc;
    }
    p.fd = -1;
    p.done = false;
    rc = gb_reactor_statx(r, owner, p.source, "", AT_EMPTY_PATH, gb_file_stat_mask(req->kind),
                          &p.stx, &p, &p.ticket);
    if (rc < 0) {
        if (gb_reactor_source_release(r, owner, p.source) < 0)
            fatal_transport(-EIO);
        return rc;
    }
    rc = drive_until(r, nullptr, nullptr, &p.done, end);
    if (rc < 0)
        fatal_transport(rc);
    if (!p.error) {
        struct gb_file_stamp stamp = {};
        p.error = gb_file_stamp(&p.stx, req->kind, &stamp);
    }
    if (p.error < 0) {
        if (gb_reactor_source_release(r, owner, p.source) < 0)
            fatal_transport(-EIO);
        return p.error;
    }
    rc = gb_reactor_source_take(r, owner, p.source, out_fd);
    if (rc < 0) {
        if (gb_reactor_source_release(r, owner, p.source) < 0)
            fatal_transport(-EIO);
        return rc;
    }
    if (out_stx)
        *out_stx = p.stx;
    return 0;
}

bool gb_bundle_immutable(const char *bundle)
{
#ifdef GAYBAR_NIX_BUNDLE_PATH
    return bundle && !strcmp(bundle, GAYBAR_NIX_BUNDLE_PATH);
#else
    (void)bundle;
    return false;
#endif
}

static int check_asset(struct gb_source_proof *proof, struct gb_reactor *r, uint64_t owner,
                       const char *preparer, int directory, int *source, uint64_t size,
                       uint64_t end)
{
    int result = gb_source_proof_begin(proof, r, owner, preparer, *source, directory,
                                       GB_SOURCE_CAPTURE, INT64_MAX, end, nullptr, nullptr);
    while (!result) {
        struct gb_content_id id;
        int snapshot;
        result = gb_source_proof_poll(proof, &id, &snapshot);
        if (result > 0) {
            if (id.size != size) {
                close(snapshot);
                return -ESTALE;
            }
            close(*source);
            *source = snapshot;
            return 0;
        }
        if (result < 0)
            break;
        struct gb_io_event events[8];
        size_t count;
        int rc = gb_reactor_poll(r, events, 8, end, &count);
        if (rc < 0)
            return rc;
        for (size_t i = 0; i < count; ++i)
            if ((rc = gb_event_dispatch(&events[i])) < 0)
                fatal_transport(rc);
        if (!count)
            return -ETIMEDOUT;
    }
    return result;
}

static void close_asset_proof(struct gb_source_proof *proof, struct gb_reactor *r)
{
    while (proof->worker) {
        int rc = gb_source_proof_close(proof, proof->deadline, proof->pending);
        if (rc < 0)
            fatal_transport(rc);
        if (!proof->worker)
            break;
        struct gb_io_event events[8];
        size_t count;
        if ((rc = gb_reactor_poll(r, events, 8, UINT64_MAX, &count)) < 0)
            fatal_transport(rc);
        for (size_t i = 0; i < count; ++i)
            if ((rc = gb_event_dispatch(&events[i])) < 0)
                fatal_transport(rc);
    }
}

static int compile_provider_module(struct gb_reactor *r, uint64_t epoch, const char *compiler_path,
                                   int source_fd, int cache_fd, const struct gb_wasm_limits *limits,
                                   uint64_t end, struct gb_wasm_error *wasm_err)
{
    int artifact =
        memfd_create("gaybar-preflight-aot", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    if (artifact < 0)
        return -errno;
    struct gb_worker *worker = nullptr;
    int rc = gb_worker_start_compiler(&worker, r, epoch, compiler_path, source_fd, artifact,
                                      cache_fd, limits, end, false);
    bool ready = false, closed = false;
    int status = rc;
    if (worker) {
        while (!closed) {
            int w = gb_worker_progress(worker);
            if (w < 0)
                fatal_transport(w);
            struct gb_worker_notice n;
            while ((w = gb_worker_next(worker, &n)) > 0) {
                if (n.kind == GB_WORKER_NOTICE_READY) {
                    ready = true;
                    if (n.status) {
                        status = n.status;
                        if (wasm_err)
                            *wasm_err = n.diagnostic;
                    }
                    int sd = gb_worker_shutdown(worker, end);
                    if (sd < 0 && gb_worker_abort(worker, sd) < 0)
                        fatal_transport(sd);
                } else if (n.kind == GB_WORKER_NOTICE_FAILED) {
                    if (!status)
                        status = n.status ? n.status : -EPIPE;
                    int ab = gb_worker_abort(worker, status);
                    if (ab < 0)
                        fatal_transport(ab);
                } else if (n.kind == GB_WORKER_NOTICE_CLOSED) {
                    closed = true;
                    if (!ready && !status)
                        status = n.status ? n.status : -ECHILD;
                }
            }
            if (w < 0)
                fatal_transport(w);
            if (closed)
                break;
            struct gb_io_event events[32];
            size_t count = 0;
            /* The worker owns its deadline and wakes this reactor on expiry. */
            int polled = gb_reactor_poll(r, events, 32, UINT64_MAX, &count);
            for (size_t i = 0; i < count; ++i)
                if (gb_event_dispatch(&events[i]) < 0)
                    fatal_transport(-EIO);
            if (polled < 0)
                fatal_transport(polled);
        }
        if (gb_worker_destroy(&worker) < 0)
            fatal_transport(-EIO);
    }
    (void)close(artifact);
    return status;
}

static int check_helper(const char *member, int mode, char **out_path)
{
    char *p = nullptr;
    int r = gb_bundle_path(member, &p);
    if (r < 0)
        return r;
    if (access(p, mode) < 0) {
        r = -errno;
        free(p);
        return r;
    }
    if (out_path)
        *out_path = p;
    else
        free(p);
    return 0;
}

static int validate_box_kinds(const struct gb_declarations *d, const struct gb_box_tree *tree,
                              const struct gb_view_snapshot *snap, uint32_t *bad_source)
{
    const struct gb_view_topology *topo = gb_view_snapshot_topology(snap);
    const struct gb_view_node *vnodes = gb_view_topology_nodes(topo);
    const struct gb_style_sheet *sheet = gb_box_tree_styles(tree);
    uint64_t n = gb_box_tree_count(tree);
    for (uint64_t i = 0; i < n; ++i) {
        struct gb_box_node bn;
        int r = gb_box_tree_node(tree, i, &bn);
        if (r < 0)
            return r;
        uint32_t def = gb_view_node_definition(&vnodes[bn.view]);
        if (bn.kind != GB_VIEW_ROW && bn.kind != GB_VIEW_COLUMN && bn.kind != GB_VIEW_GRID &&
            bn.kind != GB_VIEW_OVERLAY && bn.kind != GB_VIEW_SCROLL && bn.kind != GB_VIEW_TRIBAND &&
            bn.kind != GB_VIEW_FITS && bn.kind != GB_VIEW_TEXT && bn.kind != GB_VIEW_IMAGE &&
            bn.kind != GB_VIEW_PROVIDER) {
            *bad_source = gb_declarations_node(d, def)->source;
            return -ENOTSUP;
        }
        if (bn.kind == GB_VIEW_TRIBAND && bn.children > 3) {
            *bad_source = gb_declarations_node(d, def)->source;
            return -EINVAL;
        }
        const struct gb_box_profile *bp = gb_style_sheet_box_at(sheet, bn.profile);
        if (bp && gb_box_ext_validate(&bp->ext) < 0) {
            *bad_source = gb_declarations_node(d, def)->source;
            return -EINVAL;
        }
    }
    return 0;
}

static int validate_cascade_on_snapshot(struct gb_declarations *d, struct gb_view_snapshot *snap,
                                        const uint32_t *layers, uint32_t layer_count, size_t budget,
                                        uint32_t *err_node, const char **err_detail)
{
    struct gb_style_engine *engine = nullptr;
    struct gb_style_sheet *sheet = nullptr;
    struct gb_box_tree *tree = nullptr;
    struct gb_presentation_program *pres = nullptr;
    struct gb_style_error serr = {};
    int r = gb_style_engine_create(&engine, d, layers, layer_count, budget);
    if (r < 0) {
        *err_detail = "style cascade engine admission failed";
        goto out;
    }
    r = gb_style_sheet_prepare(engine, snap, &sheet, &serr);
    if (r < 0) {
        *err_node = serr.value != GB_SCHEMA_NONE ? serr.value : serr.usage;
        *err_detail = "invalid style or typography declaration";
        goto out;
    }
    r = gb_box_tree_prepare(sheet, budget, &tree, &serr);
    if (r < 0) {
        *err_node = serr.value != GB_SCHEMA_NONE ? serr.value : serr.usage;
        *err_detail = "invalid box layout declaration";
        goto out;
    }
    r = validate_box_kinds(d, tree, snap, err_node);
    if (r < 0) {
        *err_detail = r == -ENOTSUP
                          ? "unsupported container layout kind in scene preflight"
                          : "invalid container layout or box extension in scene preflight";
        goto out;
    }
    r = gb_presentation_program_create(&pres, tree, snap, budget, &serr);
    if (r < 0) {
        *err_node = serr.value != GB_SCHEMA_NONE ? serr.value : serr.usage;
        *err_detail = "unsupported or invalid presentation style property";
        goto out;
    }
out:
    gb_presentation_program_release(pres);
    gb_box_tree_release(tree);
    gb_style_sheet_release(sheet);
    gb_style_engine_destroy(&engine);
    gb_view_snapshot_release(snap);
    return r;
}

static int preflight_view_cascade(struct gb_declarations *d, struct gb_view_program *vprog,
                                  uint32_t view_index, bool popup,
                                  struct gb_epoch_allocator *epochs,
                                  const struct gb_view_input *inputs, uint32_t input_count,
                                  const uint32_t *layers, uint32_t layer_count, size_t budget,
                                  uint32_t build_err_node, uint32_t cascade_err_node,
                                  uint32_t *err_node, const char **err_detail)
{
    struct gb_view_state *vstate = nullptr;
    int r = popup ? gb_view_state_create_popup(&vstate, vprog, view_index, epochs, budget,
                                               (struct gb_view_row){})
                  : gb_view_state_create(&vstate, vprog, view_index, epochs, budget);
    if (!r)
        r = gb_view_state_begin(vstate, inputs, input_count);
    while (r == 0 && gb_view_state_busy(vstate))
        r = gb_view_state_progress(vstate, 1024);
    if (r < 0) {
        struct gb_view_error sverr = gb_view_state_error(vstate);
        gb_view_state_destroy(&vstate);
        *err_node = sverr.source != GB_SCHEMA_NONE ? sverr.source : build_err_node;
        *err_detail = popup ? "popup view instantiation failed during preflight"
                            : "view instantiation failed during preflight";
        return r;
    }
    *err_node = cascade_err_node;
    *err_detail = nullptr;
    r = validate_cascade_on_snapshot(d, gb_view_state_snapshot(vstate), layers, layer_count, budget,
                                     err_node, err_detail);
    gb_view_state_destroy(&vstate);
    return r;
}

struct preflight_counts {
    uint32_t providers, helpers, grants, views, cascades;
};

static int preflight_configuration(const struct gb_configuration_options *options,
                                   const struct gb_config_origin *origin,
                                   struct gb_reactor *reactor, struct gb_declarations *d,
                                   struct preflight_counts *counts)
{
    *counts = (struct preflight_counts){};
    const char *shown = shown_config_path(options);
    struct gb_source_proof asset_proof = {};
    char *preparer = nullptr, *compiler = nullptr, *resolver = nullptr, *pixels = nullptr,
         *bundle_root = nullptr;
    char temp_cache_dir[] = "/tmp/gaybar-preflight-aot-XXXXXX";
    bool temp_cache = false;
    int cache_fd = -1, bundle_fd = -1, config_fd = -1;
    gb_source bundle_src = 0, config_src = 0;
    uint64_t dir_epoch = 10;
    struct gb_services *services = nullptr;
    struct gb_epoch_allocator epochs = {};
    struct gb_pacing pacing = {};
    bool pacing_ready = false;
    struct gb_view_program *vprog = nullptr;
    int r = 0;

    struct gb_bytes wallpaper = gb_declarations_wallpaper(d);
    uint32_t nprov = gb_declarations_provider_count(d);
    bool has_outputs = gb_declarations_output_count(d) != 0;
    if (wallpaper.length) {
        uint64_t end;
        r = check_deadline(options->timeout_ns, &end);
        if (!r)
            r = check_wallpaper(reactor, dir_epoch, wallpaper, origin->directory,
                                options->allow_missing_files, end);
        if (r) {
            report_node_error(shown, d, GB_SCHEMA_NONE, r, "wallpaper image preflight failed");
            goto done;
        }
        ++counts->helpers;
    }
    if (nprov) {
        r = check_helper("gaybar-compiler", X_OK, &compiler);
        if (!r)
            r = check_helper("gaybar-worker", X_OK, nullptr);
        if (!r)
            r = check_helper("gaybar-prepare", X_OK, &preparer);
        if (r < 0) {
            report_node_error(shown, d, GB_SCHEMA_NONE, r, "missing provider worker binary");
            goto done;
        }
        counts->helpers += 3;
    }

    const struct gb_decl_runtime *rt = gb_declarations_runtime(d);
    if (has_outputs &&
        (rt->renderer == GB_RENDERER_GRAPHITE_VULKAN || rt->renderer == GB_RENDERER_AUTO)) {
        r = check_helper("gaybar-gpu-prepare", X_OK, nullptr);
        if (r < 0) {
            report_node_error(shown, d, GB_SCHEMA_NONE, r,
                              "missing gaybar-gpu-prepare for skia-graphite-vulkan renderer");
            goto done;
        }
        ++counts->helpers;
    }
    if (has_outputs &&
        (rt->renderer == GB_RENDERER_SOFTWARE_SDR || rt->renderer == GB_RENDERER_AUTO)) {
        r = check_helper("gaybar-render", X_OK, nullptr);
        if (r < 0) {
            report_node_error(shown, d, GB_SCHEMA_NONE, r,
                              "missing gaybar-render for skia-software-sdr renderer");
            goto done;
        }
        ++counts->helpers;
    }

    bool need_tcp = false, need_pixels = false, need_calendar = false, need_keyboard = false;
    for (uint32_t i = 0; i < nprov; ++i) {
        const struct gb_decl_provider_plan *plan = gb_declarations_provider_plan(d, i);
        if (plan->limits.capabilities & GB_WASM_CAP_CALENDAR)
            need_calendar = true;
        for (uint32_t j = 0; j < plan->grant_count; ++j) {
            const struct gb_decl_grant *g = gb_declarations_provider_grant(d, i, j);
            if (g->kind == GB_GRANT_IMAGE_DECODE)
                need_pixels = true;
            else if (g->kind == GB_GRANT_STREAM) {
                const struct gb_decl_stream *st = gb_declarations_stream(d, i, j);
                const char *sname = gb_declarations_stream_name(d, i, j);
                if (st && (st->kind == GB_DECL_TCP || gb_stream_is_auto(st, sname)))
                    need_tcp = true;
            }
        }
    }
    for (uint32_t i = 0; i < gb_declarations_output_count(d); ++i)
        if (gb_declarations_output(d, i)->keyboard)
            need_keyboard = true;
    for (uint32_t i = 0; i < gb_declarations_view_count(d); ++i)
        if (gb_declarations_view(d, i)->text_input)
            need_keyboard = true;
    for (uint32_t i = 0; i < gb_declarations_action_count(d); ++i) {
        const struct gb_decl_action *act = gb_declarations_action(d, i);
        if (!gb_action_is_popup(act) && act->trigger == GB_TRIGGER_KEY)
            need_keyboard = true;
    }

    if (need_tcp) {
        if ((r = check_helper("gaybar-resolve", X_OK, &resolver)) < 0) {
            report_node_error(shown, d, GB_SCHEMA_NONE, r,
                              "missing gaybar-resolve for TCP stream grant");
            goto done;
        }
        ++counts->helpers;
    }
    if (need_pixels) {
        if ((r = check_helper("gaybar-pixels", X_OK, &pixels)) < 0) {
            report_node_error(shown, d, GB_SCHEMA_NONE, r,
                              "missing gaybar-pixels for image-decode grant");
            goto done;
        }
        ++counts->helpers;
    }
    if (need_calendar) {
        if ((r = check_helper("libgaybar-civil.so", R_OK, nullptr)) < 0) {
            report_node_error(shown, d, GB_SCHEMA_NONE, r,
                              "missing libgaybar-civil.so for bar.calendar import");
            goto done;
        }
        ++counts->helpers;
    }
    if (need_keyboard) {
        if ((r = check_helper("gaybar-keyboard", X_OK, nullptr)) < 0) {
            report_node_error(shown, d, GB_SCHEMA_NONE, r,
                              "missing gaybar-keyboard for keyboard/text-input surface");
            goto done;
        }
        ++counts->helpers;
    }

    if (nprov > 0) {
        if ((r = check_helper("libgaybar-codegen.so", R_OK, nullptr)) < 0) {
            report_node_error(shown, d, GB_SCHEMA_NONE, r,
                              "missing libgaybar-codegen.so AOT compiler backend");
            goto done;
        }
        ++counts->helpers;
        if ((r = gb_bundle_path(".", &bundle_root)) < 0)
            goto done;
        bundle_fd = open(bundle_root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (bundle_fd < 0) {
            r = -errno;
            goto done;
        }
        if (origin && origin->directory >= 0) {
            config_fd = openat(origin->directory, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (config_fd < 0) {
                r = -errno;
                goto done;
            }
        }
        cache_fd = gb_user_aot_cache();
        if (cache_fd == -EINVAL || cache_fd == -ENOENT) {
            if (!mkdtemp(temp_cache_dir)) {
                r = -errno;
                goto done;
            }
            temp_cache = true;
            cache_fd = open(temp_cache_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
            if (cache_fd < 0) {
                r = -errno;
                goto done;
            }
        } else if (cache_fd < 0) {
            r = cache_fd;
            report_node_error(shown, d, GB_SCHEMA_NONE, r,
                              "AOT cache directory is not private to this user");
            goto done;
        }

        if ((r = gb_reactor_source_adopt(reactor, dir_epoch, bundle_fd, &bundle_src)) < 0)
            goto done;
        bundle_fd = -1;
        if (config_fd >= 0) {
            if ((r = gb_reactor_source_adopt(reactor, dir_epoch, config_fd, &config_src)) < 0)
                goto done;
            config_fd = -1;
        }

        gb_epoch_init(&epochs, 100);
        uint64_t pacing_epoch = 0;
        if ((r = gb_epoch_reserve(&epochs, 1, &pacing_epoch)) < 0 ||
            (r = gb_pacing_init(&pacing, pacing_epoch)) < 0)
            goto done;
        pacing_ready = true;
        if ((r = gb_services_create(&services, reactor)) < 0)
            goto done;

        const uint64_t service_budget = UINT64_C(1) << 26;
        for (uint32_t i = 0; i < nprov; ++i) {
            const struct gb_decl_provider *prov = gb_declarations_provider(d, i);
            const struct gb_decl_provider_plan *plan = gb_declarations_provider_plan(d, i);
            if (plan->service_bytes > service_budget) {
                r = -ENOSPC;
                report_node_error(shown, d, prov->source, r,
                                  "provider service grants exceed per-instance service budget");
                goto done;
            }
            uint64_t budget = options->timeout_ns, prov_end;
            if (!options->timeout_explicit && plan->limits.startup_timeout_ns)
                budget = plan->limits.startup_timeout_ns;
            if ((r = check_deadline(budget, &prov_end)))
                goto done;

            uint64_t first_epoch = 0;
            if ((r = gb_epoch_reserve(&epochs, 8 + plan->grant_count, &first_epoch)) < 0)
                goto done;
            uint64_t owner_epoch = first_epoch + 1;
            struct gb_service_owner_lease lease = {};
            if ((r = gb_services_owner_hold(services, owner_epoch, &lease)) < 0)
                goto done;

            for (uint32_t j = 0; j < plan->grant_count && !r; ++j) {
                const struct gb_decl_grant *g = gb_declarations_provider_grant(d, i, j);
                gb_capability cap = 0;
                uint64_t grant_source = first_epoch + 4 + j;
                if (!gb_decl_file_grant(g->kind) && g->kind != GB_GRANT_TIMER &&
                    g->kind != GB_GRANT_STREAM && g->kind != GB_GRANT_BUS &&
                    g->kind != GB_GRANT_CLOCK && g->kind != GB_GRANT_FRAME &&
                    g->kind != GB_GRANT_IMAGE_DECODE) {
                    r = -EOPNOTSUPP;
                    report_node_error(shown, d, g->source, r,
                                      "unsupported native grant capability kind");
                    break;
                }
                if (g->kind == GB_GRANT_CLOCK) {
                    if (g->clock.allocation_bytes > SIZE_MAX)
                        r = -EOVERFLOW;
                    else
                        r = gb_services_grant_clock_formatted(services, owner_epoch, &epochs,
                                                              (size_t)g->clock.allocation_bytes,
                                                              g->clock.formatting, &cap);
                } else if (g->kind == GB_GRANT_BUS) {
                    struct gb_bus_grant_plan bplan = {};
                    uint32_t bus_err = g->source;
                    r = gb_configured_parse_bus_grant(d, g, plan->limits.input_bytes, true, &bplan,
                                                      &bus_err);
                    if (r < 0) {
                        report_node_error(shown, d, bus_err, r, nullptr);
                        break;
                    }
                    r = gb_configured_grant_bus_plan(&bplan, reactor, dir_epoch, config_src,
                                                     bundle_src, services, owner_epoch,
                                                     grant_source, &cap);
                } else if (g->kind == GB_GRANT_FRAME) {
                    struct gb_frame_options fopt = {(size_t)g->frame.allocation_bytes,
                                                    g->frame.result_bytes};
                    r = gb_services_grant_frame(services, owner_epoch, &pacing, &epochs, &fopt,
                                                &cap);
                } else if (g->kind == GB_GRANT_IMAGE_DECODE) {
                    const struct gb_decl_image *img = gb_declarations_image(d, i, j);
                    if (!img || img->allocation_bytes > SIZE_MAX) {
                        r = -EOVERFLOW;
                    } else {
                        struct gb_image_options iopt = {
                            .allocation_bytes = (size_t)img->allocation_bytes,
                            .worker_bytes = img->worker_bytes,
                            .timeout_ns = img->timeout_ns,
                            .files = img->files,
                            .chunk_bytes = img->chunk_bytes,
                            .theme = gb_declarations_image_theme(d, i, j),
                            .theme_dirs = gb_declarations_image_theme_dirs(d, i, j)};
                        r = gb_services_grant_image(services, owner_epoch, grant_source, pixels,
                                                    &iopt, &cap);
                    }
                } else if (g->kind == GB_GRANT_TIMER) {
                    r = gb_services_grant_timer(services, owner_epoch, g->timer.minimum_ns, &cap);
                } else if (g->kind == GB_GRANT_STREAM) {
                    const struct gb_decl_stream *st = gb_declarations_stream(d, i, j);
                    const char *sname = gb_declarations_stream_name(d, i, j);
                    r = gb_configured_grant_stream_target(
                        g, st, sname, reactor, dir_epoch, config_src, bundle_src, resolver, &epochs,
                        services, owner_epoch, grant_source, &cap);
                } else if (gb_decl_file_grant(g->kind)) {
                    struct gb_file_requirement req = gb_file_requirement(d, i, j);
                    const char *file_err_detail = nullptr;
                    gb_source base = req.location == GB_PATH_ABSOLUTE ? 0
                                     : req.location == GB_PATH_BUNDLE ? bundle_src
                                                                      : config_src;
                    if (req.location != GB_PATH_ABSOLUTE && !base) {
                        r = -EBADF;
                    } else {
                        int ffd = -1;
                        struct statx stx = {};
                        r = open_verified_file(reactor, base ? dir_epoch : first_epoch, base, &req,
                                               prov_end, &ffd, &stx);
                        if (r == -ENOENT && req.location != GB_PATH_BUNDLE &&
                            g->kind == GB_GRANT_BLOCK && g->writable && g->file.seed_length > 0) {
                            const char *seed_path = gb_declarations_file_seed_path(d, i, j);
                            enum gb_path_location seed_loc = g->file.seed_location;
                            gb_source seed_base = seed_loc == GB_PATH_ABSOLUTE ? 0
                                                  : seed_loc == GB_PATH_BUNDLE ? bundle_src
                                                                               : config_src;
                            if (!seed_path || (seed_loc != GB_PATH_ABSOLUTE && !seed_base)) {
                                r = -EBADF;
                                req.origin = g->file.seed_source;
                            } else {
                                struct gb_file_requirement seed_req = {
                                    .path = seed_path,
                                    .how = {.flags = O_RDONLY | O_CLOEXEC | O_NONBLOCK |
                                                     O_NOFOLLOW | O_NOCTTY,
                                            .resolve =
                                                RESOLVE_NO_MAGICLINKS |
                                                (seed_loc == GB_PATH_ABSOLUTE ? 0
                                                                              : RESOLVE_BENEATH)},
                                    .origin = g->file.seed_source,
                                    .location = seed_loc,
                                    .kind = GB_GRANT_BLOCK};
                                int seed_fd = -1;
                                struct statx seed_stx = {};
                                r = open_verified_file(reactor, seed_base ? dir_epoch : first_epoch,
                                                       seed_base, &seed_req, prov_end, &seed_fd,
                                                       &seed_stx);
                                if (!r) {
                                    (void)close(seed_fd);
                                } else if (r == -ENOENT && seed_loc != GB_PATH_BUNDLE &&
                                           options->allow_missing_files) {
                                    r = 0;
                                } else {
                                    req.origin = g->file.seed_source;
                                    file_err_detail = "cannot open block grant seed image";
                                }
                            }
                        } else if (r == -ENOENT && req.location != GB_PATH_BUNDLE &&
                                   (options->allow_missing_files ||
                                    (prov->start == GB_START_DEMAND &&
                                     req.location == GB_PATH_CONFIG &&
                                     (g->kind == GB_GRANT_BLOCK || g->kind == GB_GRANT_ASSET)))) {
                            r = 0;
                        } else if (!r) {
                            if (g->kind == GB_GRANT_BLOCK) {
                                struct gb_block_info binfo = {stx.stx_size, g->file.max_bytes,
                                                              g->writable};
                                r = gb_services_grant_prepared_block(services, owner_epoch, ffd,
                                                                     &binfo, grant_source, &cap);
                            } else if (g->kind == GB_GRANT_ASSET) {
                                if (!(g->location == GB_PATH_BUNDLE &&
                                      gb_bundle_immutable(bundle_root)))
                                    r = check_asset(&asset_proof, reactor, dir_epoch, preparer,
                                                    cache_fd, &ffd, stx.stx_size, prov_end);
                                if (!r)
                                    r = gb_services_grant_prepared_asset(
                                        services, owner_epoch, ffd, stx.stx_size, g->file.max_bytes,
                                        grant_source, &cap);
                            } else {
                                r = gb_services_grant_prepared_snapshot(services, owner_epoch, ffd,
                                                                        g->file.max_bytes,
                                                                        grant_source, &cap);
                            }
                            if (r < 0)
                                (void)close(ffd);
                        }
                    }
                    if (r < 0) {
                        report_node_error(shown, d, req.origin, r, file_err_detail);
                        break;
                    }
                }
                if (r < 0) {
                    report_node_error(shown, d, g->source, r, nullptr);
                    break;
                }
                ++counts->grants;
            }

            if (!r) {
                struct gb_file_requirement mreq = gb_file_requirement(d, i, UINT32_MAX);
                gb_source base = mreq.location == GB_PATH_ABSOLUTE ? 0
                                 : mreq.location == GB_PATH_BUNDLE ? bundle_src
                                                                   : config_src;
                int mfd = -1;
                r = (mreq.location != GB_PATH_ABSOLUTE && !base)
                        ? -EBADF
                        : open_verified_file(reactor, base ? dir_epoch : first_epoch + 2, base,
                                             &mreq, prov_end, &mfd, nullptr);
                if (r < 0) {
                    report_node_error(shown, d, prov->module, r,
                                      "cannot open provider WebAssembly module");
                } else {
                    struct gb_wasm_limits wlimits = {.stack_bytes = plan->limits.stack_bytes,
                                                     .max_memory_pages = plan->limits.memory_pages,
                                                     .max_input_bytes = plan->limits.input_bytes,
                                                     .max_output_bytes = plan->limits.output_bytes,
                                                     .capabilities = plan->limits.capabilities,
                                                     .address_bytes = plan->limits.address_bytes,
                                                     .icu_bytes = plan->limits.icu_bytes,
                                                     .calendar_work = plan->limits.calendar_work};
                    struct gb_wasm_error werr = {};
                    r = compile_provider_module(reactor, first_epoch + 3, compiler, mfd, cache_fd,
                                                &wlimits, prov_end, &werr);
                    (void)close(mfd);
                    if (r < 0) {
                        const char *detail = werr.detail[0] ? werr.detail
                                             : r == -ETIMEDOUT
                                                 ? "provider AOT compilation timed out"
                                                 : "provider AOT compilation failed";
                        report_node_error(shown, d, prov->module, r, detail);
                    } else {
                        ++counts->providers;
                    }
                }
            }

            if (gb_services_owner_revoke(&lease) < 0)
                fatal_transport(-EIO);
            for (;;) {
                bool active = false, drained = false;
                if (gb_services_progress(services) < 0 ||
                    gb_services_owner_state(&lease, &active, &drained) < 0)
                    fatal_transport(-EIO);
                struct gb_service_result sr;
                int s;
                while ((s = gb_services_next(services, &sr)) > 0)
                    if (gb_services_ack(services, sr.owner, sr.capability, sr.operation) < 0)
                        fatal_transport(-EIO);
                if (s < 0)
                    fatal_transport(s);
                if (drained)
                    break;
                struct gb_io_event ev[32];
                size_t n = 0;
                uint64_t wait = UINT64_MAX;
                if (gb_services_wait_deadline(services, wait, &wait) < 0)
                    fatal_transport(-EIO);
                if (gb_reactor_poll(reactor, ev, 32, wait, &n) < 0)
                    fatal_transport(-EIO);
                for (size_t k = 0; k < n; ++k)
                    if (gb_event_dispatch(&ev[k]) < 0)
                        fatal_transport(-EIO);
            }
            if (gb_services_owner_release(&lease) < 0)
                fatal_transport(-EIO);
            if (r < 0)
                goto done;
        }
    }

    if (!has_outputs && !gb_declarations_view_count(d) && !gb_declarations_action_count(d))
        goto done;
    /* Scene, view program, style cascade, box tree, presentation & surface preflight. */
    struct gb_epoch_allocator scene_epochs = {};
    gb_epoch_init(&scene_epochs, 1);
    struct gb_view_error verr = {};
    r = gb_view_program_create(&vprog, d, options->budget, &verr);
    if (r < 0) {
        report_node_error(shown, d, verr.source, r, "view program source relocation failed");
        goto done;
    }

    uint32_t src_count = gb_view_program_sources(vprog);
    struct gb_view_input *empty_inputs =
        src_count ? calloc(src_count, sizeof(*empty_inputs)) : nullptr;
    if (src_count && !empty_inputs) {
        r = -ENOMEM;
        goto done;
    }

    uint32_t theme_layers[1];
    uint32_t theme_count = 0;
    if (rt->theme != GB_SCHEMA_NONE)
        theme_layers[theme_count++] = rt->theme;

    uint32_t nviews = gb_declarations_view_count(d);
    for (uint32_t i = 0; i < nviews; ++i) {
        const struct gb_decl_view *vd = gb_declarations_view(d, i);
        if (vd->requires_row)
            continue;
        uint32_t err_node = vd->source;
        const char *err_detail = nullptr;
        r = preflight_view_cascade(d, vprog, i, false, &scene_epochs, empty_inputs, src_count,
                                   theme_layers, theme_count, options->budget, vd->source,
                                   vd->source, &err_node, &err_detail);
        if (r < 0) {
            free(empty_inputs);
            report_node_error(shown, d, err_node, r, err_detail);
            goto done;
        }
        ++counts->views;
        ++counts->cascades;
    }

    /* Validate per-output style cascades and surface geometry contracts. */
    uint32_t nout = gb_declarations_output_count(d);
    for (uint32_t i = 0; i < nout; ++i) {
        const struct gb_decl_output *rule = gb_declarations_output(d, i);
        if (rule->style == GB_SCHEMA_NONE)
            continue;
        uint32_t target_view = rule->view;
        if (target_view == GB_SCHEMA_NONE) {
            struct gb_bytes rule_bar = gb_declarations_output_bar(d, i);
            for (uint32_t j = 0; j < nout; ++j) {
                const struct gb_decl_output *other = gb_declarations_output(d, j);
                struct gb_bytes other_bar = gb_declarations_output_bar(d, j);
                if (other->view != GB_SCHEMA_NONE && other_bar.length == rule_bar.length &&
                    (!rule_bar.length || !memcmp(other_bar.data, rule_bar.data, rule_bar.length))) {
                    target_view = other->view;
                }
            }
        }
        if (target_view == GB_SCHEMA_NONE)
            continue;
        uint32_t layers[2];
        uint32_t lcount = 0;
        if (rt->theme != GB_SCHEMA_NONE)
            layers[lcount++] = rt->theme;
        layers[lcount++] = rule->style;
        uint32_t err_node = rule->style;
        const char *err_detail = nullptr;
        r = preflight_view_cascade(d, vprog, target_view, false, &scene_epochs, empty_inputs,
                                   src_count, layers, lcount, options->budget, rule->style,
                                   rule->style, &err_node, &err_detail);
        if (r < 0) {
            free(empty_inputs);
            report_node_error(shown, d, err_node, r, err_detail);
            goto done;
        }
        ++counts->cascades;
    }

    /* Validate popup target views declared on actions. */
    uint32_t nactions = gb_declarations_action_count(d);
    for (uint32_t i = 0; i < nactions; ++i) {
        const struct gb_decl_action *act = gb_declarations_action(d, i);
        if (!gb_action_is_popup(act))
            continue;
        uint32_t pview = act->provider & ~GB_ACTION_POPUP;
        uint32_t err_node = act->source;
        const char *err_detail = nullptr;
        r = preflight_view_cascade(d, vprog, pview, true, &scene_epochs, empty_inputs, src_count,
                                   theme_layers, theme_count, options->budget, act->source,
                                   gb_declarations_view(d, pview)->source, &err_node, &err_detail);
        if (r < 0) {
            free(empty_inputs);
            report_node_error(shown, d, err_node, r, err_detail);
            goto done;
        }
        ++counts->cascades;
    }

    /* Validate surface geometry and policy for every distinct declared bar on default output
     * when not resolving a specific identity, or on the requested output identity. */
    struct gb_bytes *bars = nullptr;
    uint32_t bar_count = 0;
    if (gb_declarations_output_count(d) > 0) {
        r = gb_output_bars(d, options->bar_filter, &bars, &bar_count);
        if (r == -ENOENT && !options->resolve && !options->winners)
            r = 0;
        if (r < 0) {
            free(empty_inputs);
            goto done;
        }
        struct gb_glob_workspace *ws = nullptr;
        for (uint32_t k = 0; k < bar_count; ++k) {
            struct gb_output_effective eff = {};
            int res =
                gb_declarations_resolve(d, bars[k], &options->output, &ws, options->budget, &eff);
            if (res == -ENOENT) {
                gb_output_effective_destroy(&eff);
                continue;
            }
            if (res < 0) {
                r = res;
                gb_output_effective_destroy(&eff);
                report_node_error(shown, d, GB_SCHEMA_NONE, r,
                                  "output declaration resolution failed");
                break;
            }
            if (eff.visible) {
                struct gb_surface_config scfg = {};
                r = gb_output_surface_config(&eff, &scfg);
                if (r < 0) {
                    uint32_t bad_rule = eff.winners[GB_WIN_EDGE] != GB_SCHEMA_NONE
                                            ? eff.winners[GB_WIN_EDGE]
                                            : eff.winners[GB_WIN_VIEW];
                    if (eff.exclusive_mode &&
                        !(eff.present &
                          (eff.exclusive_mode == 1 ? GB_OUTPUT_HEIGHT : GB_OUTPUT_WIDTH)) &&
                        eff.winners[GB_WIN_EXCLUSIVE] != GB_SCHEMA_NONE) {
                        bad_rule = eff.winners[GB_WIN_EXCLUSIVE];
                    }
                    uint32_t bad_node = bad_rule != GB_SCHEMA_NONE
                                            ? gb_declarations_output(d, bad_rule)->source
                                            : GB_SCHEMA_NONE;
                    report_node_error(shown, d, bad_node, r,
                                      "output surface geometry or exclusive_edge policy rejected");
                    gb_output_effective_destroy(&eff);
                    break;
                }
                if (eff.style_count > 0) {
                    uint32_t *slayers = malloc((size_t)eff.style_count * sizeof(*slayers));
                    if (!slayers) {
                        r = -ENOMEM;
                        gb_output_effective_destroy(&eff);
                        break;
                    }
                    for (uint32_t s = 0; s < eff.style_count; ++s)
                        slayers[s] = eff.styles[s].source;
                    uint32_t vsrc = gb_declarations_view(d, eff.view)->source;
                    uint32_t err_node = vsrc;
                    const char *err_detail = nullptr;
                    r = preflight_view_cascade(d, vprog, eff.view, false, &scene_epochs,
                                               empty_inputs, src_count, slayers, eff.style_count,
                                               options->budget, vsrc, vsrc, &err_node, &err_detail);
                    free(slayers);
                    if (r < 0) {
                        report_node_error(shown, d, err_node, r, err_detail);
                        gb_output_effective_destroy(&eff);
                        break;
                    }
                }
            }
            gb_output_effective_destroy(&eff);
        }
        gb_glob_workspace_destroy(&ws);
        free(bars);
    }
    free(empty_inputs);

done:
    close_asset_proof(&asset_proof, reactor);
    gb_view_program_release(vprog);
    if (services && gb_services_destroy(&services) < 0)
        fatal_transport(-EIO);
    if (pacing_ready && gb_pacing_finish(&pacing) < 0)
        fatal_transport(-EIO);
    if (config_src && gb_reactor_source_release(reactor, dir_epoch, config_src) < 0)
        fatal_transport(-EIO);
    if (bundle_src && gb_reactor_source_release(reactor, dir_epoch, bundle_src) < 0)
        fatal_transport(-EIO);
    if (config_fd >= 0)
        (void)close(config_fd);
    if (bundle_fd >= 0)
        (void)close(bundle_fd);
    if (cache_fd >= 0)
        (void)close(cache_fd);
    if (temp_cache) {
        int tfd = open(temp_cache_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (tfd >= 0) {
            DIR *dir = fdopendir(tfd);
            if (dir) {
                struct dirent *ent;
                while ((ent = readdir(dir)) != nullptr) {
                    if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, ".."))
                        continue;
                    (void)unlinkat(dirfd(dir), ent->d_name, 0);
                }
                (void)closedir(dir);
            } else {
                (void)close(tfd);
            }
        }
        (void)rmdir(temp_cache_dir);
    }
    free(bundle_root);
    free(pixels);
    free(resolver);
    free(preparer);
    free(compiler);
    return r;
}

static void print_selector(FILE *out, const struct gb_rule_selector *sel)
{
    static const char *const keys[4] = {"name", "description", "make", "model"};
    fprintf(out, "outputs[%u] (%s", sel->rule, gb_specificity_name(sel->specificity));
    bool first = true;
    for (unsigned i = 0; i < 4; ++i) {
        if (!sel->patterns[i].data)
            continue;
        fprintf(out, "%s%s=\"", first ? " match: " : ", ", keys[i]);
        fwrite(sel->patterns[i].data, 1, sel->patterns[i].length, out);
        fputc('"', out);
        first = false;
    }
    fputc(')', out);
}

static void print_effective_value(FILE *out, const struct gb_declarations *d,
                                  const struct gb_output_effective *eff, uint32_t slot)
{
    static const char *const edges[] = {"top", "right", "bottom", "left"};
    static const char *const excl_edges[] = {"auto", "top", "right", "bottom", "left"};
    static const char *const input_regions[] = {"auto", "full", "none", "interactive"};
    static const char *const layers[] = {"background", "bottom", "top", "overlay"};
    static const char *const keyboards[] = {"none", "exclusive", "on-demand"};
    static const char *const colors[] = {"sdr-managed", "hdr-managed", "compositor-default",
                                         "auto"};
    switch (slot) {
    case GB_WIN_VIEW: {
        struct gb_config_value v = {};
        if (!gb_config_get(gb_declarations_input(d), gb_declarations_view(d, eff->view)->source,
                           &v)) {
            fputc('\'', out);
            fwrite(v.key.data, 1, v.key.length, out);
            fputc('\'', out);
        }
        break;
    }
    case GB_WIN_EDGE:
        fputs(eff->edge < 4 ? edges[eff->edge] : "top", out);
        break;
    case GB_WIN_LAYER:
        fputs(eff->layer < 4 ? layers[eff->layer] : "top", out);
        break;
    case GB_WIN_KEYBOARD:
        fputs(eff->keyboard < 3 ? keyboards[eff->keyboard] : "none", out);
        break;
    case GB_WIN_WIDTH:
        if (eff->present & GB_OUTPUT_WIDTH)
            fprintf(out, "%.9g", eff->width);
        else
            fputs("auto", out);
        break;
    case GB_WIN_HEIGHT:
        if (eff->present & GB_OUTPUT_HEIGHT)
            fprintf(out, "%.9g", eff->height);
        else
            fputs("auto (32)", out);
        break;
    case GB_WIN_EXCLUSIVE:
        if (eff->exclusive_mode == 1)
            fputs("\"height\"", out);
        else if (eff->exclusive_mode == 2)
            fputs("\"width\"", out);
        else if (eff->exclusive_mode == 3)
            fputs("\"auto\"", out);
        else
            fprintf(out, "%.9g", eff->exclusive_zone);
        break;
    case GB_WIN_MARGIN:
        fprintf(out, "[%.9g, %.9g, %.9g, %.9g]", eff->margin[0], eff->margin[1], eff->margin[2],
                eff->margin[3]);
        break;
    case GB_WIN_VISIBLE:
        fputs(eff->visible ? "true" : "false", out);
        break;
    case GB_WIN_COLOR:
        fputs(eff->color_policy < 4 ? colors[eff->color_policy] : "unknown", out);
        break;
    case GB_WIN_SCALE:
        if (eff->scale)
            fprintf(out, "%.17g", gb_scale_factor(eff->scale));
        else
            fputs("compositor", out);
        break;
    case GB_WIN_UI_SCALE:
        if (eff->ui_scale)
            fprintf(out, "%.17g", gb_scale_factor(eff->ui_scale));
        else
            fputs("auto", out);
        break;
    case GB_WIN_RENDER_NODE:
        if (eff->node_paths[0].length)
            fwrite(eff->node_paths[0].data, 1, eff->node_paths[0].length, out);
        else
            fputs("auto", out);
        break;
    case GB_WIN_SAMPLE_NODE:
        if (eff->node_paths[1].length)
            fwrite(eff->node_paths[1].data, 1, eff->node_paths[1].length, out);
        else
            fputs("auto", out);
        break;
    case GB_WIN_CONFIGURE_TIMEOUT:
        if (eff->configure_timeout_ns)
            fprintf(out, "%" PRIu64 " ns", eff->configure_timeout_ns);
        else
            fputs("unlimited", out);
        break;
    case GB_WIN_AUTOHIDE:
        fputs(eff->autohide_enabled ? "true" : "false", out);
        break;
    case GB_WIN_REVEAL_DELAY:
        fprintf(out, "%" PRIu64 " ns", eff->reveal_ns);
        break;
    case GB_WIN_HIDE_DELAY:
        fprintf(out, "%" PRIu64 " ns", eff->hide_ns);
        break;
    case GB_WIN_EXCLUSIVE_EDGE:
        fputs(eff->exclusive_edge < 5 ? excl_edges[eff->exclusive_edge] : "auto", out);
        break;
    case GB_WIN_INPUT_REGION:
        fputs(eff->input_region < 4 ? input_regions[eff->input_region] : "auto", out);
        break;
    case GB_WIN_MIGRATION:
        if (eff->migration_mode == GB_MIGRATE_TARGET && eff->migration_target.length)
            fwrite(eff->migration_target.data, 1, eff->migration_target.length, out);
        else if (eff->migration_mode == GB_MIGRATE_FALLBACK)
            fputs("fallback", out);
        else
            fputs("none", out);
        break;
    default:
        break;
    }
}

static int print_winners_table(const char *path, const struct gb_declarations *d,
                               const struct gb_output_effective *eff, size_t budget)
{
    struct gb_line_index lines = {};
    int r = gb_line_index_init(&lines, gb_declarations_source(d), budget);
    if (r < 0)
        return r;
    puts("Winning declarations:");
    for (uint32_t slot = 0; slot < GB_WIN_COUNT; ++slot) {
        struct gb_output_winner w = {};
        if ((r = gb_output_winner_inspect(eff, slot, &w)) < 0)
            goto out;
        printf("  %-21s = ", w.field);
        print_effective_value(stdout, d, eff, slot);
        if (!w.from_rule) {
            puts("  <- default");
            continue;
        }
        struct gb_source_span span = {};
        if ((r = gb_line_index_locate(&lines, w.field_start, w.field_end, &span)) < 0)
            goto out;
        fputs("  <- ", stdout);
        print_selector(stdout, &w.rule);
        printf(" @ %s:%u:%u-%u:%u (%u-%u)\n", path, span.start.line, span.start.column,
               span.end.line, span.end.column, w.field_start, w.field_end);
    }
    if (eff->style_count > 0) {
        printf("Style cascade (%u %s, weak to strong):\n", eff->style_count,
               eff->style_count == 1 ? "layer" : "layers");
        for (uint32_t i = 0; i < eff->style_count; ++i) {
            struct gb_style_layer_info sinfo = {};
            if ((r = gb_output_style_inspect(eff, i, &sinfo)) < 0)
                goto out;
            struct gb_source_span span = {};
            if ((r = gb_line_index_locate(&lines, sinfo.start, sinfo.end, &span)) < 0)
                goto out;
            printf("  [%u] ", i);
            if (sinfo.is_theme)
                fputs("theme", stdout);
            else {
                print_selector(stdout, &sinfo.rule);
                fputs(".style", stdout);
            }
            printf(" @ %s:%u:%u-%u:%u (%u-%u)\n", path, span.start.line, span.start.column,
                   span.end.line, span.end.column, sinfo.start, sinfo.end);
        }
    }
out:
    gb_line_index_destroy(&lines);
    return r;
}

static int configuration_at(const struct gb_configuration_options *options,
                            const struct gb_config_origin *origin, struct gb_declarations **out)
{
    if (!options || !options->path || !options->input_limit ||
        options->input_limit > UINT32_MAX - 8 || !options->budget || !options->timeout_ns ||
        (options->bar.length && !options->bar.data))
        return -EINVAL;
    const char *shown = shown_config_path(options);
    char *executable = nullptr;
    struct gb_reactor *r = nullptr;
    struct gb_config_load *load = nullptr;
    struct gb_declarations *d = nullptr;
    int result = gb_bundle_path("gaybar-configure", &executable);
    if (result < 0)
        goto done;
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic = {};
    result = gb_reactor_create(&r, &config, &diagnostic);
    if (result < 0) {
        gb_diag_ring_refusal("check", &diagnostic);
        goto done;
    }
    uint64_t end;
    if ((result = check_deadline(options->timeout_ns, &end)))
        goto done;
    struct gb_config_load_spec spec = {origin, executable, options->budget, options->input_limit};
    result = gb_config_load_start(&load, r, 1, &spec, end);
    if (result)
        goto done;
    for (;;) {
        int work = gb_config_load_progress(load);
        if (work < 0)
            fatal_transport(work);
        struct gb_configuration_result prepared;
        int got = gb_config_load_take(load, &prepared);
        if (got < 0)
            fatal_transport(got);
        if (got) {
            result = prepared.error.error;
            d = prepared.declarations;
            if (result) {
                uint32_t src_len = 0;
                uint8_t *src_buf =
                    read_origin_source_bounded(origin, options->input_limit, &src_len);
                report_span_error(shown, (struct gb_bytes){src_buf, src_len}, prepared.error.start,
                                  prepared.error.end, result,
                                  prepared.error.message[0] ? prepared.error.message : nullptr);
                free(src_buf);
            }
        }
        if (gb_config_load_closed(load))
            break;
        struct gb_io_event events[32];
        size_t count;
        int polled =
            gb_reactor_poll(r, events, 32, work ? 0 : gb_config_load_deadline(load), &count);
        for (size_t i = 0; i < count; ++i) {
            int dispatched = gb_event_dispatch(&events[i]);
            if (dispatched)
                fatal_transport(dispatched);
        }
        if (polled < 0)
            fatal_transport(polled);
    }
    if (!result && !out) {
        struct preflight_counts counts = {};
        if (!options->no_preflight)
            result = preflight_configuration(options, origin, r, d, &counts);
        if (!result) {
            if (options->builtin_default) {
                gb_diag_note("no user config found in XDG paths; verified built-in default "
                             "configuration (run 'gaybar init' to create "
                             "~/.config/gaybar/config.kdl)");
            }
            printf("Declaration structure valid: %u providers, %u views, %u nodes, %u output "
                   "rules; %zu retained bytes.\n",
                   gb_declarations_provider_count(d), gb_declarations_view_count(d),
                   gb_declarations_node_count(d), gb_declarations_output_count(d),
                   gb_declarations_allocation(d));
            if (options->resolve || options->winners) {
                struct gb_glob_workspace *workspace = nullptr;
                struct gb_output_effective effective = {};
                result = gb_declarations_resolve(d, options->bar, &options->output, &workspace,
                                                 options->budget, &effective);
                if (!result) {
                    struct gb_config_value view;
                    int value =
                        gb_config_get(gb_declarations_input(d),
                                      gb_declarations_view(d, effective.view)->source, &view);
                    if (value)
                        abort();
                    fputs("Resolved bar '", stdout);
                    fwrite(options->bar.data, 1, options->bar.length, stdout);
                    fputs("': view '", stdout);
                    fwrite(view.key.data, 1, view.key.length, stdout);
                    static const char *const edges[] = {"top", "right", "bottom", "left"};
                    printf("', edge %s, height %.9g, width %.9g, raster scale ",
                           edges[effective.edge], effective.height, effective.width);
                    if (effective.scale)
                        printf("%.17g", gb_scale_factor(effective.scale));
                    else
                        fputs("compositor", stdout);
                    fputs(", ui scale ", stdout);
                    if (effective.ui_scale)
                        printf("%.17g", gb_scale_factor(effective.ui_scale));
                    else
                        fputs("auto", stdout);
                    if (effective.configure_timeout_ns)
                        printf(", first configure timeout %llu ns",
                               (unsigned long long)effective.configure_timeout_ns);
                    else
                        fputs(", unlimited first configure wait", stdout);
                    printf(", %u style layers.\n", effective.style_count);
                    if (!options->no_winners)
                        result = print_winners_table(shown, d, &effective, options->budget);
                } else {
                    gb_diag_error("no output rules matched bar '%.*s' on '%.*s'",
                                  (int)options->bar.length, (const char *)options->bar.data,
                                  (int)options->output.name.length,
                                  (const char *)options->output.name.data);
                }
                gb_output_effective_destroy(&effective);
                gb_glob_workspace_destroy(&workspace);
            }
            if (!result) {
                if (!options->no_preflight) {
                    printf("Preflight valid: %u/%u providers AOT-compiled, %u grants admitted, "
                           "%u views and %u style cascades verified (%u bundle helpers).\n",
                           counts.providers, gb_declarations_provider_count(d), counts.grants,
                           counts.views, counts.cascades, counts.helpers);
                } else {
                    puts("Module, service-grant and renderer preflight was skipped "
                         "(--no-preflight).");
                }
            }
        }
    }
done:
    int destroyed = gb_config_load_destroy(&load);
    if (destroyed)
        fatal_transport(destroyed);
    if (r) {
        destroyed = gb_reactor_destroy(&r);
        if (destroyed < 0)
            fatal_transport(destroyed);
    }
    if (!result && out) {
        *out = d;
        d = nullptr;
    }
    gb_declarations_destroy(&d);
    free(executable);
    return !result && !out && (fflush(stdout) == EOF || ferror(stdout)) ? -EIO : result;
}
int gb_load_configuration_at(const struct gb_configuration_options *options,
                             const struct gb_config_origin *origin, struct gb_declarations **out)
{
    return out && origin ? configuration_at(options, origin, out) : -EINVAL;
}
static int configuration(const struct gb_configuration_options *options,
                         struct gb_declarations **out)
{
    if (!options)
        return -EINVAL;
    struct gb_config_origin origin = {};
    int r = gb_config_origin_open(&origin, options->path);
    if (r < 0) {
        gb_diag_error("cannot open configuration file '%s': %s (%d)", shown_config_path(options),
                      r >= -4095 ? strerror(-r) : "path error", r);
        return r;
    }
    r = configuration_at(options, &origin, out);
    gb_config_origin_close(&origin);
    return r;
}
int gb_check_configuration(const struct gb_configuration_options *options)
{
    if (!options || !options->gpu_buffers)
        return configuration(options, nullptr);
    struct gb_declarations *d = nullptr;
    int r = gb_load_configuration(options, &d);
    if (!r) {
        if (!options->no_preflight) {
            struct gb_config_origin origin = {};
            r = gb_config_origin_open(&origin, options->path);
            if (!r) {
                struct gb_ring_config cfg = gb_ring_default_config();
                struct gb_ring_diagnostic diag = {};
                struct gb_reactor *ring = nullptr;
                r = gb_reactor_create(&ring, &cfg, &diag);
                if (r < 0) {
                    gb_diag_ring_refusal("check", &diag);
                } else {
                    struct preflight_counts counts = {};
                    r = preflight_configuration(options, &origin, ring, d, &counts);
                    if (gb_reactor_destroy(&ring) < 0)
                        fatal_transport(-EIO);
                }
            }
            gb_config_origin_close(&origin);
        }
        if (!r)
            r = gb_check_gpu_buffers(options, d);
    }
    gb_declarations_destroy(&d);
    return r;
}
int gb_load_configuration(const struct gb_configuration_options *options,
                          struct gb_declarations **out)
{
    return out ? configuration(options, out) : -EINVAL;
}
