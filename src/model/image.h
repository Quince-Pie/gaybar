#ifndef GAYBAR_MODEL_IMAGE_H
#define GAYBAR_MODEL_IMAGE_H
#include "model.h"

enum : uint32_t {
    GB_MODEL_FIELD_BYTES = 20,
    GB_MODEL_IMAGE_MAGIC = 0x32504d47, /* GMP2 */
    GB_MODEL_IMAGE_VERSION = 0x20000 | GB_MODEL_FIELD_BYTES,
    GB_MODEL_IMAGE_HEADER = 32
};

/* Validate and construct relocatable metadata, gather it with the validated
 * input into a new memfd, then seal it. Success transfers an owned FD. The file
 * never has a writable mapping. allocation_limit includes
 * the eventual native view as well as the encoded image. No native pointers or
 * C structs are serialized. Expected validation/allocation errors publish no FD. */
[[nodiscard]] int gb_model_prepare_file(int *fd, const void *bytes, uint32_t length,
                                        size_t allocation_limit, struct gb_model_error *error);
/* Native-only adoption boundary: fd must be the successful output of our known
 * preparation service. Seals alone do not establish that provenance. This checks
 * sealing and image geometry in constant work, then adopts the producer's full
 * prepared invariant; it is NOT a validator for arbitrary files. Borrows fd only
 * during this call; the resulting mapping survives caller close/producer exit. */
[[nodiscard]] int gb_model_map_trusted(struct gb_model **model, int fd, size_t allocation_limit,
                                       struct gb_model_error *error);
#endif
