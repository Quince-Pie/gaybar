#ifndef GAYBAR_WALLPAPER_CACHE_H
#define GAYBAR_WALLPAPER_CACHE_H
#include "source/content.h"
#include <stddef.h>
#include <sys/stat.h>

/* Directory outlives cache readers and publishers. Cache misses can always
 * render to an anonymous memory file, including on a read-only or exhausted cache. */
struct gb_wall_cache {
    int directory;
    size_t bytes, high, low;
    unsigned scan_visits;
    struct gb_wall_cache_watch *watch;
};
enum { GB_WALL_CACHE_NAME = 192 };
void gb_wall_cache_key(char name[static GB_WALL_CACHE_NAME], const struct gb_content_id *source,
                       unsigned width, unsigned height, unsigned fit, unsigned crop);
int gb_wall_cache_read(const struct gb_wall_cache *cache, const char *name, size_t size);
int gb_wall_cache_allocate(const struct gb_wall_cache *cache, size_t size, bool *disk);
void gb_wall_cache_finish(struct gb_wall_cache *cache);
void gb_wall_cache_publish(struct gb_wall_cache *cache, int fd, const char *name, size_t size);
#endif
