#ifndef GAYBAR_SYSTEM_SEALED_H
#define GAYBAR_SYSTEM_SEALED_H
#include "protocol/value.h"

/* Return a read-only-in-content, non-executable memfd positioned at byte zero. */
[[nodiscard]] int gb_sealed_bytes(const char *name, struct gb_bytes bytes);
#endif
