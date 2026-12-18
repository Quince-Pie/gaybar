#ifndef GAYBAR_APP_PREVIEW_H
#define GAYBAR_APP_PREVIEW_H
#include <stdint.h>
struct gb_declarations;
struct gb_dashboard_options;
struct gb_config_origin;
struct gb_configuration_options;
struct gb_preview_options {
    const char *text, *family, *locale, *output;
    uint64_t duration_ns, arena_bytes, cache_bytes, gpu_bytes;
    uint32_t height, buffers, foreground, background;
    float font_size, padding;
    bool live, graphite, switch_renderer, auto_renderer, builtin_default, verbose;
    const char *cpu_source, *memory_source;
    uint64_t interval_ns;
    /* Optional configured session; all owners borrowed through command exit. */
    struct gb_declarations *configuration;
    const struct gb_dashboard_options *dashboard;
    const struct gb_config_origin *origin;
    const struct gb_configuration_options *reload;
    const char *bar;
};
/* A process command. Irrecoverable transport/retirement failures terminate the
 * process without recycling unretired storage; normal exit drains all leases. */
[[nodiscard]] int gb_preview(const struct gb_preview_options *options);
#endif
