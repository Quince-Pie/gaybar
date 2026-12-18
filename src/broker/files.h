#ifndef GAYBAR_BROKER_FILES_H
#define GAYBAR_BROKER_FILES_H
#include "config/schema.h"
#include "reactor/reactor.h"
#include "source/content.h"
#include <linux/openat2.h>
#include <linux/stat.h>
struct gb_file_requirement {
    const char *path;
    struct open_how how;
    uint32_t origin;
    enum gb_path_location location;
    uint8_t kind; /* Zero denotes the module. */
};
enum gb_file_identity : uint8_t { GB_FILE_INVALID, GB_FILE_OBJECT, GB_FILE_CONTENT };
struct gb_file_stamp {
    union {
        struct gb_content_id content;
        struct {
            uint64_t size, device, inode;
        };
    };
    enum gb_file_identity identity;
};
/* Unmaterialized block seeds and unverified module inputs cannot match a live instance. */
static inline bool gb_file_comparable(const struct gb_file_stamp *s)
{
    return s->identity != GB_FILE_INVALID;
}
struct gb_file_requirement gb_file_requirement(const struct gb_declarations *d, uint32_t provider,
                                               uint32_t grant);
uint32_t gb_file_stat_mask(uint8_t kind);
int gb_file_stamp(const struct statx *s, uint8_t kind, struct gb_file_stamp *out);
bool gb_file_stamp_equal(const struct gb_file_stamp *a, const struct gb_file_stamp *b);

int gb_file_lanes(const struct gb_declarations *d, uint32_t first, uint32_t providers, bool modules,
                  bool immutable_bundle, size_t budget, size_t lane_bytes, uint32_t *lanes);
struct gb_file_scan;
/* One immutable declaration directory. It owns its duplicate directory
 * descriptors. Paths/declarations live through teardown. */
int gb_file_scan_start(struct gb_file_scan **out, struct gb_reactor *r, uint64_t epoch,
                       struct gb_declarations *d, int root, int bundle, uint32_t parallelism,
                       size_t budget, uint64_t timeout_ns, const char *preparer,
                       bool immutable_bundle);
uint64_t gb_file_scan_deadline(const struct gb_file_scan *scan);
int gb_file_scan_progress(struct gb_file_scan *scan);
int gb_file_scan_result(const struct gb_file_scan *scan, uint32_t *origin);
const struct gb_file_stamp *gb_file_scan_provider(const struct gb_file_scan *scan,
                                                  uint32_t provider, uint32_t *count);
void gb_file_scan_cancel(struct gb_file_scan *scan);
int gb_file_scan_destroy(struct gb_file_scan **scan);
#endif
