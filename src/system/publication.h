#ifndef GAYBAR_SYSTEM_PUBLICATION_H
#define GAYBAR_SYSTEM_PUBLICATION_H

#include <stddef.h>
#include <sys/types.h>

/* The directory is borrowed until discard. Only a successfully created or
 * linked private name belongs to this writer. An empty name means unnamed. */
struct gb_pending_file {
    int directory, fd;
    char name[25];
};
[[nodiscard]] int gb_pending_open(struct gb_pending_file *file, int directory);
[[nodiscard]] int gb_pending_write(struct gb_pending_file *file, const void *data, size_t length);
[[nodiscard]] int gb_pending_sync(const struct gb_pending_file *file);
[[nodiscard]] int gb_pending_publish(struct gb_pending_file *file, const char *name, bool replace);
void gb_pending_discard(struct gb_pending_file *file);
[[nodiscard]] int gb_directory_sync(int directory);

/* Stage an offline disk from an exclusively opened source description. Use a
 * coherent clone or a read lease where possible, otherwise recheck all data
 * against the staged copy. The file remains private until publication. */
[[nodiscard]] int gb_pending_copy_seed(struct gb_pending_file *file, int source, off_t size,
                                       bool *source_error);

#endif
