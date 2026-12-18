#ifndef GAYBAR_APP_RUN_H
#define GAYBAR_APP_RUN_H
#include <stdbool.h>
#include <stdint.h>
enum gb_run_renderer { GB_RUN_DECLARED, GB_RUN_SOFTWARE, GB_RUN_GRAPHITE, GB_RUN_AUTO };
struct gb_run_options {
    enum gb_run_renderer requested;
    const char *path, *display_path, *bar, *output;
    uint64_t duration_ns, arena_bytes, cache_bytes, gpu_bytes;
    uint32_t buffers;
    bool builtin_default, verbose;
    bool explicit_arena, explicit_cache, explicit_gpu, explicit_buffers;
};
int gb_run(const struct gb_run_options *options);
#endif
