#ifndef GAYBAR_GPU_FEEDBACK_H
#define GAYBAR_GPU_FEEDBACK_H
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#ifdef __cplusplus
extern "C" {
#endif

/* linux-dmabuf feedback. A prepared tranche is a sorted set of explicit or implicit
 * format/modifier pairs. Tranche order carries compositor preference. */
enum { GB_GPU_SCANOUT = 1, GB_GPU_SAMPLING = 2 };
struct gb_gpu_pair {
    uint32_t format, hi, lo;
};
struct gb_gpu_tranche {
    dev_t target;
    size_t end;
    uint32_t flags;
};
struct gb_gpu_offer;
struct gb_gpu_feedback;
/* Format-index errors report the incoming ordinal; duplicate errors report
 * the offending sorted ordinal within its identified tranche. */
struct gb_gpu_batch_error {
    int code;
    size_t tranche, entry;
};
static inline uint64_t gb_gpu_modifier(struct gb_gpu_pair p)
{
    return ((uint64_t)p.hi << 32) | p.lo;
}
int gb_gpu_feedback_create(struct gb_gpu_feedback **out, size_t bytes);
int gb_gpu_feedback_sibling(struct gb_gpu_feedback **out, struct gb_gpu_feedback *owner);
int gb_gpu_feedback_storage(struct gb_gpu_feedback *owner, size_t bytes, void **out);
void gb_gpu_feedback_free(struct gb_gpu_feedback *owner, void *memory, size_t bytes);
void gb_gpu_feedback_restart(struct gb_gpu_feedback *builder);
void gb_gpu_feedback_destroy(struct gb_gpu_feedback **builder);
/* The preparation owner can fault table pages. This entry consumes fd on
 * every path. A replacement invalidates the old index namespace immediately,
 * independently of success or failure of the containing feedback generation. */
int gb_gpu_feedback_table(struct gb_gpu_feedback *b, int fd, uint32_t bytes);
/* Only protocol versions 4 and 5 send main_device, once before the tranches. */
int gb_gpu_feedback_main_device(struct gb_gpu_feedback *b, const void *device, size_t bytes);
bool gb_gpu_offer_main_device(const struct gb_gpu_offer *offer, dev_t *device);
int gb_gpu_feedback_device(struct gb_gpu_feedback *b, const void *device, size_t bytes);
int gb_gpu_feedback_flags(struct gb_gpu_feedback *b, uint32_t flags);
int gb_gpu_feedback_indices(struct gb_gpu_feedback *b, const void *indices, size_t bytes);
int gb_gpu_feedback_tranche(struct gb_gpu_feedback *b);
/* Every done closes the current transaction. Errors preserve the published
 * offer; the next transaction may recover using the last valid table. A
 * repeated equivalent offer keeps its identity. Returned captures have an
 * independent immutable lifetime. */
typedef dev_t (*gb_gpu_device_identity)(void *context, dev_t original);
int gb_gpu_feedback_complete(struct gb_gpu_feedback *b, uint32_t protocol_version,
                             gb_gpu_device_identity canonical, void *context,
                             struct gb_gpu_batch_error *error);
int gb_gpu_feedback_done(struct gb_gpu_feedback *b, struct gb_gpu_batch_error *error);
struct gb_gpu_offer *gb_gpu_feedback_capture(const struct gb_gpu_feedback *b);
void gb_gpu_offer_acquire(struct gb_gpu_offer *offer);
void gb_gpu_offer_release(struct gb_gpu_offer *offer);
size_t gb_gpu_offer_tranches(const struct gb_gpu_offer *offer);
const struct gb_gpu_tranche *gb_gpu_offer_tranche(const struct gb_gpu_offer *offer, size_t i);
const struct gb_gpu_pair *gb_gpu_offer_pairs(const struct gb_gpu_offer *offer, size_t i,
                                             size_t *count);
bool gb_gpu_offer_contains(const struct gb_gpu_offer *offer, size_t i, uint32_t format,
                           uint64_t modifier);
int gb_gpu_offer_validate_devices(const struct gb_gpu_offer *offer,
                                  gb_gpu_device_identity canonical, void *context,
                                  struct gb_gpu_batch_error *diagnostic);
uint64_t gb_gpu_offer_revision(const struct gb_gpu_offer *offer);
/* Native selection scratch and retained queues share the offer's budget,
 * including overlap during growth. Caller holds the offer until deallocation. */
int gb_gpu_offer_allocate(const struct gb_gpu_offer *offer, size_t bytes, void **out);
void gb_gpu_offer_deallocate(const struct gb_gpu_offer *offer, void *memory, size_t bytes);
size_t gb_gpu_feedback_bytes(const struct gb_gpu_feedback *b);
size_t gb_gpu_feedback_peak(const struct gb_gpu_feedback *b);
#ifdef __cplusplus
}
#endif
#endif
