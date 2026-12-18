#ifndef GAYBAR_WORKER_RUNTIME_H
#define GAYBAR_WORKER_RUNTIME_H

#include "protocol/abi.h"
#include <stddef.h>
#include <stdint.h>

struct gb_wasm_module;
struct gb_artifact_view;
struct gb_artifact_mapping;

enum : uint32_t {
    GB_WASM_ABI = GB_PROVIDER_ABI,
    GB_WASM_CAP_MONOTONIC = 1,
    GB_WASM_CAP_CALENDAR = 2,
    GB_WASM_CAP_ENTROPY = 4,
    GB_WASM_CAP_ALL = GB_WASM_CAP_MONOTONIC | GB_WASM_CAP_CALENDAR | GB_WASM_CAP_ENTROPY
};

struct gb_wasm_limits {
    uint32_t stack_bytes;
    uint32_t max_memory_pages;
    uint32_t max_input_bytes;
    uint32_t max_output_bytes; /* Includes four-byte lengths for emitted records. */
    uint32_t capabilities;
    uint64_t calendar_epoch; /* Native owner identity; assigned by the worker. */
    uint64_t address_bytes, icu_bytes;
    uint32_t calendar_work;
};

enum gb_wasm_stage : uint8_t {
    GB_WASM_RUNTIME,
    GB_WASM_LOAD,
    GB_WASM_INSTANTIATE,
    GB_WASM_EXPORTS,
    GB_WASM_VERSION,
    GB_WASM_RESERVE,
    GB_WASM_INVOKE,
    GB_WASM_COMPILE,
    GB_WASM_ARTIFACT
};

struct gb_wasm_error {
    enum gb_wasm_stage stage;
    int error;
    int32_t guest_status;
    char detail[256];
};

/* One owner thread initializes the runtime before creating modules. Stop
 * refuses live instances. Workers use a separate process for this owner. */
[[nodiscard]] int gb_wasm_start(void);
[[nodiscard]] int gb_wasm_stop(void);

/* Accepts WebAssembly binary source, never untrusted native AOT artifacts.
 * Loader bytes are privately copied because WAMR may mutate them. Imports are
 * bar.emit and capability-checked bar.monotonic_ns/bar.calendar. No ambient WASI. */
[[nodiscard]] int gb_wasm_load(struct gb_wasm_module **out, const void *wasm, size_t length,
                               const struct gb_wasm_limits *limits, struct gb_wasm_error *error);
/* Native-only trust boundary: prepared must originate from the verified/sealed
 * output of our compiler service, never arbitrary module bytes or an AOT path. */
[[nodiscard]] int gb_wasm_load_prepared(struct gb_wasm_module **out,
                                        const struct gb_artifact_view *prepared,
                                        const struct gb_wasm_limits *limits,
                                        struct gb_wasm_error *error);
/* Zero-copy AOT ownership transfer: adopts the read-only sealed artifact
 * mapping for the module's lifetime and drops cold file-cache pages after
 * instantiation without allocating a private heap copy of .gba bytes. */
[[nodiscard]] int gb_wasm_adopt_prepared(struct gb_wasm_module **out,
                                         struct gb_artifact_mapping *artifact,
                                         const struct gb_wasm_limits *limits,
                                         struct gb_wasm_error *error);
[[nodiscard]] int gb_wasm_unload(struct gb_wasm_module **module);

/* ABI exports: bar_abi_version()->i32, bar_reserve(i32)->i32 (0 means failure),
 * bar_handle(i32,i32)->i32 (0 means success). All output is transactional per
 * invocation: a trap/import failure/guest error discards that invocation's output.
 * The returned encoded record list is borrowed until the next invoke or unload.
 * Each record is little-endian u32 length followed by that many bytes. */
[[nodiscard]] int gb_wasm_invoke(struct gb_wasm_module *module, const void *input, uint32_t length,
                                 const uint8_t **output, uint32_t *output_length,
                                 struct gb_wasm_error *error);
/* Successful startup may also emit a record list. Same borrow rule as invoke. */
[[nodiscard]] int gb_wasm_initial_output(struct gb_wasm_module *module, const uint8_t **output,
                                         uint32_t *output_length);
uint32_t gb_wasm_memory_pages(const struct gb_wasm_module *module);

#endif
