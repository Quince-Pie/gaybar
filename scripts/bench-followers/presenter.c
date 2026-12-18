#define _GNU_SOURCE
#include "render/protocol.h"
#include "scene/box_tree.h"
#include "scene/image.h"
#include "scene/presentation.h"
#include "style_fixture.h"
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

/* All timings call exported APIs on a fully initialized KDL scene. The build,
 * frame publication and steady calls are reported independently. */
struct fixture {
    struct gb_epoch_allocator epochs;
    struct gb_declarations *decl;
    struct gb_view_snapshot *view;
    struct gb_style_engine *style;
    struct gb_style_sheet *sheet;
    struct gb_box_tree *tree;
    struct gb_presentation_program *program;
    struct gb_text_budget *text;
    struct gb_presentation_state *state;
    struct gb_presentation_snapshot *snapshot;
    uint64_t *followers;
    uint64_t *permuted;
    uint64_t count, views, target, active;
    uint8_t *patch;
    uint32_t capacity;
};
static volatile uint64_t observable;
static uint64_t nanos(void)
{
    struct timespec t;
    CHECK(clock_gettime(CLOCK_MONOTONIC_RAW, &t) == 0);
    return (uint64_t)t.tv_sec * UINT64_C(1000000000) + t.tv_nsec;
}
static int compare_u64(const void *a, const void *b)
{
    uint64_t first = *(const uint64_t *)a, second = *(const uint64_t *)b;
    return (first > second) - (first < second);
}
static void publish(struct fixture *f)
{
    int r = gb_presentation_begin(f->state, f->view);
    while (r == 0)
        r = gb_presentation_progress(f->state, 512);
    CHECK(r > 0);
    gb_presentation_snapshot_release(f->snapshot);
    f->snapshot = gb_presentation_capture(f->state);
    CHECK(f->snapshot);
}
static void build_fixture(struct fixture *f, uint32_t count, uint32_t padding)
{
    *f = (struct fixture){.count = count};
    char *source = nullptr;
    size_t bytes = 0;
    FILE *file = open_memstream(&source, &bytes);
    CHECK(file);
    fputs("schema 1\nview helper layout=column { text \"anchor\"; }\n"
          "view pill layout=row { style follower=#true; text \"pill\"; }\n"
          "view main layout=row {\n use helper\n",
          file);
    uint64_t emitted = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint64_t boundary = (uint64_t)padding * (i + 1) / count;
        for (; emitted < boundary; ++emitted)
            fputs(" text \"padding\"\n", file);
        fputs(" use pill\n", file);
    }
    for (; emitted < padding; ++emitted)
        fputs(" text \"padding\"\n", file);
    fputs(" row { text \"target\"; }\n}\noutput view=main height=32\n", file);
    CHECK(!fclose(file));
    f->decl = style_compile(source);
    free(source);
    f->view = style_snapshot(f->decl, "main");
    const struct gb_view_topology *topology = gb_view_snapshot_topology(f->view);
    const struct gb_view_node *nodes = gb_view_topology_nodes(topology);
    f->views = gb_view_topology_count(topology);
    f->followers = calloc((size_t)count + 1, sizeof(*f->followers));
    f->permuted = calloc((size_t)count + 1, sizeof(*f->permuted));
    CHECK(f->followers && f->permuted);
    uint64_t used = 0;
    for (uint64_t i = 1; i < f->views; ++i) {
        if (gb_view_node_kind(nodes + i) == GB_VIEW_ROW) {
            CHECK(used <= count);
            f->followers[used++] = i;
        }
    }
    CHECK(used == (uint64_t)count + 1);
    f->target = f->followers[count];
    f->active = nodes[f->target].identity;
    CHECK(f->active);
    f->capacity = 96 + 32 * count;
    f->patch = malloc(f->capacity);
    CHECK(f->patch);
    memcpy(f->permuted, f->followers, count * sizeof(*f->permuted));
    uint64_t rng = 741329;
    for (uint32_t i = count; i > 1; --i) {
        rng ^= rng << 13;
        rng ^= rng >> 7;
        rng ^= rng << 17;
        uint32_t other = rng % i;
        uint64_t value = f->permuted[i - 1];
        f->permuted[i - 1] = f->permuted[other];
        f->permuted[other] = value;
    }
    gb_epoch_init(&f->epochs, 1000);
    struct gb_style_error error = {};
    CHECK(!gb_style_engine_create(&f->style, f->decl, 0, 0, 1 << 27));
    CHECK(!gb_style_sheet_prepare(f->style, f->view, &f->sheet, &error));
    CHECK(!gb_box_tree_prepare(f->sheet, 1 << 27, &f->tree, &error));
    CHECK(!gb_presentation_program_create(&f->program, f->tree, f->view, 1 << 27, &error));
    CHECK(!gb_text_budget_create(&f->text, 1 << 25));
    CHECK(!gb_presentation_state_create(&f->state, f->program, &f->epochs, f->text, 1 << 23,
                                        1 << 27));
    publish(f);
}
/* Building just the stage that owns the lookup includes allocation, construction,
 * budget accounting and teardown. Its prepared inputs survive each sample. */
static uint64_t program_lifetime(struct fixture *f)
{
    struct gb_style_error error = {};
    struct gb_presentation_program *program = nullptr;
    CHECK(!gb_presentation_program_create(&program, f->tree, f->view, 1 << 27, &error));
    size_t bytes = gb_presentation_program_allocation(program);
    gb_presentation_program_release(program);
    return bytes;
}
static void destroy_fixture(struct fixture *f)
{
    free(f->patch);
    free(f->followers);
    free(f->permuted);
    gb_presentation_snapshot_release(f->snapshot);
    gb_presentation_state_destroy(&f->state);
    gb_text_budget_release(f->text);
    gb_presentation_program_release(f->program);
    gb_box_tree_release(f->tree);
    gb_style_sheet_release(f->sheet);
    gb_style_engine_destroy(&f->style);
    gb_view_snapshot_release(f->view);
    gb_declarations_destroy(&f->decl);
}
static void check_queries(struct fixture *f)
{
    uint64_t out = 777;
    uint32_t follower_aliases = 0;
    uint64_t template_owner = UINT64_MAX, template_view = UINT64_MAX;
    for (uint64_t view = 0; view < f->views; ++view) {
        struct gb_box_node physical;
        CHECK(!gb_box_tree_node(f->tree, gb_box_tree_owner(f->tree, view), &physical));
        if (physical.view == view)
            continue;
        CHECK(gb_presentation_get_follower_target(f->snapshot, view, &out) == -ENOENT &&
              out == 777);
        CHECK(gb_presentation_set_follower_target(f->state, view, 0) == -ENOENT);
        uint64_t saved = 0;
        if (!gb_presentation_get_follower_target(f->snapshot, physical.view, &saved)) {
            ++follower_aliases;
            CHECK(gb_presentation_set_follower_target(f->state, physical.view, view) == -ENOENT);
        } else {
            template_view = view;
            template_owner = physical.view;
        }
    }
    CHECK(follower_aliases == f->count && template_view != UINT64_MAX);
    if (f->count) {
        CHECK(gb_presentation_set_follower_target(f->state, f->followers[0], template_view) == 1);
        publish(f);
        uint64_t effective = 0;
        CHECK(!gb_presentation_get_follower_target(f->snapshot, f->followers[0], &effective) &&
              effective == template_owner);
        CHECK(gb_presentation_set_follower_target(f->state, f->followers[0], UINT64_MAX) == 1);
        publish(f);
    }
    uint64_t missing[] = {f->target, 0, f->views, UINT64_MAX};
    for (size_t i = 0; i < sizeof(missing) / sizeof(missing[0]); ++i) {
        CHECK(gb_presentation_get_follower_target(f->snapshot, missing[i], &out) == -ENOENT &&
              out == 777);
        CHECK(gb_presentation_set_follower_target(f->state, missing[i], 0) == -ENOENT);
    }
    CHECK(gb_presentation_get_follower_target(nullptr, 0, &out) == -EINVAL);
    CHECK(gb_presentation_set_follower_target(nullptr, 0, 0) == -EINVAL);
    for (uint32_t i = 0; i < f->count; ++i) {
        uint64_t source = f->followers[i];
        CHECK(!gb_presentation_get_follower_target(f->snapshot, source, &out) && out == UINT64_MAX);
        CHECK(gb_presentation_set_follower_target(f->state, source, source) == -ENOENT);
        CHECK(gb_presentation_set_follower_target(f->state, source, f->views) == -ENOENT);
        CHECK(gb_presentation_set_follower_target(f->state, source + 1, 0) == -ENOENT);
        CHECK(gb_presentation_set_follower_target(f->state, source, 0) == 1);
        CHECK(gb_presentation_set_follower_target(f->state, source, 0) == 0);
    }
    struct gb_presentation_snapshot *original = f->snapshot;
    gb_presentation_snapshot_acquire(original);
    publish(f);
    for (uint32_t i = 0; i < f->count; ++i) {
        uint64_t source = f->followers[i];
        CHECK(!gb_presentation_get_follower_target(original, source, &out) && out == UINT64_MAX);
        CHECK(!gb_presentation_get_follower_target(f->snapshot, source, &out) && out == 0);
        CHECK(gb_presentation_set_follower_target(f->state, source, UINT64_MAX) == 1);
    }
    gb_presentation_snapshot_release(original);
    publish(f);
    for (uint32_t i = 0; i < f->count; ++i) {
        CHECK(!gb_presentation_get_follower_target(f->snapshot, f->followers[i], &out) &&
              out == UINT64_MAX);
        CHECK(gb_presentation_set_follower_target(f->state, f->followers[i], f->target) == 1);
    }
    publish(f);
}
enum measurement {
    get_ordered,
    get_permuted,
    get_absent,
    unchanged,
    absent_setter,
    update_publish,
    construction,
    automatic,
    measurement_count
};
static const char *const operations[] = {"get-ordered",
                                         "get-permuted",
                                         "get-nonfollower",
                                         "unchanged-set",
                                         "set-nonfollower",
                                         "update-publish-get-all",
                                         "program-create-release",
                                         "pointer-publish-encode"};
static uint64_t run(struct fixture *f, enum measurement m, uint32_t loops)
{
    uint64_t sum = 0;
    uint32_t count = f->count ? f->count : 1;
    for (uint32_t k = 0; k < loops; ++k) {
        switch (m) {
        case automatic: {
            bool active = !(k & 1);
            CHECK(gb_presentation_set_pointer_state(f->state, 0, active ? f->active : 0) == 1);
            struct gb_presentation_snapshot *previous = f->snapshot;
            gb_presentation_snapshot_acquire(previous);
            publish(f);
            uint32_t length = 0;
            CHECK(!gb_presentation_encode_patch(previous, f->snapshot, 777, f->patch, f->capacity,
                                                &length));
            gb_presentation_snapshot_release(previous);
            struct gb_render_patch_header hdr;
            CHECK(!gb_render_patch_header_read(f->patch, length, &hdr));
            CHECK(hdr.op_count == f->count);
            sum += length + f->patch[length - 1];
            break;
        }
        case construction:
            sum += program_lifetime(f);
            break;
        case update_publish: {
            bool root = (k & 1) == 0;
            uint64_t target = root ? 0 : f->target, out = 0;
            for (uint32_t i = 0; i < f->count; ++i)
                sum +=
                    (uint64_t)gb_presentation_set_follower_target(f->state, f->permuted[i], target);
            publish(f);
            for (uint32_t i = 0; i < f->count; ++i) {
                sum += (uint64_t)gb_presentation_get_follower_target(f->snapshot, f->permuted[i],
                                                                     &out);
                sum += out;
            }
            break;
        }
        case get_ordered:
        case get_permuted: {
            const uint64_t *v = m == get_ordered ? f->followers : f->permuted;
            uint64_t out = 0;
            for (uint32_t i = 0; i < count; ++i) {
                sum += (uint64_t)gb_presentation_get_follower_target(f->snapshot, v[i], &out);
                sum += out;
            }
            break;
        }
        case get_absent: {
            uint64_t out = 0;
            for (uint32_t i = 0; i < count; ++i)
                sum += (uint64_t)gb_presentation_get_follower_target(f->snapshot,
                                                                     f->permuted[i] + 1, &out);
            break;
        }
        case unchanged:
            for (uint32_t i = 0; i < count; ++i)
                sum += (uint64_t)gb_presentation_set_follower_target(f->state, f->permuted[i],
                                                                     f->target);
            break;
        case absent_setter:
            for (uint32_t i = 0; i < count; ++i)
                sum +=
                    (uint64_t)gb_presentation_set_follower_target(f->state, f->permuted[i] + 1, 0);
            break;
        default:
            abort();
        }
    }
    return sum;
}
int main(int argc, char **argv)
{
    if (argc < 4 || argc > 5 || (argc == 5 && strcmp(argv[4], "--check"))) {
        fputs("usage: presenter VARIANT FOLLOWERS PADDING [--check]\n", stderr);
        return 2;
    }
    const char *variant = argv[1];
    char *end = nullptr;
    unsigned long count = strtoul(argv[2], &end, 10);
    CHECK(*argv[2] && !*end && count <= UINT32_MAX);
    const unsigned long padding = strtoul(argv[3], &end, 10);
    CHECK(*argv[3] && !*end && padding <= UINT32_MAX);
    struct fixture f;
    build_fixture(&f, (uint32_t)count, (uint32_t)padding);
    check_queries(&f);
    if (argc == 5) {
        if (count) {
            for (uint32_t i = 0; i < f.count; ++i)
                CHECK(gb_presentation_set_follower_target(f.state, f.followers[i], UINT64_MAX) ==
                      1);
            publish(&f);
            (void)run(&f, automatic, 2);
        }
        printf("public follower contract passed for %lu followers and %" PRIu64 " views\n", count,
               f.views);
        destroy_fixture(&f);
        return 0;
    }
    enum { samples = 41 };
    for (enum measurement m = 0; m < measurement_count; ++m) {
        if (!count && (m == get_ordered || m == get_permuted || m == unchanged ||
                       m == update_publish || m == automatic))
            continue;
        uint32_t n = count ? count : 1;
        /* Cap large linear cases by comparisons as well as calls. Each method has
         * the same repetitions for this scenario. An even update batch always
         * ends at the public target so each following batch changes all rows. */
        uint32_t loops = 2500 / n + 1;
        if (m == automatic) {
            for (uint32_t i = 0; i < f.count; ++i)
                CHECK(gb_presentation_set_follower_target(f.state, f.followers[i], UINT64_MAX) ==
                      1);
            publish(&f);
        }
        if (m == update_publish || m == automatic)
            loops = 2 * (512 / n + 1);
        if (m == construction)
            loops = 1;
        uint64_t values[samples], result = 0;
        for (int s = -5; s < samples; ++s) {
            uint64_t begin = nanos();
            result = run(&f, m, loops);
            uint64_t finish = nanos();
            observable ^= result;
            if (s >= 0)
                values[s] = finish - begin;
        }
        qsort(values, samples, sizeof(*values), compare_u64);
        double denominator =
            loops * (m == update_publish || m == automatic || m == construction ? 1. : n);
        printf("%s,%lu,%" PRIu64 ",%s,%zu,%.3f,%.3f,%" PRIu64 "\n", variant, count, f.views,
               operations[m], gb_presentation_program_allocation(f.program),
               values[samples / 2] / denominator, values[samples - 1] / denominator, result);
        fflush(stdout);
    }
    destroy_fixture(&f);
    return 0;
}
