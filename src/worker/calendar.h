#ifndef GAYBAR_WORKER_CALENDAR_H
#define GAYBAR_WORKER_CALENDAR_H
#include "protocol/value.h"
#include "runtime.h"

struct gb_civil_client;
int gb_wasm_calendar_create(struct gb_civil_client **out, const struct gb_wasm_limits *limits,
                            struct gb_wasm_error *error);
void gb_wasm_calendar_destroy(struct gb_civil_client **client);
int64_t gb_wasm_calendar_call(struct gb_civil_client *client, struct gb_bytes input,
                              uint8_t *output, uint32_t capacity);
#endif
