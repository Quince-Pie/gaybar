#include "calendar.h"
#include "civil/backend.h"
#include "system/paths.h"
#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

static void *library;
static const struct gb_civil_backend_api *api;
static uint64_t heap_limit;

static int failure(struct gb_wasm_error *error, int code, const char *detail)
{
    if (error) {
        *error = (struct gb_wasm_error){.stage = GB_WASM_RUNTIME, .error = code};
        (void)snprintf(error->detail, sizeof(error->detail), "%s", detail);
    }
    return code;
}
int gb_wasm_calendar_create(struct gb_civil_client **out, const struct gb_wasm_limits *limits,
                            struct gb_wasm_error *error)
{
    if (!out || *out || !limits || !limits->calendar_epoch || !limits->address_bytes ||
        !limits->icu_bytes || limits->icu_bytes > SIZE_MAX || !limits->calendar_work)
        return failure(error, -EINVAL, "invalid native calendar limits");
    if (!library) {
        char *path = nullptr;
        int r = gb_bundle_path("libgaybar-civil.so", &path);
        if (r)
            return failure(error, r, "calendar backend path unavailable");
        void *loaded = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        free(path);
        if (!loaded)
            return failure(error, -ELIBACC, dlerror());
        const struct gb_civil_backend_api *candidate = dlsym(loaded, "gb_civil_backend_v1");
        if (!candidate || candidate->abi != GB_CIVIL_BACKEND_ABI ||
            candidate->bytes != sizeof(*candidate) || !candidate->start || !candidate->create ||
            !candidate->destroy || !candidate->call) {
            (void)dlclose(loaded);
            return failure(error, -ELIBBAD, "invalid native calendar backend");
        }
        /* ICU callbacks point into this DSO. It remains mapped for the process
         * lifetime, including after the last module is unloaded. */
        library = loaded;
        api = candidate;
    }
    if (!heap_limit) {
        int r = api->start((size_t)limits->icu_bytes);
        if (r)
            return failure(error, r, "calendar process domain admission failed");
        heap_limit = limits->icu_bytes;
    }
    if (heap_limit != limits->icu_bytes)
        return failure(error, -EINVAL, "calendar heap policy is process-wide and immutable");
    struct gb_civil_client_limits native = {limits->calendar_epoch,   limits->address_bytes,
                                            limits->icu_bytes,        limits->max_input_bytes,
                                            limits->max_output_bytes, limits->calendar_work};
    int r = api->create(out, &native);
    return r ? failure(error, r, "calendar client admission failed") : 0;
}
void gb_wasm_calendar_destroy(struct gb_civil_client **client)
{
    if (client && *client) {
        if (!api)
            abort();
        api->destroy(client);
    }
}
int64_t gb_wasm_calendar_call(struct gb_civil_client *client, struct gb_bytes input,
                              uint8_t *output, uint32_t capacity)
{
    return api && client ? api->call(client, input, output, capacity) : -EPERM;
}
