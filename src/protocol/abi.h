#ifndef GAYBAR_PROTOCOL_ABI_H
#define GAYBAR_PROTOCOL_ABI_H
#include <stdint.h>
/* One current module contract: scoped GBC1 configuration, derived stream
 * capabilities, cancellation intent/results, typed actions and bounded native
 * calendar formatting, table-scoped frames, typed image cells and asynchronous
 * finite block volumes and encoded image uploads. */
enum : uint32_t { GB_PROVIDER_ABI = 15 };
#endif
