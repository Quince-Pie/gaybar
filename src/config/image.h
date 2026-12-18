#ifndef GAYBAR_CONFIG_IMAGE_H
#define GAYBAR_CONFIG_IMAGE_H
#include "protocol/configuration.h"
struct gb_config_image {
    uint8_t *data;
    uint32_t length;
};
/* Native owned projection of a prepared subtree. No selection queue or other
 * heap scratch is needed; budget covers the exact new image. */
[[nodiscard]] int gb_config_project(const struct gb_config *source, uint32_t root, size_t budget,
                                    struct gb_config_image *out);
void gb_config_image_free(struct gb_config_image *image);
#endif
