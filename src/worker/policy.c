#include "policy.h"

#include <errno.h>
#include <string.h>
#include <wasm_export.h>

static bool u32_leb(const uint8_t **position, const uint8_t *end, uint32_t *value)
{
    uint32_t result = 0;
    for (unsigned shift = 0; shift < 35; shift += 7) {
        if (*position == end)
            return false;
        uint8_t byte = *(*position)++;
        if (shift == 28 && (byte & 0xf0))
            return false;
        result |= (uint32_t)(byte & 0x7f) << shift;
        if (!(byte & 0x80)) {
            *value = result;
            return true;
        }
    }
    return false;
}

int gb_wasm_memory_requirements(const void *source, size_t length,
                                struct gb_wasm_requirements *requirements)
{
    static const uint8_t magic[] = {0, 'a', 's', 'm', 1, 0, 0, 0};
    if (!source || !requirements || length < sizeof(magic) || length > UINT32_MAX ||
        memcmp(source, magic, sizeof(magic)))
        return -ENOEXEC;
    *requirements = (struct gb_wasm_requirements){};
    const uint8_t *position = (const uint8_t *)source + sizeof(magic);
    const uint8_t *end = (const uint8_t *)source + length;
    bool found = false;
    while (position < end) {
        uint8_t section = *position++;
        uint32_t size;
        if (!u32_leb(&position, end, &size) || (size_t)(end - position) < size)
            return -ENOEXEC;
        const uint8_t *section_end = position + size;
        if (section == 5) {
            if (found)
                return -ENOEXEC;
            found = true;
            uint32_t count;
            if (!u32_leb(&position, section_end, &count))
                return -ENOEXEC;
            if (count > 1)
                return -ENOTSUP;
            if (count) {
                uint32_t flags;
                if (!u32_leb(&position, section_end, &flags))
                    return -ENOEXEC;
                uint32_t initial, maximum = GB_WASM_MAX_PAGES;
                if (flags > 1)
                    return -ENOTSUP; /* Wasm32, unshared. */
                if (!u32_leb(&position, section_end, &initial) ||
                    (flags && !u32_leb(&position, section_end, &maximum)))
                    return -ENOEXEC;
                if (initial > maximum || maximum > GB_WASM_MAX_PAGES)
                    return -ENOEXEC;
                requirements->initial_pages = initial;
                requirements->maximum_pages = maximum;
            }
            if (position != section_end)
                return -ENOEXEC;
        }
        position = section_end;
    }
    return 0;
}

static bool function_signature(wasm_func_type_t type, const wasm_valkind_t *params,
                               unsigned parameters, wasm_valkind_t result)
{
    if (wasm_func_type_get_param_count(type) != parameters ||
        wasm_func_type_get_result_count(type) != 1 ||
        wasm_func_type_get_result_valkind(type, 0) != result)
        return false;
    for (unsigned i = 0; i < parameters; ++i)
        if (wasm_func_type_get_param_valkind(type, i) != params[i])
            return false;
    return true;
}

int gb_wasm_import_requirements(void *code, struct gb_wasm_requirements *requirements)
{
    if (!code || !requirements)
        return -EINVAL;
    int32_t count = wasm_runtime_get_import_count(code);
    if (count < 0)
        return -ENOEXEC;
    static constexpr wasm_valkind_t ptr_len[] = {WASM_I32, WASM_I32};
    static constexpr wasm_valkind_t cal_args[] = {WASM_I32, WASM_I32, WASM_I32, WASM_I32};
    uint32_t capabilities = 0;
    for (int32_t i = 0; i < count; ++i) {
        wasm_import_t import;
        wasm_runtime_get_import_type(code, i, &import);
        if (import.kind != WASM_IMPORT_EXPORT_KIND_FUNC || strcmp(import.module_name, "bar"))
            return -EPERM;
        if (!strcmp(import.name, "emit")) {
            if (!function_signature(import.u.func_type, ptr_len, 2, WASM_I32))
                return -EPROTO;
        } else if (!strcmp(import.name, "monotonic_ns")) {
            if (!function_signature(import.u.func_type, nullptr, 0, WASM_I64))
                return -EPROTO;
            capabilities |= GB_WASM_CAP_MONOTONIC;
        } else if (!strcmp(import.name, "entropy")) {
            if (!function_signature(import.u.func_type, ptr_len, 2, WASM_I32))
                return -EPROTO;
            capabilities |= GB_WASM_CAP_ENTROPY;
        } else if (!strcmp(import.name, "calendar")) {
            if (!function_signature(import.u.func_type, cal_args, 4, WASM_I64))
                return -EPROTO;
            capabilities |= GB_WASM_CAP_CALENDAR;
        } else
            return -EPERM;
    }
    requirements->capabilities = capabilities;
    return 0;
}
