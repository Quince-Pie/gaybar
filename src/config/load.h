#ifndef GAYBAR_CONFIG_LOAD_H
#define GAYBAR_CONFIG_LOAD_H
#include "service.h"
struct gb_config_origin {
    int directory;
    char *storage;
    const char *name;
};
/* Pin the parent once, before entering the display loop. Relative grants and
 * subsequent source replacements resolve against this same directory. */
int gb_config_origin_open(struct gb_config_origin *out, const char *path);
void gb_config_origin_close(struct gb_config_origin *origin);

struct gb_config_load;
struct gb_config_load_spec {
    const struct gb_config_origin *origin;
    const char *executable;
    size_t budget;
    uint32_t source_limit;
};
/* Borrows spec's origin and executable through destroy. Open, file reads,
 * parsing and worker retirement all progress without waiting in the caller. */
int gb_config_load_start(struct gb_config_load **out, struct gb_reactor *reactor, uint64_t epoch,
                         const struct gb_config_load_spec *spec, uint64_t deadline);
int gb_config_load_progress(struct gb_config_load *load);
int gb_config_load_take(struct gb_config_load *load, struct gb_configuration_result *out);
void gb_config_load_cancel(struct gb_config_load *load);
uint64_t gb_config_load_deadline(const struct gb_config_load *load);
bool gb_config_load_closed(const struct gb_config_load *load);
int gb_config_load_destroy(struct gb_config_load **load);
#endif
