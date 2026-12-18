#ifndef GAYBAR_TEST_STYLE_FIXTURE_H
#define GAYBAR_TEST_STYLE_FIXTURE_H
#ifdef __cplusplus
extern "C" {
#endif
#include "config/prepared.h"
#include "scene/styles.h"
#ifdef __cplusplus
}
#endif
#include "support.h"
#include <string.h>
#include <unistd.h>

static inline struct gb_declarations *style_compile(const char *text)
{
    int fd = -1;
    struct gb_schema_error error;
    struct gb_bytes span = {(const uint8_t *)text, (uint32_t)strlen(text)};
    int r = gb_declarations_prepare_file(&fd, span, 1 << 28, &error);
    if (r)
        fprintf(stderr, "%d at %u: %s\n%.160s\n", r, error.start, error.message,
                text + (error.start > 80 ? error.start - 80 : 0));
    CHECK(!r);
    struct gb_declarations *d = nullptr;
    CHECK(gb_declarations_map_trusted(&d, fd, 1 << 28) == 0 && close(fd) == 0);
    return d;
}
static inline uint32_t style_member(const struct gb_declarations *d, uint32_t root,
                                    const char *name)
{
    uint32_t id = 0;
    struct gb_bytes span = {(const uint8_t *)name, (uint32_t)strlen(name)};
    CHECK(gb_config_find(gb_declarations_input(d), root, span, &id) == 0);
    return id;
}
static inline struct gb_view_snapshot *style_snapshot(struct gb_declarations *d, const char *name)
{
    uint32_t source = style_member(d, style_member(d, 0, "views"), name), view = 0;
    while (view < gb_declarations_view_count(d) && gb_declarations_view(d, view)->source != source)
        ++view;
    CHECK(view < gb_declarations_view_count(d));
    struct gb_view_program *p = nullptr;
    CHECK(gb_view_program_create(&p, d, 1 << 26, nullptr) == 0);
    struct gb_epoch_allocator epochs;
    gb_epoch_init(&epochs, 1);
    struct gb_view_state *state = nullptr;
    CHECK(gb_view_state_create(&state, p, view, &epochs, 1 << 26) == 0);
    CHECK(!gb_view_program_sources(p) && gb_view_state_begin(state, nullptr, 0) == 0);
    int r;
    do {
        r = gb_view_state_progress(state, 10000);
    } while (!r);
    CHECK(r == 1);
    struct gb_view_snapshot *s = gb_view_state_snapshot(state);
    gb_view_state_destroy(&state);
    gb_view_program_release(p);
    return s;
}
#endif
