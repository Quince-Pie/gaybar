#ifndef GAYBAR_APP_LIVE_H
#define GAYBAR_APP_LIVE_H
#include "model/binding.h"
#include "reactor/reactor.h"
struct gb_live;
struct gb_live_options {
    const char *cpu_source, *memory_source;
    uint64_t interval_ns;
    uint32_t text_bytes;
};
/* CPU/memory diagnostic composition. Owns six fresh consecutive reactor epochs
 * starting at first_epoch; one provider per machine, independent of outputs. */
[[nodiscard]] int gb_live_start(struct gb_live **out, struct gb_reactor *reactor,
                                uint64_t first_epoch, const struct gb_live_options *options);
[[nodiscard]] int gb_live_progress(struct gb_live *live);
[[nodiscard]] int gb_live_wait_deadline(struct gb_live *live, uint64_t upper, uint64_t *deadline);
struct gb_text_snapshot *gb_live_snapshot(struct gb_live *live);
void gb_live_stop(struct gb_live *live);
bool gb_live_closed(const struct gb_live *live);
[[nodiscard]] int gb_live_destroy(struct gb_live **live);
#endif
