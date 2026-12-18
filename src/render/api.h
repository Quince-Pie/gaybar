#ifndef GAYBAR_RENDER_API_H
#define GAYBAR_RENDER_API_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
struct gb_renderer;
/* GRT3 SDR paragraph job. See text.h and text.c for the checked style/prefix
 * encoder and 160-byte LE header. Physical extents derive from logical size and scale.
 * Payload: family strings, locale, ellipsis, features, axes, palette overrides,
 * then text. Native structs and pointers never cross IPC.
 * Slot begins with a 64-byte native control cacheline, then BGRA8888 pixels.
 * Zero max-lines allows wrapping;
 * a positive value ellipsizes at that line count. DROP is magic,total,id (16 bytes). */
enum {
    GB_RENDER_TEXT = 0x33545247,
    GB_RENDER_DROP = 0x31445247,
    GB_RENDER_HEADER = 160,
    GB_RENDER_CONTROL = 64
};
int gb_renderer_create(struct gb_renderer **out, uint64_t retained_bytes);
void gb_renderer_destroy(struct gb_renderer *renderer);
void gb_renderer_set_subpixel(struct gb_renderer *renderer, uint32_t subpixel);
uint32_t gb_renderer_subpixel(const struct gb_renderer *renderer);
bool gb_renderer_revalidate_fonts(struct gb_renderer *renderer);
uint64_t gb_renderer_font_reloads(const struct gb_renderer *renderer);
/* Process shutdown only, after all renderers and native device contexts. */
void gb_renderer_purge_caches(void);
int gb_renderer_execute(struct gb_renderer *renderer, int arena_fd, uint64_t arena_bytes,
                        const uint8_t *bytes, uint32_t length, uint64_t sequence,
                        uint32_t *unresolved);
struct gb_paragraph_metrics {
    float font_size, width, height, minimum, maximum, alphabetic, ideographic;
    uint64_t builds, relayouts, hits;
};
/* Native inspection of a retained paragraph; ENOENT means it was not cached.
 * Counters measure paragraph construction/layout, not individual HarfBuzz calls. */
int gb_renderer_metrics(struct gb_renderer *renderer, uint64_t identity,
                        struct gb_paragraph_metrics *metrics);
struct gb_text_measurement {
    double width, height, minimum, maximum, alphabetic, ideographic;
    uint32_t unresolved;
};
/* Renderer-local layout query over a current GRT3 text job. Uses its text,
 * typography, identity and scale, without mapping/writing pixels. width is a
 * nonnegative logical constraint; +infinity requests an unbounded intrinsic
 * probe. Returned metrics are logical units. The paragraph cache is shared with
 * drawing; output remains unchanged on failure, even when cache retention is
 * unavailable. This is a native API, not a second wire format. */
int gb_renderer_measure(struct gb_renderer *renderer, const uint8_t *bytes, uint32_t length,
                        double width, struct gb_text_measurement *measurement);
/* Linux process-shared, lock-free native publication. The C implementation owns
 * the atomic representation so C++ never aliases a C atomic with std::atomic. */
void gb_render_publish(void *control, uint64_t sequence);
uint64_t gb_render_observe(const void *control);
void gb_render_publish_scene(void *control, uint64_t sequence, uint64_t scene);
uint64_t gb_render_observe_scene(const void *control, uint64_t scene);
#ifdef __cplusplus
}
#endif
#endif
