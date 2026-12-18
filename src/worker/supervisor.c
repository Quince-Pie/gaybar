#include "protocol/key.h"
#include "reactor/syscalls.h"
#include "supervisor_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/pidfd.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static thread_local unsigned char owner_cookie;

const void *gb_worker__owner_cookie(void)
{
    return &owner_cookie;
}

static int group_progress_internal(struct gb_worker_group *g);
static void group_enqueue(struct gb_worker_group *g, struct gb_worker *w);
static void group_dequeue(struct gb_worker_group *g, struct gb_worker *w);
static void group_fail_all(struct gb_worker_group *g, int reason);

static void close_resource(int *descriptor)
{
    int fd = *descriptor;
    *descriptor = -1;
    if (fd >= 0)
        (void)close(fd); /* Linux consumes close errors; never retry a reused FD. */
}
static void discard_response_resource(struct gb_worker *worker)
{
    close_resource(&worker->response_fd);
    worker->resource_announced = false;
    worker->output_announced = false;
}
static void end_input_borrow(struct gb_worker *worker)
{
    close_resource(&worker->outgoing_fd);
    if (worker->input) {
        worker->input->phase = INPUT_DONE;
        worker->input->worker = nullptr;
        worker->input->frame = nullptr;
        worker->input->frame_bytes = 0;
        worker->input = nullptr;
    }
    worker->prefix = worker->body = nullptr;
    worker->prefix_length = worker->body_length = 0;
}

static int dispatch_worker(void *context, const struct gb_io_event *event)
{
    return gb_worker_accept(context, event);
}

static int owned(const struct gb_worker *worker)
{
    if (!worker)
        return -EINVAL;
    return worker->owner != &owner_cookie ? -EXDEV : worker->notifying ? -EBUSY : 0;
}

static void notify_parent(struct gb_worker *worker)
{
    if (worker->notify) {
        worker->notifying = true;
        worker->notify(worker->notify_context);
        worker->notifying = false;
    }
}
int gb_worker_observe(struct gb_worker *worker, void (*notify)(void *), void *context)
{
    int r = owned(worker);
    if (r)
        return r;
    worker->notify = notify;
    worker->notify_context = context;
    notify_parent(worker);
    return 0;
}
int gb_worker_allocation(const struct gb_worker *worker, size_t *bytes)
{
    int r = owned(worker);
    if (r || !bytes)
        return r ? r : -EINVAL;
    size_t total;
    if (ckd_add(&total, sizeof(*worker), worker->transmit_capacity) ||
        ckd_add(&total, total, worker->output_capacity))
        return -EOVERFLOW;
    *bytes = total;
    return 0;
}
int gb_worker_resolver_storage(uint32_t max_output, size_t *bytes)
{
    if (!bytes || !max_output)
        return -EINVAL;
    return ckd_add(bytes,
                   sizeof(struct gb_worker) + GB_WORKER_HEADER_BYTES + GB_WORKER_LIMIT_BYTES + 8,
                   max_output < 264 ? 264 : max_output)
               ? -EOVERFLOW
               : 0;
}
int gb_worker_preparer_storage(uint32_t max_output, size_t *bytes)
{
    /* Descriptor receive/control fields are embedded in gb_worker. Neither
     * native role gathers a borrowed invocation into its transmit allocation. */
    return gb_worker_resolver_storage(max_output, bytes);
}

static void abort_worker(struct gb_worker *worker, int reason, bool notify)
{
    if (worker->phase == CLOSED)
        return;
    close_resource(&worker->incoming_fd);
    if (worker->phase == REPLY)
        discard_response_resource(worker); /* Complete frame, but its input was not retired. */
    if (reason && !worker->reason) {
        worker->reason = reason;
        worker->failure_pending = notify;
    }
    worker->phase = ABORTING;
}

static int reap(struct gb_worker *worker)
{
    if (worker->reaped)
        return 0;
    siginfo_t info = {};
    struct rusage usage = {};
    /* Linux's fifth waitid argument preserves accounting for this exact child;
     * process-wide RUSAGE_CHILDREN would mix cache priming with measured jobs. */
    if (syscall(SYS_waitid, P_PIDFD, (id_t)worker->pidfd, &info, WEXITED | WNOHANG, &usage) < 0) {
        if (errno != ECHILD)
            return -errno;
        /* Someone violated the exclusive-reaper contract. The pidfd still
         * prevents signaling a reused PID, but the exit status is unavailable. */
        worker->reaped = true;
        abort_worker(worker, -ECHILD, true);
        return 0;
    }
    if (info.si_pid) {
        worker->exit_code = info.si_code;
        worker->exit_status = info.si_status;
        worker->usage = (struct gb_worker_usage){
            .user_us = (uint64_t)usage.ru_utime.tv_sec * 1000000 + (uint64_t)usage.ru_utime.tv_usec,
            .system_us =
                (uint64_t)usage.ru_stime.tv_sec * 1000000 + (uint64_t)usage.ru_stime.tv_usec,
            .peak_rss_kib = (uint64_t)usage.ru_maxrss,
            .available = true};
        worker->reaped = true;
    }
    return 0;
}

static void finish_if_drained(struct gb_worker *worker)
{
    if (worker->phase == CLOSED || !worker->reaped || (!worker->eof && worker->phase != ABORTING))
        return;
    for (unsigned i = 0; i < OP_COUNT; ++i)
        if (worker->operations[i].ticket || worker->operations[i].cancellation)
            return;
    if (!worker->reason && !worker->signaled &&
        (worker->exit_code != CLD_EXITED || worker->exit_status)) {
        worker->reason = -ECHILD;
        worker->failure_pending = true;
    }
    worker->phase = CLOSED;
    worker->closed_pending = true;
}

static int cancel_operation(struct gb_worker *worker, enum operation_kind kind)
{
    struct operation *operation = &worker->operations[kind];
    if (!operation->ticket || operation->cancel_sent)
        return 0;
    int result = gb_reactor_cancel(worker->reactor, worker->epoch, operation->ticket, worker,
                                   &operation->cancellation);
    if (!result)
        operation->cancel_sent = true;
    return result;
}

static bool replies_with_resources(const struct gb_worker *worker)
{
    return worker->image == GB_WORKER_PREPARER || worker->image == GB_WORKER_FILE_PREPARER ||
           worker->image == GB_WORKER_RENDERER || worker->image == GB_WORKER_GPU ||
           worker->image == GB_WORKER_GRAPHITE || worker->image == GB_WORKER_CONFIGURATION;
}
static int arm_receive(struct gb_worker *worker)
{
    struct operation *operation = &worker->operations[RECEIVE];
    if (operation->ticket || worker->eof || worker->phase == REPLY ||
        worker->phase == DEVICE_NOTICE)
        return 0;
    uint8_t *bytes = worker->receiving_body ? worker->output : worker->header_bytes;
    uint32_t length = worker->receiving_body ? worker->incoming.length : GB_WORKER_HEADER_BYTES;
    uint32_t remaining = length - worker->received;
    if (remaining > IO_CHUNK_BYTES)
        remaining = IO_CHUNK_BYTES;
    bool accept = replies_with_resources(worker) && worker->phase != STARTING &&
                  worker->incoming_fd < 0 &&
                  (!worker->receiving_body || worker->incoming.type == GB_WORKER_RESOURCE);
    gb_rights_prepare(&worker->receive, bytes + worker->received, remaining, accept);
    return gb_reactor_message(worker->reactor, worker->epoch, worker->socket_source, GB_IO_RECVMSG,
                              &worker->receive.message, 0, worker, &operation->ticket);
}

static int arm_transmit(struct gb_worker *worker)
{
    struct operation *operation = &worker->operations[TRANSMIT];
    if (operation->ticket || worker->transmitted == worker->transmit_length)
        return 0;
    size_t remaining = worker->transmit_length - worker->transmitted;
    uint32_t length = remaining > IO_CHUNK_BYTES ? IO_CHUNK_BYTES : (uint32_t)remaining;
    if (!worker->transmitted && worker->outgoing_fd >= 0) {
        worker->send_resource.vector = (struct iovec){worker->transmit, length};
        memset(worker->send_resource.control, 0, sizeof(worker->send_resource.control));
        worker->send_message =
            (struct msghdr){.msg_iov = &worker->send_resource.vector,
                            .msg_iovlen = 1,
                            .msg_control = worker->send_resource.control,
                            .msg_controllen = sizeof(worker->send_resource.control)};
        struct cmsghdr *rights = CMSG_FIRSTHDR(&worker->send_message);
        rights->cmsg_level = SOL_SOCKET;
        rights->cmsg_type = SCM_RIGHTS;
        rights->cmsg_len = CMSG_LEN(sizeof(worker->outgoing_fd));
        memcpy(CMSG_DATA(rights), &worker->outgoing_fd, sizeof(worker->outgoing_fd));
        return gb_reactor_message(worker->reactor, worker->epoch, worker->socket_source,
                                  GB_IO_SENDMSG, &worker->send_message, 0, worker,
                                  &operation->ticket);
    }
    if (worker->input) {
        struct gb_worker_input *input = worker->input;
        if (input->frame && input->count <= 1)
            return gb_reactor_io(worker->reactor, worker->epoch, worker->socket_source, GB_IO_SEND,
                                 input->frame + worker->transmitted, length, 0, MSG_NOSIGNAL,
                                 worker, &operation->ticket);
        struct iovec *vectors =
            input->count <= 2 ? worker->send_vectors : input->spans + input->capacity;
        uint32_t vector_limit = input->count <= 2 ? 3 : GB_WORKER_GATHER_VECTORS;
        uint32_t count = 0, left = length;
        size_t position = worker->transmitted;
        if (!input->frame && position < GB_WORKER_HEADER_BYTES) {
            uint32_t n = GB_WORKER_HEADER_BYTES - (uint32_t)position;
            if (n > left)
                n = left;
            vectors[count++] = (struct iovec){worker->transmit + position, n};
            position += n;
            left -= n;
        }
        /* The cursor advances only past bytes acknowledged by a CQE. A short
         * send resumes inside that span; old spans are never rescanned. */
        while (worker->input_index < input->count) {
            size_t bytes = input->frame && !worker->input_index
                               ? input->frame_bytes
                               : input->spans[worker->input_index].iov_len;
            if (position - worker->input_start < bytes)
                break;
            worker->input_start += bytes;
            ++worker->input_index;
        }
        uint32_t at = worker->input_index;
        size_t start = worker->input_start;
        while (left && at < input->count && count < vector_limit) {
            struct iovec span = input->frame && !at
                                    ? (struct iovec){input->frame, input->frame_bytes}
                                    : input->spans[at];
            ++at;
            size_t offset = position - start;
            size_t n = span.iov_len - offset;
            if (n > left)
                n = left;
            vectors[count++] = (struct iovec){(uint8_t *)span.iov_base + offset, n};
            position += n;
            left -= (uint32_t)n;
            start += span.iov_len;
        }
        if (!count)
            return -EPROTO;
        worker->send_message = (struct msghdr){.msg_iov = vectors, .msg_iovlen = count};
        return gb_reactor_message(worker->reactor, worker->epoch, worker->socket_source,
                                  GB_IO_SENDMSG, &worker->send_message, 0, worker,
                                  &operation->ticket);
    }
    if (worker->prefix_length || worker->body_length) {
        const uint8_t *parts[] = {worker->transmit, worker->prefix, worker->body};
        uint32_t sizes[] = {GB_WORKER_HEADER_BYTES, worker->prefix_length, worker->body_length};
        size_t offset = worker->transmitted;
        uint32_t left = length, count = 0;
        for (unsigned i = 0; i < 3 && left; ++i) {
            if (offset >= sizes[i]) {
                offset -= sizes[i];
                continue;
            }
            uint32_t n = sizes[i] - (uint32_t)offset;
            if (n > left)
                n = left;
            worker->send_vectors[count++] = (struct iovec){(void *)(parts[i] + offset), n};
            offset = 0;
            left -= n;
        }
        if (left || !count)
            return -EPROTO;
        worker->send_message =
            (struct msghdr){.msg_iov = worker->send_vectors, .msg_iovlen = count};
        return gb_reactor_message(worker->reactor, worker->epoch, worker->socket_source,
                                  GB_IO_SENDMSG, &worker->send_message, 0, worker,
                                  &operation->ticket);
    }
    return gb_reactor_io(worker->reactor, worker->epoch, worker->socket_source, GB_IO_SEND,
                         worker->transmit + worker->transmitted, length, 0, MSG_NOSIGNAL, worker,
                         &operation->ticket);
}

int gb_worker__arm_transmit(struct gb_worker *worker)
{
    return arm_transmit(worker);
}
void gb_worker__end_input_borrow(struct gb_worker *worker)
{
    end_input_borrow(worker);
}

static int publish_response(struct gb_worker *worker)
{
    if (worker->operations[TRANSMIT].ticket || worker->transmitted != worker->transmit_length)
        return 0;
    uint64_t now;
    int result = gb_sys_monotonic(&now);
    if (result < 0 || now >= worker->deadline)
        return result < 0 ? result : -ETIMEDOUT;
    result = gb_reactor_reschedule(worker->reactor, worker->epoch,
                                   worker->operations[WATCHDOG].ticket, UINT64_MAX);
    if (result < 0)
        return result == -EALREADY ? -ETIMEDOUT : result;
    worker->phase = IDLE;
    worker->response_ready = true;
    if (worker->response.status)
        abort_worker(worker, worker->response.status, false);
    return 0;
}

int gb_worker_progress(struct gb_worker *worker)
{
    int result = owned(worker);
    if (result < 0 || worker->phase == CLOSED)
        return result;
    if (worker->group)
        return group_progress_internal(worker->group);
    if (worker->phase == REPLY) {
        result = publish_response(worker);
        if (result < 0)
            abort_worker(worker, result, true);
    }
    if (worker->phase == ABORTING && !worker->signaled && !worker->reaped) {
        if (pidfd_send_signal(worker->pidfd, SIGKILL, nullptr, 0) < 0 && errno != ESRCH)
            return -errno;
        worker->signaled = true;
    }
    if (!worker->operations[PROCESS].ticket && !worker->reaped) {
        result = reap(worker);
        if (result < 0)
            return result;
        if (!worker->reaped) {
            if (!worker->process_source) {
                result = gb_reactor_source_adopt(worker->reactor, worker->epoch, worker->pidfd,
                                                 &worker->process_source);
                if (result < 0)
                    goto fail;
            }
            result = gb_reactor_watch(worker->reactor, worker->epoch, worker->process_source,
                                      POLLIN, false, worker, &worker->operations[PROCESS].ticket);
            if (result < 0)
                goto fail;
        }
    }
    if (worker->phase == ABORTING || (worker->phase == STOPPING && worker->eof)) {
        for (unsigned i = 0; i < PROCESS; ++i) {
            result = cancel_operation(worker, (enum operation_kind)i);
            if (result < 0)
                return result; /* Retry without losing target leases. */
        }
        finish_if_drained(worker);
        return 0;
    }
    if (!worker->operations[WATCHDOG].ticket) {
        result = gb_reactor_at(worker->reactor, worker->epoch, worker->deadline, worker,
                               &worker->operations[WATCHDOG].ticket);
        if (result < 0)
            goto fail;
    }
    if (worker->phase == PREPARING)
        return 0;
    result = arm_transmit(worker);
    if (!result)
        result = arm_receive(worker);
    if (!result)
        return 0;
fail:
    abort_worker(worker, result, true);
    return result;
}

static int packet(struct gb_worker *worker, enum gb_worker_message type, const void *bytes,
                  uint32_t length, uint64_t sequence)
{
    size_t needed;
    if (ckd_add(&needed, (size_t)GB_WORKER_HEADER_BYTES, length))
        return -EOVERFLOW;
    if (needed > worker->transmit_capacity) {
        void *grown = realloc(worker->transmit, needed);
        if (!grown)
            return -ENOMEM;
        worker->transmit = grown;
        worker->transmit_capacity = needed;
    }
    struct gb_worker_header header = {
        .epoch = worker->epoch, .sequence = sequence, .type = type, .length = length};
    gb_worker_encode(worker->transmit, &header);
    if (length && bytes)
        memcpy(worker->transmit + GB_WORKER_HEADER_BYTES, bytes, length);
    worker->transmitted = 0;
    worker->transmit_length = needed;
    end_input_borrow(worker);
    return 0;
}

static int spawn(int *pidfd, const char *executable, int socket_fd, int module_fd, int output_fd,
                 int cache_directory, enum gb_worker_image image)
{
    /* Snapshot every inherited descriptor above all destination slots before
     * installing any mapping. This also works with closed standard streams. */
    int inputs[] = {socket_fd, module_fd, output_fd, cache_directory};
    int copies[4] = {-1, -1, -1, -1};
    unsigned count = image == GB_WORKER_FILE_PREPARER && module_fd >= 0            ? 2
                     : (gb_worker_control_only(image) || image == GB_WORKER_GROUP) ? 1
                     : image == GB_WORKER_COMPILER                                 ? 4
                                                                                   : 2;
    int result = 0;
    static const char *const font_keys[] = {
        "HOME", "XDG_CACHE_HOME", "XDG_CONFIG_HOME", "FONTCONFIG_FILE", "FONTCONFIG_PATH",
        "LANG", "LC_ALL",         "LC_CTYPE",        "FC_LANG"};
    static const char *const gpu_keys[] = {
        "HOME",
        "XDG_CACHE_HOME",
        "VK_DRIVER_FILES",
        "VK_ICD_FILENAMES",
        "VK_LAYER_PATH",
        "VK_LOADER_LAYERS_ENABLE",
        "VK_LAYER_VALIDATE_SYNC",
        "VK_INSTANCE_LAYERS",
        "VK_LOADER_DEBUG",
        "GAYBAR_WALLPAPER_VALIDATION",
        "GAYBAR_WALLPAPER_PORTABLE_HALF_FMA",
    };
    char *environment[sizeof(gpu_keys) / sizeof(gpu_keys[0]) + 1] = {};
    unsigned environment_count = 0;
    static const char *const resolver_keys[] = {"LOCALDOMAIN", "RES_OPTIONS", "HOSTALIASES"};
    static const char *const keyboard_keys[] = {"LC_ALL",       "LC_CTYPE",        "LANG",
                                                "XCOMPOSEFILE", "XDG_CONFIG_HOME", "HOME"};
    static_assert(sizeof(font_keys) <= sizeof(gpu_keys));
    static_assert(sizeof(keyboard_keys) <= sizeof(gpu_keys));
    const char *const *keys = image == GB_WORKER_RESOLVER   ? resolver_keys
                              : image == GB_WORKER_KEYBOARD ? keyboard_keys
                              : image == GB_WORKER_GPU      ? gpu_keys
                                                            : font_keys;
    unsigned key_count =
        (image == GB_WORKER_RENDERER || image == GB_WORKER_GRAPHITE)
            ? sizeof(font_keys) / sizeof(font_keys[0])
        : image == GB_WORKER_GPU      ? sizeof(gpu_keys) / sizeof(gpu_keys[0])
        : image == GB_WORKER_RESOLVER ? sizeof(resolver_keys) / sizeof(resolver_keys[0])
        : image == GB_WORKER_KEYBOARD ? sizeof(keyboard_keys) / sizeof(keyboard_keys[0])
                                      : 0;
    for (unsigned i = 0; i < key_count; ++i) {
        const char *value = getenv(keys[i]);
        if (!value)
            continue;
        if (asprintf(&environment[environment_count], "%s=%s", keys[i], value) < 0) {
            result = ENOMEM;
            goto close_fds;
        }
        ++environment_count;
    }
    for (unsigned i = 0; i < count; ++i) {
        copies[i] = fcntl(inputs[i], F_DUPFD_CLOEXEC, 7);
        if (copies[i] < 0) {
            result = errno;
            goto close_fds;
        }
    }
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attributes;
    result = posix_spawn_file_actions_init(&actions);
    if (result)
        goto close_fds;
    result = posix_spawnattr_init(&attributes);
    if (result)
        goto destroy_actions;
    for (unsigned i = 0; i < count; ++i) {
        result = posix_spawn_file_actions_adddup2(&actions, copies[i], 3 + (int)i);
        if (result)
            goto destroy_attributes;
    }
    bool inherit_stderr = image == GB_WORKER_GPU &&
                          (getenv("GAYBAR_WALLPAPER_VALIDATION") || getenv("VK_LOADER_DEBUG") ||
                           getenv("GAYBAR_WALLPAPER_PREVIEW_DIR"));
    if (!(result = posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0)) &&
        !(result = posix_spawn_file_actions_addopen(&actions, 1, "/dev/null", O_WRONLY, 0)) &&
        (inherit_stderr ||
         !(result = posix_spawn_file_actions_addopen(&actions, 2, "/dev/null", O_WRONLY, 0))) &&
        !(result = posix_spawn_file_actions_addclosefrom_np(&actions, 3 + (int)count))) {
        sigset_t mask, defaults;
        sigemptyset(&mask);
        sigfillset(&defaults);
        if (!(result = posix_spawnattr_setsigmask(&attributes, &mask)) &&
            !(result = posix_spawnattr_setsigdefault(&attributes, &defaults)) &&
            !(result = posix_spawnattr_setflags(&attributes,
                                                POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF))) {
            char parent[32];
            (void)snprintf(parent, sizeof(parent), "%ld", (long)getpid());
            char *arguments[] = {(char *)executable, parent, nullptr};
            result = pidfd_spawn(pidfd, executable, &actions, &attributes, arguments, environment);
        }
    }
destroy_attributes:
    (void)posix_spawnattr_destroy(&attributes);
destroy_actions:
    (void)posix_spawn_file_actions_destroy(&actions);
close_fds:
    for (unsigned i = 0; i < environment_count; ++i)
        free(environment[i]);
    for (unsigned i = 0; i < count; ++i)
        if (copies[i] >= 0)
            (void)close(copies[i]);
    return -result;
}

static int start_worker(struct gb_worker **out, struct gb_reactor *reactor, uint64_t epoch,
                        const char *executable, int module_fd, const struct gb_wasm_limits *limits,
                        uint64_t deadline_ns, enum gb_worker_image image, int output_fd,
                        int cache_directory, const struct gb_native_limits *resources,
                        bool source_receipt)
{
    if (!out)
        return -EINVAL;
    *out = nullptr;
    bool native = image == GB_WORKER_RENDERER || gb_worker_control_only(image);
    if (!reactor || !epoch || !executable || !limits ||
        (!native && (!limits->stack_bytes || !limits->max_memory_pages ||
                     limits->max_memory_pages > GB_WASM_MAX_PAGES)) ||
        (native && (limits->stack_bytes || limits->max_memory_pages || limits->capabilities ||
                    limits->calendar_epoch || limits->address_bytes || limits->icu_bytes ||
                    limits->calendar_work || !resources || !resources->resource_bytes)) ||
        ((image == GB_WORKER_RENDERER || image == GB_WORKER_GRAPHITE) &&
         (!resources || !resources->scene_bytes || !resources->workspace_bytes)) ||
        (resources && (image == GB_WORKER_GRAPHITE) != !!resources->image_bytes) ||
        (gb_worker_control_only(image) && image != GB_WORKER_GRAPHITE && resources &&
         (resources->scene_bytes || resources->workspace_bytes)) ||
        (!native && resources) || !limits->max_input_bytes || limits->max_output_bytes < 4 ||
        (limits->capabilities & ~GB_WASM_CAP_ALL) || limits->calendar_epoch || !deadline_ns ||
        deadline_ns == UINT64_MAX)
        return -EINVAL;
    if (!native) {
        const struct gb_wasm_requirements requirements = {};
        int checked = gb_wasm_check_limits(&requirements, limits);
        if (checked)
            return checked;
    }
    uint64_t now;
    int result = gb_sys_monotonic(&now);
    if (result < 0 || now >= deadline_ns)
        return result < 0 ? result : -ETIMEDOUT;
    bool no_module_fd = gb_worker_control_only(image) || image == GB_WORKER_GROUP;
    int flags = no_module_fd ? 0 : fcntl(module_fd, F_GETFL);
    if (flags < 0)
        return -errno;
    if (image == GB_WORKER_RENDERER && (flags & O_ACCMODE) != O_RDWR)
        return -EACCES;
    if (!native && !no_module_fd && image != GB_WORKER_AOT && (flags & O_ACCMODE) != O_RDONLY)
        return -EACCES;
    if (image == GB_WORKER_AOT) {
        int seals = fcntl(module_fd, F_GET_SEALS);
        if (seals < 0)
            return -errno;
        constexpr int required = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;
        if ((seals & required) != required)
            return -EPERM;
    }
    if (image == GB_WORKER_RENDERER) {
        int seals = fcntl(module_fd, F_GET_SEALS);
        if (seals < 0)
            return -errno;
        if ((seals & (F_SEAL_GROW | F_SEAL_SHRINK)) != (F_SEAL_GROW | F_SEAL_SHRINK) ||
            (seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE)))
            return -EPERM;
    }
    struct gb_worker *worker = calloc(1, sizeof(*worker));
    if (!worker)
        return -ENOMEM;
    *worker = (struct gb_worker){.sink = {dispatch_worker},
                                 .owner = &owner_cookie,
                                 .reactor = reactor,
                                 .epoch = epoch,
                                 .limits = *limits,
                                 .image = image,
                                 .source_receipt = source_receipt,
                                 .deadline = deadline_ns,
                                 .pidfd = -1,
                                 .socket_fd = -1,
                                 .incoming_fd = -1,
                                 .response_fd = -1,
                                 .outgoing_fd = -1};
    uint8_t encoded[GB_WORKER_LIMIT_BYTES + 32] = {0};
    gb_put_u32(encoded, limits->stack_bytes);
    gb_put_u32(encoded + 4, limits->max_memory_pages);
    gb_put_u32(encoded + 8, limits->max_input_bytes);
    gb_put_u32(encoded + 12, limits->max_output_bytes);
    gb_put_u32(encoded + 16, limits->capabilities);
    gb_put_u32(encoded + 20, image);
    if (resources) {
        gb_put_u64(encoded + GB_WORKER_LIMIT_BYTES, resources->resource_bytes);
        gb_put_u64(encoded + GB_WORKER_LIMIT_BYTES + 8, resources->scene_bytes);
        gb_put_u64(encoded + GB_WORKER_LIMIT_BYTES + 16, resources->workspace_bytes);
        gb_put_u64(encoded + GB_WORKER_LIMIT_BYTES + 24, resources->image_bytes);
    } else {
        gb_put_u64(encoded + GB_WORKER_LIMIT_BYTES, limits->address_bytes);
        gb_put_u64(encoded + GB_WORKER_LIMIT_BYTES + 8, limits->icu_bytes);
        gb_put_u32(encoded + GB_WORKER_LIMIT_BYTES + 16, limits->calendar_work);
    }
    if (image == GB_WORKER_COMPILER)
        gb_put_u64(encoded + GB_WORKER_LIMIT_BYTES + 24, source_receipt);
    uint32_t extension = gb_worker_extension(image);
    result = packet(worker, GB_WORKER_INIT, encoded, GB_WORKER_LIMIT_BYTES + extension, 0);
    if (result < 0)
        goto fail;
    int sockets[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) < 0) {
        result = -errno;
        goto fail;
    }
    worker->socket_fd = sockets[0];
    result = gb_reactor_source_adopt(reactor, epoch, sockets[0], &worker->socket_source);
    if (!result)
        result = spawn(&worker->pidfd, executable, sockets[1], module_fd, output_fd,
                       cache_directory, image);
    (void)close(sockets[1]);
    if (result < 0)
        goto fail;
    *out = worker;
    return gb_worker_progress(worker);
fail:
    if (worker->socket_source) {
        int released = gb_reactor_source_release(reactor, epoch, worker->socket_source);
        if (!result)
            result = released;
    } else if (worker->socket_fd >= 0)
        (void)close(worker->socket_fd);
    free(worker->transmit);
    free(worker);
    return result;
}

int gb_worker_start(struct gb_worker **out, struct gb_reactor *reactor, uint64_t epoch,
                    const char *executable, int module_fd, const struct gb_wasm_limits *limits,
                    uint64_t deadline_ns)
{
    return start_worker(out, reactor, epoch, executable, module_fd, limits, deadline_ns,
                        GB_WORKER_SOURCE, -1, -1, nullptr, false);
}

int gb_worker_start_aot(struct gb_worker **out, struct gb_reactor *reactor, uint64_t epoch,
                        const char *executable, int artifact_fd,
                        const struct gb_wasm_limits *limits, uint64_t deadline_ns)
{
    return start_worker(out, reactor, epoch, executable, artifact_fd, limits, deadline_ns,
                        GB_WORKER_AOT, -1, -1, nullptr, false);
}

int gb_worker_start_compiler(struct gb_worker **out, struct gb_reactor *reactor, uint64_t epoch,
                             const char *executable, int source_fd, int output_fd,
                             int cache_directory, const struct gb_wasm_limits *limits,
                             uint64_t deadline_ns, bool source_receipt)
{
    if (output_fd < 0 || cache_directory < 0) {
        if (out)
            *out = nullptr;
        return -EINVAL;
    }
    return start_worker(out, reactor, epoch, executable, source_fd, limits, deadline_ns,
                        GB_WORKER_COMPILER, output_fd, cache_directory, nullptr, source_receipt);
}
int gb_worker_start_renderer(struct gb_worker **out, struct gb_reactor *reactor, uint64_t epoch,
                             const char *executable, int arena_fd,
                             const struct gb_renderer_limits *limits, uint64_t deadline_ns)
{
    if (!limits || !limits->retained_bytes || !limits->scene_bytes || !limits->workspace_bytes ||
        limits->max_output_bytes < 16) {
        if (out)
            *out = nullptr;
        return -EINVAL;
    }
    struct gb_wasm_limits channel = {.max_input_bytes = limits->max_input_bytes,
                                     .max_output_bytes = limits->max_output_bytes};
    const struct gb_native_limits resources = {.resource_bytes = limits->retained_bytes,
                                               .scene_bytes = limits->scene_bytes,
                                               .workspace_bytes = limits->workspace_bytes};
    return start_worker(out, reactor, epoch, executable, arena_fd, &channel, deadline_ns,
                        GB_WORKER_RENDERER, -1, -1, &resources, false);
}
int gb_worker_start_graphite(struct gb_worker **out, struct gb_reactor *reactor, uint64_t epoch,
                             const char *executable, const struct gb_renderer_limits *limits,
                             uint64_t image_bytes, uint64_t deadline_ns)
{
    if (!limits || !image_bytes) {
        if (out)
            *out = nullptr;
        return -EINVAL;
    }
    struct gb_wasm_limits channel = {.max_input_bytes = limits->max_input_bytes,
                                     .max_output_bytes = limits->max_output_bytes};
    const struct gb_native_limits resources = {limits->retained_bytes, limits->scene_bytes,
                                               limits->workspace_bytes, image_bytes};
    return start_worker(out, reactor, epoch, executable, -1, &channel, deadline_ns,
                        GB_WORKER_GRAPHITE, -1, -1, &resources, false);
}
static int start_control_service(struct gb_worker **out, struct gb_reactor *reactor, uint64_t epoch,
                                 const char *executable, const struct gb_preparer_limits *limits,
                                 uint64_t deadline_ns, enum gb_worker_image image, int directory)
{
    if (!limits || !limits->artifact_bytes || limits->max_output_bytes < 4) {
        if (out)
            *out = nullptr;
        return -EINVAL;
    }
    struct gb_wasm_limits channel = {.max_input_bytes = limits->max_input_bytes,
                                     .max_output_bytes = limits->max_output_bytes};
    const struct gb_native_limits resources = {.resource_bytes = limits->artifact_bytes};
    return start_worker(out, reactor, epoch, executable, directory, &channel, deadline_ns, image,
                        -1, -1, &resources, false);
}

int gb_worker_start_file_preparer(struct gb_worker **out, struct gb_reactor *reactor,
                                  uint64_t epoch, const char *executable, int directory,
                                  const struct gb_preparer_limits *limits, uint64_t deadline_ns)
{
    return start_control_service(out, reactor, epoch, executable, limits, deadline_ns,
                                 GB_WORKER_FILE_PREPARER, directory);
}
int gb_worker_start_preparer(struct gb_worker **out, struct gb_reactor *reactor, uint64_t epoch,
                             const char *executable, const struct gb_preparer_limits *limits,
                             uint64_t deadline_ns)
{
    return start_control_service(out, reactor, epoch, executable, limits, deadline_ns,
                                 GB_WORKER_PREPARER, -1);
}
int gb_worker_start_gpu(struct gb_worker **out, struct gb_reactor *reactor, uint64_t epoch,
                        const char *executable, const struct gb_preparer_limits *limits,
                        uint64_t deadline_ns)
{
    return start_control_service(out, reactor, epoch, executable, limits, deadline_ns,
                                 GB_WORKER_GPU, -1);
}
int gb_worker_start_configuration(struct gb_worker **out, struct gb_reactor *reactor,
                                  uint64_t epoch, const char *executable,
                                  const struct gb_preparer_limits *limits, uint64_t deadline_ns)
{
    return start_control_service(out, reactor, epoch, executable, limits, deadline_ns,
                                 GB_WORKER_CONFIGURATION, -1);
}
int gb_worker_start_resolver(struct gb_worker **out, struct gb_reactor *reactor, uint64_t epoch,
                             const char *executable, const struct gb_preparer_limits *limits,
                             uint64_t deadline_ns)
{
    return start_control_service(out, reactor, epoch, executable, limits, deadline_ns,
                                 GB_WORKER_RESOLVER, -1);
}
int gb_worker_start_keyboard(struct gb_worker **out, struct gb_reactor *reactor, uint64_t epoch,
                             const char *executable, const struct gb_preparer_limits *limits,
                             uint64_t deadline_ns)
{
    if (!limits || limits->max_input_bytes < GB_KEY_HEADER + GB_KEY_INPUT ||
        limits->max_output_bytes <= 4 + GB_KEY_REPLY + GB_KEY_RESULT) {
        if (out)
            *out = nullptr;
        return -EINVAL;
    }
    return start_control_service(out, reactor, epoch, executable, limits, deadline_ns,
                                 GB_WORKER_KEYBOARD, -1);
}

static int begin(struct gb_worker *worker, enum gb_worker_message type, const void *bytes,
                 uint32_t length, uint64_t deadline_ns)
{
    int result = owned(worker);
    if (result < 0)
        return result;
    if (worker->phase == CLOSED || worker->phase == ABORTING || worker->phase == STOPPING)
        return -ESHUTDOWN;
    if (worker->image == GB_WORKER_COMPILER && type != GB_WORKER_STOP)
        return -ENOTSUP;
    if (worker->phase != IDLE || worker->response_ready || worker->operations[TRANSMIT].ticket ||
        worker->transmitted != worker->transmit_length)
        return -EBUSY;
    if ((length && !bytes) || length > worker->limits.max_input_bytes || !deadline_ns ||
        deadline_ns == UINT64_MAX)
        return length > worker->limits.max_input_bytes ? -EMSGSIZE : -EINVAL;
    if (worker->sequence == UINT64_MAX)
        return -EOVERFLOW;
    uint64_t now;
    result = gb_sys_monotonic(&now);
    if (result < 0 || now >= deadline_ns)
        return result < 0 ? result : -ETIMEDOUT;
    if (worker->group) {
        if (type != GB_WORKER_STOP)
            return -ENOTSUP;
        ++worker->sequence;
        discard_response_resource(worker);
        end_input_borrow(worker);
        worker->deadline = deadline_ns;
        worker->phase = STOPPING;
        worker->group_op = GROUP_OP_DETACH;
        group_enqueue(worker->group, worker);
        (void)group_progress_internal(worker->group);
        return 0;
    }
    result = packet(worker, type, bytes, length, worker->sequence + 1);
    if (result < 0)
        return result;
    result = gb_reactor_reschedule(worker->reactor, worker->epoch,
                                   worker->operations[WATCHDOG].ticket, deadline_ns);
    if (result < 0) {
        abort_worker(worker, result, true);
        return result;
    }
    ++worker->sequence;
    discard_response_resource(worker);
    worker->deadline = deadline_ns;
    worker->phase = type == GB_WORKER_STOP ? STOPPING : BUSY;
    /* The command is accepted. A later admission failure becomes a FAILED
     * notice; returning an error here would ambiguously invite a duplicate. */
    result = gb_worker_progress(worker);
    (void)result;
    return 0;
}

int gb_worker_invoke(struct gb_worker *worker, const void *bytes, uint32_t length,
                     uint64_t deadline_ns, uint64_t *sequence)
{
    if (!sequence || (length && !bytes))
        return -EINVAL;
    uint8_t *destination;
    int result = gb_worker_prepare_invoke(worker, length, deadline_ns, &destination, sequence);
    if (result < 0)
        return result;
    if (length)
        memcpy(destination, bytes, length);
    return gb_worker_commit_invoke(worker);
}

static bool overlaps(const void *a, size_t a_length, const void *b, size_t b_length)
{
    if (!a_length || !b_length)
        return false;
    uintptr_t x = (uintptr_t)a, y = (uintptr_t)b;
    return x >= y ? x - y < b_length : y - x < a_length;
}
static bool aliases_worker(const struct gb_worker *worker, const void *bytes, uint32_t length)
{
    return overlaps(bytes, length, worker, sizeof(*worker)) ||
           overlaps(bytes, length, worker->transmit, worker->transmit_capacity) ||
           overlaps(bytes, length, worker->output, worker->output_capacity);
}
static int input_owned(const struct gb_worker_input *input)
{
    return !input ? -EINVAL : input->owner == &owner_cookie ? 0 : -EXDEV;
}
int gb_worker_input_sequence(const struct gb_worker *worker, uint64_t *sequence)
{
    int result = owned(worker);
    if (result < 0 || !sequence)
        return result < 0 ? result : -EINVAL;
    if (worker->phase == CLOSED || worker->phase == ABORTING || worker->phase == STOPPING)
        return -ESHUTDOWN;
    if (worker->image == GB_WORKER_COMPILER)
        return -ENOTSUP;
    if (worker->phase != IDLE || worker->response_ready || worker->operations[TRANSMIT].ticket ||
        worker->transmitted != worker->transmit_length)
        return -EBUSY;
    if (worker->sequence == UINT64_MAX)
        return -EOVERFLOW;
    *sequence = worker->sequence + 1;
    return 0;
}
int gb_worker_input_prepare(struct gb_worker_input **handle, struct gb_worker *worker,
                            uint32_t span_capacity, uint64_t deadline_ns, uint64_t *sequence)
{
    int result = owned(worker);
    if (result < 0 || !handle || !sequence)
        return result < 0 ? result : -EINVAL;
    struct gb_worker_input *input = *handle;
    if (input) {
        result = input_owned(input);
        if (result < 0 || input->phase == INPUT_BUSY)
            return result < 0 ? result : -EBUSY;
    }
    if (worker->phase == CLOSED || worker->phase == ABORTING || worker->phase == STOPPING)
        return -ESHUTDOWN;
    if (worker->image == GB_WORKER_COMPILER)
        return -ENOTSUP;
    if (worker->phase != IDLE || worker->response_ready || worker->operations[TRANSMIT].ticket ||
        worker->transmitted != worker->transmit_length)
        return -EBUSY;
    if (worker->sequence == UINT64_MAX)
        return -EOVERFLOW;
    if (!deadline_ns || deadline_ns == UINT64_MAX)
        return -EINVAL;
    uint64_t now;
    result = gb_sys_monotonic(&now);
    if (result < 0 || now >= deadline_ns)
        return result < 0 ? result : -ETIMEDOUT;
    uint32_t scratch = span_capacity <= 2                          ? 0
                       : span_capacity >= GB_WORKER_GATHER_VECTORS ? GB_WORKER_GATHER_VECTORS
                                                                   : span_capacity + 1;
    size_t entries, bytes;
    if (ckd_add(&entries, span_capacity, scratch) || ckd_mul(&bytes, entries, sizeof(struct iovec)))
        return -EOVERFLOW;
    bool fresh = !input;
    if (!input) {
        input = calloc(1, sizeof(*input));
        if (!input)
            return -ENOMEM;
    }
    if (span_capacity > input->capacity) {
        struct iovec *spans = malloc(bytes);
        if (!spans) {
            if (fresh)
                free(input);
            return -ENOMEM;
        }
        free(input->spans);
        input->spans = spans;
        input->storage_bytes = bytes;
        input->capacity = span_capacity;
    }
    input->owner = &owner_cookie;
    input->worker = worker;
    input->epoch = worker->epoch;
    input->sequence = worker->sequence + 1;
    input->deadline = deadline_ns;
    input->phase = INPUT_BUILDING;
    input->count = input->length = 0;
    input->frame = nullptr;
    input->frame_bytes = 0;
    *handle = input;
    *sequence = input->sequence;
    return 0;
}
int gb_worker_input_frame(struct gb_worker_input *input, void *allocation, size_t capacity)
{
    int result = input_owned(input);
    if (result < 0)
        return result;
    if (input->phase != INPUT_BUILDING || input->count)
        return -EBUSY;
    if (!allocation || capacity < GB_WORKER_HEADER_BYTES ||
        aliases_worker(input->worker, allocation, GB_WORKER_HEADER_BYTES) ||
        overlaps(allocation, GB_WORKER_HEADER_BYTES, input, sizeof(*input)) ||
        overlaps(allocation, GB_WORKER_HEADER_BYTES, input->spans, input->storage_bytes))
        return -EINVAL;
    input->frame = allocation;
    input->frame_bytes = capacity;
    return 0;
}
int gb_worker_input_append(struct gb_worker_input *input, const void *bytes, uint32_t length)
{
    int result = input_owned(input);
    if (result < 0)
        return result;
    if (input->phase != INPUT_BUILDING)
        return -EBUSY;
    struct gb_worker *worker = input->worker;
    if (worker->phase == CLOSED || worker->phase == ABORTING || worker->phase == STOPPING)
        return -ESHUTDOWN;
    if (worker->epoch != input->epoch || worker->sequence != input->sequence - 1)
        return -ESTALE;
    if ((length && !bytes) || aliases_worker(worker, bytes, length) ||
        overlaps(bytes, length, input, sizeof(*input)) ||
        overlaps(bytes, length, input->spans, input->storage_bytes))
        return -EINVAL;
    if (length && input->frame &&
        (overlaps(bytes, length, input->frame, GB_WORKER_HEADER_BYTES) ||
         (!input->count && (bytes != input->frame + GB_WORKER_HEADER_BYTES ||
                            length > input->frame_bytes - GB_WORKER_HEADER_BYTES))))
        return -EINVAL;
    uint32_t total;
    if (ckd_add(&total, input->length, length))
        return -EOVERFLOW;
    if (total > worker->limits.max_input_bytes)
        return -EMSGSIZE;
    if (!length)
        return 0;
    if (input->count == input->capacity)
        return -ENOSPC;
    input->spans[input->count++] = (struct iovec){(void *)bytes, length};
    if (input->frame && input->count == 1)
        input->frame_bytes = GB_WORKER_HEADER_BYTES + (size_t)length;
    input->length = total;
    return 0;
}
int gb_worker_input_commit(struct gb_worker_input *input)
{
    int result = input_owned(input);
    if (result < 0)
        return result;
    if (input->phase != INPUT_BUILDING)
        return -EBUSY;
    struct gb_worker *worker = input->worker;
    if (worker->epoch != input->epoch || worker->sequence != input->sequence - 1)
        return -ESTALE;
    uint8_t *unused;
    uint64_t sequence;
    result = gb_worker_prepare_invoke(worker, 0, input->deadline, &unused, &sequence);
    if (result < 0)
        return result;
    gb_put_u32(worker->transmit + 8, input->length);
    worker->transmit_length = GB_WORKER_HEADER_BYTES + (size_t)input->length;
    worker->input = input;
    worker->input_index = 0;
    worker->input_start = input->frame ? 0 : GB_WORKER_HEADER_BYTES;
    if (input->frame) {
        memcpy(input->frame, worker->transmit, GB_WORKER_HEADER_BYTES);
        if (!input->count)
            input->frame_bytes = GB_WORKER_HEADER_BYTES;
    }
    input->phase = INPUT_BUSY;
    result = gb_worker_commit_invoke(worker);
    if (result < 0)
        end_input_borrow(worker);
    return result;
}
int gb_worker_input_pending(const struct gb_worker_input *input)
{
    int result = input_owned(input);
    return result < 0 ? result : input->phase == INPUT_BUSY;
}
int gb_worker_input_discard(struct gb_worker_input *input)
{
    int result = input_owned(input);
    if (result < 0 || input->phase == INPUT_BUSY)
        return result < 0 ? result : -EBUSY;
    input->worker = nullptr;
    input->count = input->length = 0;
    input->phase = INPUT_DONE;
    input->frame = nullptr;
    input->frame_bytes = 0;
    return 0;
}
int gb_worker_input_destroy(struct gb_worker_input **handle)
{
    if (!handle)
        return -EINVAL;
    struct gb_worker_input *input = *handle;
    if (!input)
        return 0;
    int result = input_owned(input);
    if (result < 0 || input->phase == INPUT_BUSY)
        return result < 0 ? result : -EBUSY;
    free(input->spans);
    free(input);
    *handle = nullptr;
    return 0;
}
int gb_worker_invoke_borrowed(struct gb_worker *worker, const void *prefix, uint32_t prefix_length,
                              const void *body, uint32_t body_length, uint64_t deadline_ns,
                              uint64_t *sequence)
{
    int result = owned(worker);
    if (result < 0 || !sequence || (prefix_length && !prefix) || (body_length && !body))
        return result < 0 ? result : -EINVAL;
    uint32_t total;
    if (ckd_add(&total, prefix_length, body_length))
        return -EOVERFLOW;
    if (total > worker->limits.max_input_bytes)
        return -EMSGSIZE;
    if (aliases_worker(worker, prefix, prefix_length) || aliases_worker(worker, body, body_length))
        return -EINVAL;
    uint8_t *unused;
    result = gb_worker_prepare_invoke(worker, 0, deadline_ns, &unused, sequence);
    if (result < 0)
        return result;
    gb_put_u32(worker->transmit + 8, total);
    worker->transmit_length = GB_WORKER_HEADER_BYTES + (size_t)total;
    worker->prefix = prefix_length ? prefix : nullptr;
    worker->body = body_length ? body : nullptr;
    worker->prefix_length = prefix_length;
    worker->body_length = body_length;
    result = gb_worker_commit_invoke(worker);
    if (result < 0)
        end_input_borrow(worker); /* Commit failed before any transmission admission. */
    return result;
}

int gb_worker_prepare_invoke(struct gb_worker *worker, uint32_t length, uint64_t deadline_ns,
                             uint8_t **bytes, uint64_t *sequence)
{
    int result = owned(worker);
    if (result < 0 || !bytes || !sequence)
        return result < 0 ? result : -EINVAL;
    if (worker->phase == CLOSED || worker->phase == ABORTING || worker->phase == STOPPING)
        return -ESHUTDOWN;
    if (worker->image == GB_WORKER_COMPILER)
        return -ENOTSUP;
    if (worker->phase != IDLE || worker->response_ready || worker->operations[TRANSMIT].ticket ||
        worker->transmitted != worker->transmit_length)
        return -EBUSY;
    if (length > worker->limits.max_input_bytes)
        return -EMSGSIZE;
    if (!deadline_ns || deadline_ns == UINT64_MAX)
        return -EINVAL;
    if (worker->sequence == UINT64_MAX)
        return -EOVERFLOW;
    uint64_t now;
    result = gb_sys_monotonic(&now);
    if (result < 0 || now >= deadline_ns)
        return result < 0 ? result : -ETIMEDOUT;
    result = packet(worker, GB_WORKER_INVOKE, nullptr, length, worker->sequence + 1);
    if (result < 0)
        return result;
    worker->phase = PREPARING;
    worker->deadline = deadline_ns;
    *bytes = worker->transmit + GB_WORKER_HEADER_BYTES;
    *sequence = worker->sequence + 1;
    return 0;
}
int gb_worker_abort_invoke(struct gb_worker *worker)
{
    int result = owned(worker);
    if (result < 0)
        return result;
    if (worker->phase != PREPARING)
        return -EINVAL;
    worker->phase = IDLE;
    worker->transmitted = worker->transmit_length = 0;
    end_input_borrow(worker);
    return 0;
}
int gb_worker_commit_invoke(struct gb_worker *worker)
{
    int result = owned(worker);
    if (result < 0)
        return result;
    if (worker->phase != PREPARING)
        return -EINVAL;
    uint64_t now;
    result = gb_sys_monotonic(&now);
    if (result < 0 || now >= worker->deadline) {
        int aborted = gb_worker_abort_invoke(worker);
        (void)aborted;
        return result < 0 ? result : -ETIMEDOUT;
    }
    if (worker->group) {
        ++worker->sequence;
        discard_response_resource(worker);
        worker->phase = BUSY;
        worker->group_op = worker->input ? GROUP_OP_INVOKE_GATHER
                           : (worker->prefix_length || worker->body_length)
                               ? GROUP_OP_INVOKE_BORROWED
                               : GROUP_OP_INVOKE_BUF;
        worker->transmitted = worker->transmit_length = 0;
        group_enqueue(worker->group, worker);
        (void)group_progress_internal(worker->group);
        return 0;
    }
    result = gb_reactor_reschedule(worker->reactor, worker->epoch,
                                   worker->operations[WATCHDOG].ticket, worker->deadline);
    if (result < 0) {
        abort_worker(worker, result, true);
        return result;
    }
    ++worker->sequence;
    discard_response_resource(worker);
    worker->phase = BUSY;
    result = gb_worker_progress(worker);
    (void)result; /* Accepted commands report later admission failure as a notice. */
    return 0;
}

int gb_worker_shutdown(struct gb_worker *worker, uint64_t deadline_ns)
{
    return begin(worker, GB_WORKER_STOP, nullptr, 0, deadline_ns);
}

static bool takes_resource(const struct gb_worker *w)
{
    return w->image == GB_WORKER_PREPARER || w->image == GB_WORKER_FILE_PREPARER ||
           w->image == GB_WORKER_RENDERER || w->image == GB_WORKER_KEYBOARD ||
           w->image == GB_WORKER_GPU || w->image == GB_WORKER_GRAPHITE ||
           w->image == GB_WORKER_CONFIGURATION || w->image == GB_WORKER_GROUP;
}
int gb_worker_renderer_channels(struct gb_worker *w, uint32_t input, uint32_t output)
{
    int r = owned(w);
    if (r)
        return r;
    if ((w->image != GB_WORKER_RENDERER && w->image != GB_WORKER_GRAPHITE) || !input || output < 4)
        return -EINVAL;
    if (w->phase != IDLE || w->response_ready || w->operations[TRANSMIT].ticket ||
        w->response_fd >= 0)
        return -EBUSY;
    w->limits.max_input_bytes = input;
    w->limits.max_output_bytes = output;
    if (w->transmit_capacity > (uint64_t)input + GB_WORKER_HEADER_BYTES) {
        free(w->transmit);
        w->transmit = nullptr;
        w->transmit_capacity = 0;
    }
    if (w->output_capacity > output) {
        free(w->output);
        w->output = nullptr;
        w->output_capacity = 0;
        w->output_announced = false;
    }
    return 0;
}
int gb_worker_commit_resource(struct gb_worker *w, int fd)
{
    int r = owned(w);
    if (r)
        return r;
    if (w->phase != PREPARING)
        return -EINVAL;
    int copy = -1;
    if (!takes_resource(w))
        r = -ENOTSUP;
    else if (fd < 0)
        r = -EINVAL;
    else if ((copy = fcntl(fd, F_DUPFD_CLOEXEC, 0)) < 0)
        r = -errno;
    if (r) {
        int aborted = gb_worker_abort_invoke(w);
        return aborted ? aborted : r;
    }
    struct gb_worker_header head = {.epoch = w->epoch,
                                    .sequence = w->sequence + 1,
                                    .length = gb_get_u32(w->transmit + 8),
                                    .type = GB_WORKER_RESOURCE};
    gb_worker_encode(w->transmit, &head);
    w->outgoing_fd = copy;
    return gb_worker_commit_invoke(w);
}
int gb_worker_invoke_resource(struct gb_worker *w, const void *bytes, uint32_t length,
                              int descriptor, uint64_t deadline_ns, uint64_t *seq)
{
    int r = owned(w);
    if (r || !seq || (length && !bytes) || descriptor < 0)
        return r ? r : -EINVAL;
    if (!takes_resource(w))
        return -ENOTSUP;
    uint8_t *payload;
    uint64_t sequence;
    r = gb_worker_prepare_invoke(w, length, deadline_ns, &payload, &sequence);
    if (r)
        return r;
    if (length)
        memcpy(payload, bytes, length);
    r = gb_worker_commit_resource(w, descriptor);
    if (!r)
        *seq = sequence;
    return r;
}

int gb_worker_abort(struct gb_worker *worker, int reason)
{
    int result = owned(worker);
    if (result < 0 || reason > 0)
        return result < 0 ? result : -EINVAL;
    if (worker->group) {
        struct gb_worker_group *g = worker->group;
        if (worker->phase == CLOSED)
            return 0;
        if ((reason && reason != -ECANCELED) || g->active == worker) {
            group_fail_all(g, reason ? reason : -ECANCELED);
            return group_progress_internal(g);
        }
        group_dequeue(g, worker);
        end_input_borrow(worker);
        if (worker->phase == REPLY)
            discard_response_resource(worker);
        if (reason && !worker->reason) {
            worker->reason = reason;
            worker->failure_pending = true;
        }
        if (worker->phase == STARTING || g->closed || g->stopping || !g->ready) {
            worker->phase = CLOSED;
            worker->closed_pending = true;
            notify_parent(worker);
            return 0;
        }
        worker->phase = ABORTING;
        worker->group_op = GROUP_OP_DETACH;
        uint64_t now;
        if (!gb_sys_monotonic(&now) && now < UINT64_MAX - 5'000'000'000)
            worker->deadline = now + 5'000'000'000;
        group_enqueue(g, worker);
        return group_progress_internal(g);
    }
    abort_worker(worker, reason, reason != 0);
    return gb_worker_progress(worker);
}

static int complete_response(struct gb_worker *worker)
{
    uint64_t now;
    int result = gb_sys_monotonic(&now);
    if (result < 0 || now >= worker->deadline)
        return result < 0 ? result : -ETIMEDOUT;
    if (worker->response_fd >= 0)
        return -EPROTO;
    if (worker->incoming.type == GB_WORKER_RESOURCE) {
        if (!replies_with_resources(worker) || worker->incoming.status || worker->incoming_fd < 0)
            return -EPROTO;
    } else if (worker->incoming_fd >= 0)
        return -EPROTO;
    worker->diagnostic = (struct gb_wasm_error){};
    worker->response_records = worker->incoming_records;
    if (worker->incoming.status) {
        if (worker->incoming.length < 8 || worker->incoming.length > 264 ||
            gb_get_u32(worker->output) > GB_WASM_ARTIFACT)
            return -EPROTO;
        worker->diagnostic.stage = (enum gb_wasm_stage)gb_get_u32(worker->output);
        worker->diagnostic.error = worker->incoming.status;
        worker->diagnostic.guest_status = (int32_t)gb_get_u32(worker->output + 4);
        uint32_t detail_length = worker->incoming.length - 8;
        if (detail_length >= sizeof(worker->diagnostic.detail))
            return -EPROTO;
        memcpy(worker->diagnostic.detail, worker->output + 8, detail_length);
    } else {
        if (worker->next_record != worker->incoming.length)
            return -EPROTO;
        uint32_t metadata = gb_compiler_ready_bytes(worker->source_receipt);
        if (worker->image == GB_WORKER_COMPILER &&
            (worker->incoming.length != metadata || worker->incoming_records != 1 ||
             gb_get_u32(worker->output) != metadata - 4 || gb_get_u32(worker->output + 36) > 1 ||
             (int32_t)gb_get_u32(worker->output + 40) > 0 || gb_get_u32(worker->output + 44) < 8 ||
             gb_get_u32(worker->output + 48) < 8))
            return -EPROTO;
    }
    worker->response = worker->incoming;
    worker->response_fd = worker->incoming_fd;
    worker->incoming_fd = -1;
    worker->resource_announced = false;
    if (worker->incoming.type == GB_WORKER_GPU_LOSS) {
        if (worker->incoming_records != 1 || gb_get_u32(worker->output) != 16 ||
            !gb_get_u64(worker->output + 4) || !gb_get_u64(worker->output + 12))
            return -EPROTO;
        worker->phase = DEVICE_NOTICE;
    } else
        worker->phase = REPLY;
    worker->receiving_body = false;
    worker->received = 0;
    return 0;
}

static int receive_complete(struct gb_worker *worker, int32_t size)
{
    if (!size) {
        worker->eof = true;
        if (worker->received || worker->receiving_body)
            return -EPROTO;
        if (worker->phase != STOPPING)
            return -ECONNRESET;
        return 0;
    }
    uint32_t required = worker->receiving_body ? worker->incoming.length : GB_WORKER_HEADER_BYTES;
    if ((uint32_t)size > required - worker->received)
        return -EPROTO;
    worker->received += (uint32_t)size;
    if (worker->receiving_body && !worker->incoming.status) {
        /* Validate each record boundary once as its length arrives. The receive
         * chunk bounds this turn's work even for millions of empty records.
         * The full transaction stays unpublished until its final byte arrives. */
        while (worker->next_record < worker->received &&
               worker->received - worker->next_record >= 4) {
            uint32_t length = gb_get_u32(worker->output + worker->next_record);
            worker->next_record += 4;
            if (length > worker->incoming.length - worker->next_record)
                return -EPROTO;
            worker->next_record += length;
            ++worker->incoming_records;
        }
    }
    if (worker->received != required)
        return 0;
    if (worker->receiving_body)
        return complete_response(worker);
    int result = gb_worker_decode(worker->header_bytes, &worker->incoming);
    if (result < 0)
        return result;
    enum gb_worker_message expected =
        worker->phase == STARTING ? GB_WORKER_READY : GB_WORKER_RESULT;
    bool resource = worker->phase == BUSY && replies_with_resources(worker) &&
                    worker->incoming.type == GB_WORKER_RESOURCE && !worker->incoming.status;
    bool loss = worker->phase == BUSY && worker->image == GB_WORKER_GRAPHITE &&
                worker->incoming.type == GB_WORKER_GPU_LOSS && !worker->incoming.status &&
                worker->incoming.length == 20;
    bool wasm_pages_ok = (worker->image == GB_WORKER_SOURCE || worker->image == GB_WORKER_AOT ||
                          (worker->image == GB_WORKER_GROUP && worker->phase == BUSY)) &&
                         worker->incoming.type == expected && worker->incoming.status > 0 &&
                         (uint32_t)worker->incoming.status <= 4194304u;
    if ((worker->phase != STARTING && worker->phase != BUSY) ||
        worker->incoming.epoch != worker->epoch || worker->incoming.sequence != worker->sequence ||
        (worker->incoming.type != expected && !resource && !loss) ||
        (worker->incoming.status > 0 && !wasm_pages_ok) ||
        worker->incoming.length > (worker->incoming.status < 0 ? 264u
                                   : worker->image == GB_WORKER_COMPILER
                                       ? gb_compiler_ready_bytes(worker->source_receipt)
                                       : worker->limits.max_output_bytes))
        return -EPROTO;
    if (wasm_pages_ok) {
        worker->memory_pages = (uint32_t)worker->incoming.status;
        worker->incoming.status = 0;
    }
    if (worker->incoming.length > worker->output_capacity) {
        void *grown = realloc(worker->output, worker->incoming.length);
        if (!grown)
            return -ENOMEM;
        worker->output = grown;
        worker->output_capacity = worker->incoming.length;
    }
    worker->received = 0;
    worker->next_record = 0;
    worker->incoming_records = 0;
    worker->receiving_body = true;
    return worker->incoming.length ? 0 : complete_response(worker);
}

int gb_worker_accept(struct gb_worker *worker, const struct gb_io_event *event)
{
    int result = owned(worker);
    if (result < 0 || !event)
        return result < 0 ? result : -EINVAL;
    if (event->owner != worker->epoch || event->context != worker)
        return -EPROTO;
    unsigned kind;
    bool cancellation = false;
    for (kind = 0; kind < OP_COUNT; ++kind) {
        if (worker->operations[kind].ticket == event->ticket && event->ticket)
            break;
        if (worker->operations[kind].cancellation == event->ticket && event->ticket) {
            cancellation = true;
            break;
        }
    }
    if (kind == OP_COUNT)
        return -ESTALE;
    uint32_t allowed_flags = kind == RECEIVE && !cancellation ? IORING_CQE_F_SOCK_NONEMPTY : 0;
    if (event->flags & ~allowed_flags)
        return -EPROTO;
    result = gb_reactor_retire(worker->reactor, worker->epoch, event->ticket);
    if (result < 0)
        return result;
    struct operation *operation = &worker->operations[kind];
    if (cancellation) {
        operation->cancellation = 0;
        if (event->result < 0 && event->result != -ENOENT && event->result != -EALREADY)
            operation->cancel_sent = false;
    } else {
        operation->ticket = 0;
        if (!operation->cancellation)
            operation->cancel_sent = false;
        /* An actual receive may install rights before a timeout/abort is
         * observed. Harvest it even while aborting; cancellation of the logical
         * request does not close descriptors already installed by the kernel. */
        if (kind == RECEIVE) {
            int fd;
            result = gb_rights_collect(&worker->receive, event->result, &fd);
            if (fd >= 0) {
                if (worker->phase != BUSY || !replies_with_resources(worker) ||
                    worker->incoming_fd >= 0) {
                    (void)close(fd);
                    if (worker->phase != ABORTING)
                        result = -EPROTO;
                } else
                    worker->incoming_fd = fd;
            }
        }
        if (kind == TRANSMIT && event->result >= 0) {
            size_t remaining = worker->transmit_length - worker->transmitted;
            if (!event->result || (uint32_t)event->result > remaining ||
                event->result > IO_CHUNK_BYTES)
                result = -EIO;
            else
                worker->transmitted += (uint32_t)event->result;
        }
        if (kind == PROCESS) {
            if (event->result >= 0)
                result = reap(worker);
            else
                result = event->result;
        } else if (worker->phase != ABORTING && !result) {
            if (event->result < 0) {
                if (!(worker->phase == STOPPING && worker->eof && event->result == -ECANCELED))
                    result = event->result;
            } else if (kind == WATCHDOG)
                result = -ETIMEDOUT;
            else if (kind == RECEIVE)
                result = receive_complete(worker, event->result);
        }
    }
    if (result < 0)
        abort_worker(worker, result, true);
    /* Accepted protocol failures become notices; return errors only for an
     * invalid caller event or work that still requires a resource-pressure retry. */
    result = gb_worker_progress(worker);
    notify_parent(worker);
    return result;
}

int gb_worker_next(struct gb_worker *worker, struct gb_worker_notice *notice)
{
    int result = owned(worker);
    if (result < 0 || !notice)
        return result < 0 ? result : -EINVAL;
    *notice = (struct gb_worker_notice){};
    if (worker->phase == DEVICE_NOTICE && !worker->operations[TRANSMIT].ticket &&
        worker->transmitted == worker->transmit_length) {
        notice->kind = GB_WORKER_NOTICE_GPU_LOSS;
        notice->sequence = worker->sequence;
        notice->loss.renderer = gb_get_u64(worker->output + 4);
        notice->loss.epoch = gb_get_u64(worker->output + 12);
        worker->phase = BUSY;
        result = arm_receive(worker);
        if (result) {
            worker->phase = DEVICE_NOTICE;
            return result;
        }
        return 1;
    }
    if (worker->response_ready && !worker->operations[TRANSMIT].ticket &&
        worker->transmitted == worker->transmit_length) {
        worker->response_ready = false;
        notice->kind = worker->response.type == GB_WORKER_READY ? GB_WORKER_NOTICE_READY
                                                                : GB_WORKER_NOTICE_RESULT;
        notice->sequence = worker->response.sequence;
        notice->status = worker->response.status;
        notice->has_resource = worker->response_fd >= 0;
        worker->resource_announced = notice->has_resource;
        worker->output_announced = notice->kind == GB_WORKER_NOTICE_RESULT && !notice->status;
        end_input_borrow(worker);
        notice->diagnostic = worker->diagnostic;
        if (!notice->status) {
            notice->bytes = worker->output;
            notice->length = worker->response.length;
            notice->records = worker->response_records;
        }
    } else if (worker->failure_pending) {
        worker->failure_pending = false;
        notice->kind = GB_WORKER_NOTICE_FAILED;
        notice->sequence = worker->sequence;
        notice->status = worker->reason;
    } else if (worker->closed_pending) {
        worker->closed_pending = false;
        notice->kind = GB_WORKER_NOTICE_CLOSED;
        notice->sequence = worker->sequence;
        notice->status = worker->reason;
        notice->usage = worker->usage;
        end_input_borrow(worker);
    } else
        return 0;
    return 1;
}
int gb_worker_take_resource(struct gb_worker *worker, uint64_t sequence, int *fd)
{
    int result = owned(worker);
    if (result < 0 || !fd)
        return result < 0 ? result : -EINVAL;
    *fd = -1;
    if (!worker->resource_announced || worker->response.sequence != sequence)
        return -ESTALE;
    if (worker->response_fd < 0)
        return -ENOENT;
    *fd = worker->response_fd;
    worker->response_fd = -1;
    return 0;
}

int gb_worker_take_output(struct gb_worker *worker, uint64_t sequence,
                          struct gb_worker_output *output)
{
    int r = owned(worker);
    if (r || !output)
        return r ? r : -EINVAL;
    if (!worker->output_announced || worker->response.sequence != sequence)
        return -ESTALE;
    *output =
        (struct gb_worker_output){worker->output, worker->response.length, worker->output_capacity};
    worker->output = nullptr;
    worker->output_capacity = 0;
    worker->output_announced = false;
    return 0;
}
void gb_worker_output_destroy(struct gb_worker_output *output)
{
    if (output) {
        if (output->bytes)
            free_sized(output->bytes, output->capacity);
        *output = (struct gb_worker_output){};
    }
}

int gb_worker_destroy(struct gb_worker **handle)
{
    if (!handle)
        return -EINVAL;
    struct gb_worker *worker = *handle;
    if (!worker)
        return 0;
    int result = owned(worker);
    if (result < 0 || worker->phase != CLOSED)
        return result < 0 ? result : -EBUSY;
    if (worker->group) {
        struct gb_worker_group *g = worker->group;
        group_dequeue(g, worker);
        if (worker->member_prev)
            worker->member_prev->member_next = worker->member_next;
        else
            g->members_head = worker->member_next;
        if (worker->member_next)
            worker->member_next->member_prev = worker->member_prev;
        --g->member_count;
        close_resource(&worker->incoming_fd);
        close_resource(&worker->outgoing_fd);
        discard_response_resource(worker);
        free(worker->transmit);
        free(worker->output);
        free(worker);
        *handle = nullptr;
        return 0;
    }
    int socket_result =
        worker->socket_source
            ? gb_reactor_source_release(worker->reactor, worker->epoch, worker->socket_source)
            : (close(worker->socket_fd) < 0 ? -errno : 0);
    int process_result =
        worker->process_source
            ? gb_reactor_source_release(worker->reactor, worker->epoch, worker->process_source)
            : (close(worker->pidfd) < 0 ? -errno : 0);
    close_resource(&worker->incoming_fd);
    close_resource(&worker->outgoing_fd);
    discard_response_resource(worker);
    free(worker->transmit);
    free(worker->output);
    free(worker);
    *handle = nullptr;
    return socket_result < 0 ? socket_result : process_result;
}

int gb_worker_cpu_time(struct gb_worker *worker, uint64_t *ns)
{
    int r = owned(worker);
    if (r || !ns)
        return r ? r : -EINVAL;
    if (worker->group)
        return worker->group->host ? gb_worker_cpu_time(worker->group->host, ns) : -ECHILD;
    if (worker->reaped || worker->phase == CLOSED || worker->pidfd < 0)
        return -ECHILD;
    if (!worker->process_clock) {
        struct pidfd_info info = {.mask = PIDFD_INFO_PID};
        if (ioctl(worker->pidfd, PIDFD_GET_INFO, &info) < 0)
            return -errno;
        if (!(info.mask & PIDFD_INFO_PID) || !info.pid || info.pid > INT32_MAX)
            return -ECHILD;
        r = clock_getcpuclockid((pid_t)info.pid, &worker->process_clock);
        if (r)
            return -r;
    }
    struct timespec t;
    if (clock_gettime(worker->process_clock, &t) < 0)
        return -errno;
    *ns = (uint64_t)t.tv_sec * UINT64_C(1000000000) + (uint64_t)t.tv_nsec;
    return 0;
}
int gb_worker_identity(const struct gb_worker *worker, uint64_t *epoch)
{
    int result = owned(worker);
    if (result < 0 || !epoch)
        return result < 0 ? result : -EINVAL;
    *epoch = worker->epoch;
    return 0;
}

int gb_worker_memory_pages(const struct gb_worker *worker, uint32_t *pages)
{
    int result = owned(worker);
    if (result < 0 || !pages)
        return result < 0 ? result : -EINVAL;
    *pages = worker->memory_pages;
    return 0;
}

static int group_owned(const struct gb_worker_group *g)
{
    if (!g)
        return -EINVAL;
    return g->owner != &owner_cookie ? -EXDEV : 0;
}

static void group_enqueue(struct gb_worker_group *g, struct gb_worker *w)
{
    if (w->group_prev || g->queue_head == w || g->active == w)
        return;
    w->group_prev = g->queue_tail;
    w->group_next = nullptr;
    if (g->queue_tail)
        g->queue_tail->group_next = w;
    else
        g->queue_head = w;
    g->queue_tail = w;
}

static void group_dequeue(struct gb_worker_group *g, struct gb_worker *w)
{
    if (g->active == w)
        g->active = nullptr;
    if (!w->group_prev && g->queue_head != w)
        return;
    if (w->group_prev)
        w->group_prev->group_next = w->group_next;
    else
        g->queue_head = w->group_next;
    if (w->group_next)
        w->group_next->group_prev = w->group_prev;
    else
        g->queue_tail = w->group_prev;
    w->group_prev = w->group_next = nullptr;
}

static void group_fail_member(struct gb_worker *m, int reason, const struct gb_wasm_error *diag,
                              const struct gb_worker_usage *usage)
{
    if (m->phase == CLOSED)
        return;
    end_input_borrow(m);
    if (m->phase == REPLY)
        discard_response_resource(m);
    if (diag && diag->error && !m->diagnostic.error)
        m->diagnostic = *diag;
    if (reason && !m->reason) {
        m->reason = reason;
        m->failure_pending = true;
    }
    if (usage && usage->available)
        m->usage = *usage;
    m->group_op = GROUP_OP_NONE;
    m->phase = CLOSED;
    m->closed_pending = true;
    notify_parent(m);
}

static void group_fail_all(struct gb_worker_group *g, int reason)
{
    if (!g->error)
        g->error = reason ? reason : -ECHILD;
    if (g->host && g->host->phase != CLOSED)
        (void)gb_worker_abort(g->host, g->error);
    g->active = nullptr;
    while (g->queue_head)
        group_dequeue(g, g->queue_head);
    for (struct gb_worker *m = g->members_head; m; m = m->member_next) {
        if (m->phase != CLOSED) {
            if (!m->reason) {
                m->reason = g->error;
                m->failure_pending = true;
            }
            end_input_borrow(m);
            m->group_op = GROUP_OP_NONE;
            m->phase = ABORTING;
            notify_parent(m);
        }
    }
}

static void host_observed(void *context)
{
    struct gb_worker_group *g = context;
    if (!g->in_progress)
        (void)group_progress_internal(g);
}

static int group_submit_next(struct gb_worker_group *g)
{
    if (!g->ready || g->stopping || g->closed || g->error || g->active || !g->queue_head ||
        !g->host || g->host->phase != IDLE)
        return 0;
    struct gb_worker *m = g->queue_head;
    group_dequeue(g, m);
    uint64_t seq = 0;
    int r = 0;
    if (m->group_op == GROUP_OP_ATTACH) {
        r = gb_worker_invoke_resource(g->host, m->group_prefix, 44, m->outgoing_fd, m->deadline,
                                      &seq);
        close_resource(&m->outgoing_fd);
    } else if (m->group_op == GROUP_OP_DETACH) {
        gb_put_u64(m->group_prefix, m->epoch);
        gb_put_u32(m->group_prefix + 8, 1);
        r = gb_worker_invoke(g->host, m->group_prefix, 12, m->deadline, &seq);
    } else if (m->group_op == GROUP_OP_INVOKE_BUF) {
        uint32_t body_len = m->transmit ? gb_get_u32(m->transmit + 8) : 0;
        uint8_t *dst = nullptr;
        r = gb_worker_prepare_invoke(g->host, 12 + body_len, m->deadline, &dst, &seq);
        if (!r) {
            gb_put_u64(dst, m->epoch);
            gb_put_u32(dst + 8, 0);
            if (body_len)
                memcpy(dst + 12, m->transmit + GB_WORKER_HEADER_BYTES, body_len);
            r = gb_worker_commit_invoke(g->host);
        }
    } else if (m->group_op == GROUP_OP_INVOKE_BORROWED) {
        uint32_t total = 12 + m->prefix_length + m->body_length;
        uint8_t *dst = nullptr;
        r = gb_worker_prepare_invoke(g->host, total, m->deadline, &dst, &seq);
        if (!r) {
            gb_put_u64(dst, m->epoch);
            gb_put_u32(dst + 8, 0);
            if (m->prefix_length)
                memcpy(dst + 12, m->prefix, m->prefix_length);
            if (m->body_length)
                memcpy(dst + 12 + m->prefix_length, m->body, m->body_length);
            r = gb_worker_commit_invoke(g->host);
        }
    } else if (m->group_op == GROUP_OP_INVOKE_GATHER) {
        struct gb_worker_input *in = m->input;
        r = gb_worker_input_prepare(&g->host_input, g->host, in->count + 1, m->deadline, &seq);
        if (!r) {
            gb_put_u64(m->group_prefix, m->epoch);
            gb_put_u32(m->group_prefix + 8, 0);
            r = gb_worker_input_append(g->host_input, m->group_prefix, 12);
            for (uint32_t i = 0; !r && i < in->count; ++i)
                r = gb_worker_input_append(g->host_input, in->spans[i].iov_base,
                                           (uint32_t)in->spans[i].iov_len);
            if (!r)
                r = gb_worker_input_commit(g->host_input);
            else
                (void)gb_worker_input_discard(g->host_input);
        }
    } else
        r = -EPROTO;
    if (r < 0) {
        group_fail_member(m, r, nullptr, nullptr);
        return 0;
    }
    g->active = m;
    return 0;
}

static int group_handle_result(struct gb_worker_group *g, struct gb_worker *m,
                               const struct gb_worker_notice *notice)
{
    uint8_t op = m->group_op;
    m->group_op = GROUP_OP_NONE;
    end_input_borrow(m);
    if (notice->status) {
        group_fail_member(m, notice->status, &notice->diagnostic, nullptr);
        group_fail_all(g, notice->status);
        return 0;
    }
    if (op == GROUP_OP_ATTACH || op == GROUP_OP_DETACH) {
        if (notice->records != 1 || notice->length < 8)
            return -EPROTO;
        uint32_t rec_len = gb_get_u32(notice->bytes);
        if (rec_len != notice->length - 4 || rec_len < 4)
            return -EPROTO;
        int32_t status = (int32_t)gb_get_u32(notice->bytes + 4);
        if (op == GROUP_OP_DETACH) {
            if (status || rec_len != 4)
                return -EPROTO;
            m->phase = CLOSED;
            m->closed_pending = true;
            notify_parent(m);
            return 0;
        }
        if (status < 0) {
            if (rec_len < 12)
                return -EPROTO;
            struct gb_wasm_error diag = {.stage = (enum gb_wasm_stage)gb_get_u32(notice->bytes + 8),
                                         .error = status,
                                         .guest_status = (int32_t)gb_get_u32(notice->bytes + 12)};
            uint32_t dlen = rec_len - 12;
            if (dlen < sizeof(diag.detail) && dlen)
                memcpy(diag.detail, notice->bytes + 16, dlen);
            m->response = (struct gb_worker_header){
                .epoch = m->epoch, .sequence = 0, .status = status, .type = GB_WORKER_READY};
            m->diagnostic = diag;
            m->reason = status;
            m->response_ready = true;
            m->phase = CLOSED;
            m->closed_pending = true;
            notify_parent(m);
            return 0;
        }
        uint32_t init_len = rec_len - 4;
        uint32_t init_recs = 0;
        if (status > 0 && (uint32_t)status <= 4194304u)
            m->memory_pages = (uint32_t)status;
        if (init_len) {
            if (gb_worker_records(notice->bytes + 8, init_len, &init_recs) < 0)
                return -EPROTO;
            if (init_len > m->output_capacity) {
                void *grown = realloc(m->output, init_len);
                if (!grown)
                    return -ENOMEM;
                m->output = grown;
                m->output_capacity = init_len;
            }
            memcpy(m->output, notice->bytes + 8, init_len);
        }
        m->response = (struct gb_worker_header){
            .epoch = m->epoch, .sequence = 0, .length = init_len, .type = GB_WORKER_READY};
        m->response_records = init_recs;
        m->response_ready = true;
        m->phase = IDLE;
        notify_parent(m);
        return 0;
    }
    if (notice->length > m->limits.max_output_bytes)
        return -EPROTO;
    if (notice->length) {
        if (notice->length > m->output_capacity) {
            void *grown = realloc(m->output, notice->length);
            if (!grown)
                return -ENOMEM;
            m->output = grown;
            m->output_capacity = notice->length;
        }
        memcpy(m->output, notice->bytes, notice->length);
    }
    if (g->host && g->host->memory_pages) {
        m->memory_pages = g->host->memory_pages;
        g->host->memory_pages = 0;
    }
    m->response = (struct gb_worker_header){.epoch = m->epoch,
                                            .sequence = m->sequence,
                                            .length = notice->length,
                                            .type = GB_WORKER_RESULT};
    m->response_records = notice->records;
    m->diagnostic = (struct gb_wasm_error){};
    m->response_ready = true;
    m->phase = IDLE;
    notify_parent(m);
    return 0;
}

static int group_progress_internal(struct gb_worker_group *g)
{
    if (!g || g->closed || g->in_progress)
        return 0;
    g->in_progress = true;
    int r = g->host ? gb_worker_progress(g->host) : 0;
    struct gb_worker_notice notice;
    if (!r) {
        while (g->host && (r = gb_worker_next(g->host, &notice)) > 0) {
            if (notice.kind == GB_WORKER_NOTICE_READY) {
                if (notice.status || notice.length)
                    group_fail_all(g, notice.status ? notice.status : -EPROTO);
                else
                    g->ready = true;
            } else if (notice.kind == GB_WORKER_NOTICE_RESULT) {
                struct gb_worker *m = g->active;
                g->active = nullptr;
                if (!m) {
                    group_fail_all(g, -EPROTO);
                } else {
                    int hr = group_handle_result(g, m, &notice);
                    if (hr < 0)
                        group_fail_all(g, hr);
                }
            } else if (notice.kind == GB_WORKER_NOTICE_FAILED) {
                if (g->active) {
                    struct gb_worker *m = g->active;
                    g->active = nullptr;
                    if (!m->diagnostic.error && g->host->diagnostic.error)
                        m->diagnostic = g->host->diagnostic;
                    if (!m->reason) {
                        m->reason = notice.status;
                        m->failure_pending = true;
                    }
                    end_input_borrow(m);
                    m->group_op = GROUP_OP_NONE;
                    m->phase = ABORTING;
                }
                group_fail_all(g, notice.status);
            } else if (notice.kind == GB_WORKER_NOTICE_CLOSED) {
                g->closed = true;
                if (notice.status && !g->error)
                    g->error = notice.status;
                g->active = nullptr;
                while (g->queue_head)
                    group_dequeue(g, g->queue_head);
                for (struct gb_worker *m = g->members_head; m; m = m->member_next) {
                    if (m->phase != CLOSED)
                        group_fail_member(m, g->error ? g->error : (g->stopping ? 0 : -ECHILD),
                                          &g->host->diagnostic, &notice.usage);
                }
            }
        }
    }
    if (r >= 0 && !g->closed) {
        while (!g->active && g->queue_head && g->ready && !g->stopping && !g->error &&
               g->host->phase == IDLE) {
            (void)group_submit_next(g);
        }
        if (g->stopping && !g->active && !g->queue_head && g->host && g->host->phase == IDLE) {
            uint64_t now, end;
            if (!gb_sys_monotonic(&now)) {
                end = now < UINT64_MAX - 5'000'000'000 ? now + 5'000'000'000 : UINT64_MAX - 1;
                (void)gb_worker_shutdown(g->host, end);
            }
        }
    }
    g->in_progress = false;
    return r < 0 ? r : 0;
}

int gb_worker_group_create(struct gb_worker_group **out, struct gb_reactor *reactor, uint64_t epoch,
                           const char *executable, uint32_t max_input_bytes,
                           uint32_t max_output_bytes, uint64_t deadline_ns)
{
    if (!out)
        return -EINVAL;
    *out = nullptr;
    if (!reactor || !epoch || !executable || max_input_bytes < 64 || max_output_bytes < 64 ||
        !deadline_ns || deadline_ns == UINT64_MAX)
        return -EINVAL;
    struct gb_worker_group *g = calloc(1, sizeof(*g));
    if (!g)
        return -ENOMEM;
    g->owner = &owner_cookie;
    g->reactor = reactor;
    g->epoch = epoch;
    struct gb_wasm_limits host_limits = {.stack_bytes = 65536,
                                         .max_memory_pages = 65536,
                                         .max_input_bytes = max_input_bytes,
                                         .max_output_bytes = max_output_bytes,
                                         .capabilities = GB_WASM_CAP_MONOTONIC};
    int r = start_worker(&g->host, reactor, epoch, executable, -1, &host_limits, deadline_ns,
                         GB_WORKER_GROUP, -1, -1, nullptr, false);
    if (r < 0 && !g->host) {
        free(g);
        return r;
    }
    *out = g;
    if (g->host)
        (void)gb_worker_observe(g->host, host_observed, g);
    if (r < 0)
        group_fail_all(g, r);
    return r;
}

int gb_worker_group_progress(struct gb_worker_group *group)
{
    int r = group_owned(group);
    return r ? r : group_progress_internal(group);
}

int gb_worker_group_status(const struct gb_worker_group *group, uint32_t *members, bool *ready,
                           bool *closed, int *error)
{
    int r = group_owned(group);
    if (r)
        return r;
    if (members)
        *members = group->member_count;
    if (ready)
        *ready = group->ready && !group->stopping && !group->closed && !group->error;
    if (closed)
        *closed = group->closed;
    if (error)
        *error = group->error;
    return 0;
}

int gb_worker_group_pidfd(const struct gb_worker_group *group, int *pidfd)
{
    int r = group_owned(group);
    if (r || !pidfd)
        return r ? r : -EINVAL;
    if (!group->host || group->host->pidfd < 0 || group->closed)
        return -ECHILD;
    *pidfd = group->host->pidfd;
    return 0;
}

int gb_worker_group_stop(struct gb_worker_group *group, uint64_t deadline_ns)
{
    int r = group_owned(group);
    if (r)
        return r;
    if (!deadline_ns || deadline_ns == UINT64_MAX)
        return -EINVAL;
    group->stopping = true;
    if (group->host && group->host->phase == STARTING)
        (void)gb_worker_abort(group->host, 0);
    return group_progress_internal(group);
}

int gb_worker_group_abort(struct gb_worker_group *group, int reason)
{
    int r = group_owned(group);
    if (r || reason > 0)
        return r ? r : -EINVAL;
    group_fail_all(group, reason);
    return group_progress_internal(group);
}

int gb_worker_group_destroy(struct gb_worker_group **handle)
{
    if (!handle)
        return -EINVAL;
    struct gb_worker_group *g = *handle;
    if (!g)
        return 0;
    int r = group_owned(g);
    if (r)
        return r;
    if (!g->closed || g->member_count)
        return -EBUSY;
    r = gb_worker_input_destroy(&g->host_input);
    if (r)
        return r;
    r = gb_worker_destroy(&g->host);
    if (r && g->host)
        return r;
    free(g);
    *handle = nullptr;
    return r;
}

int gb_worker_start_grouped(struct gb_worker **out, struct gb_worker_group *group, uint64_t epoch,
                            int artifact_fd, const struct gb_wasm_limits *limits,
                            uint64_t deadline_ns)
{
    if (!out)
        return -EINVAL;
    *out = nullptr;
    int r = group_owned(group);
    if (r)
        return r;
    if (group->stopping || group->closed || group->error)
        return group->error ? group->error : -ESHUTDOWN;
    if (!epoch || epoch == group->epoch || artifact_fd < 0 || !limits || !limits->stack_bytes ||
        !limits->max_memory_pages || limits->max_memory_pages > GB_WASM_MAX_PAGES ||
        !limits->max_input_bytes || limits->max_output_bytes < 4 ||
        (limits->capabilities & (GB_WASM_CAP_CALENDAR | GB_WASM_CAP_ENTROPY)) ||
        (limits->capabilities & ~GB_WASM_CAP_ALL) || !deadline_ns || deadline_ns == UINT64_MAX)
        return -EINVAL;
    if (group->host && (12u + limits->max_input_bytes > group->host->limits.max_input_bytes ||
                        limits->max_output_bytes > group->host->limits.max_output_bytes))
        return -EMSGSIZE;
    int seals = fcntl(artifact_fd, F_GET_SEALS);
    if (seals < 0)
        return -errno;
    constexpr int required = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;
    if ((seals & required) != required)
        return -EPERM;
    uint64_t now;
    r = gb_sys_monotonic(&now);
    if (r < 0 || now >= deadline_ns)
        return r < 0 ? r : -ETIMEDOUT;
    int dup_fd = fcntl(artifact_fd, F_DUPFD_CLOEXEC, 3);
    if (dup_fd < 0)
        return -errno;
    struct gb_worker *w = calloc(1, sizeof(*w));
    if (!w) {
        (void)close(dup_fd);
        return -ENOMEM;
    }
    *w = (struct gb_worker){.sink = {dispatch_worker},
                            .owner = &owner_cookie,
                            .reactor = group->reactor,
                            .epoch = epoch,
                            .limits = *limits,
                            .image = GB_WORKER_AOT,
                            .phase = STARTING,
                            .deadline = deadline_ns,
                            .pidfd = -1,
                            .socket_fd = -1,
                            .incoming_fd = -1,
                            .response_fd = -1,
                            .outgoing_fd = dup_fd,
                            .group = group,
                            .group_op = GROUP_OP_ATTACH};
    gb_put_u64(w->group_prefix, epoch);
    gb_put_u32(w->group_prefix + 8, limits->stack_bytes);
    gb_put_u32(w->group_prefix + 12, limits->max_memory_pages);
    gb_put_u32(w->group_prefix + 16, limits->max_input_bytes);
    gb_put_u32(w->group_prefix + 20, limits->max_output_bytes);
    gb_put_u32(w->group_prefix + 24, limits->capabilities);
    gb_put_u64(w->group_prefix + 28, limits->address_bytes);
    gb_put_u64(w->group_prefix + 36, limits->icu_bytes);
    w->member_next = group->members_head;
    if (group->members_head)
        group->members_head->member_prev = w;
    group->members_head = w;
    ++group->member_count;
    group_enqueue(group, w);
    *out = w;
    return group_progress_internal(group);
}
