#include "runtime.h"
#include "artifact/artifact.h"
#include "calendar.h"
#include "policy.h"
#include "reactor/syscalls.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <wasm_export.h>

static thread_local unsigned char runtime_cookie;
static _Atomic(const void *) runtime_owner;
static size_t module_count;

typedef uint32_t gb_wasm_addr_t;

struct gb_wasm_module {
    wasm_module_t code;
    wasm_module_inst_t instance;
    wasm_exec_env_t execution;
    wasm_function_inst_t reserve, handle;
    struct gb_artifact_mapping artifact;
    uint8_t *source;
    size_t source_length;
    uint8_t *output;
    uint32_t output_length, output_capacity;
    struct gb_wasm_limits limits;
    struct gb_civil_client *calendar;
    int import_error;
    bool invoking;
};

static int runtime_owned(void)
{
    const void *owner = atomic_load_explicit(&runtime_owner, memory_order_acquire);
    if (!owner)
        return -EINVAL;
    return owner == &runtime_cookie ? 0 : -EXDEV;
}

static int failure(struct gb_wasm_error *error, enum gb_wasm_stage stage, int result,
                   const char *detail)
{
    *error = (struct gb_wasm_error){.stage = stage, .error = result};
    if (detail)
        (void)snprintf(error->detail, sizeof(error->detail), "%s", detail);
    return result;
}

static int32_t import_failure(wasm_module_inst_t instance, struct gb_wasm_module *module, int error,
                              const char *message)
{
    if (module)
        module->import_error = error;
    wasm_runtime_set_exception(instance, message);
    return (int32_t)error;
}

static int32_t emit(wasm_exec_env_t environment, gb_wasm_addr_t offset, uint32_t length)
{
    wasm_module_inst_t instance = wasm_runtime_get_module_inst(environment);
    struct gb_wasm_module *module = wasm_runtime_get_custom_data(instance);
    if (!module)
        return import_failure(instance, module, -EPROTO, "missing module context");
    uint32_t added, needed;
    if (ckd_add(&added, length, 4) || ckd_add(&needed, module->output_length, added) ||
        needed > module->limits.max_output_bytes)
        return import_failure(instance, module, -EMSGSIZE, "output quota exceeded");
    if (!wasm_runtime_validate_app_addr(instance, offset, length))
        return import_failure(instance, module, -EFAULT, "invalid emitted span");
    if (needed > module->output_capacity) {
        uint32_t capacity = module->output_capacity;
        if (!capacity)
            capacity = 256;
        while (capacity < needed) {
            if (capacity > module->limits.max_output_bytes / 2) {
                capacity = module->limits.max_output_bytes;
                break;
            }
            capacity *= 2;
        }
        if (capacity > module->limits.max_output_bytes)
            capacity = module->limits.max_output_bytes;
        void *output = realloc(module->output, capacity);
        if (!output)
            return import_failure(instance, module, -ENOMEM, "output allocation failed");
        module->output = output;
        module->output_capacity = capacity;
    }
    uint8_t *destination = module->output + module->output_length;
    for (unsigned i = 0; i < 4; ++i)
        destination[i] = (uint8_t)(length >> (8 * i));
    /* Guest addresses are resolved for this borrow, never retained across a
     * Wasm call or memory.grow. Instances do not share a heap. */
    if (length)
        memcpy(destination + 4, wasm_runtime_addr_app_to_native(instance, offset), length);
    module->output_length = needed;
    return 0;
}

static int32_t entropy(wasm_exec_env_t environment, gb_wasm_addr_t offset, uint32_t length)
{
    wasm_module_inst_t instance = wasm_runtime_get_module_inst(environment);
    struct gb_wasm_module *module = wasm_runtime_get_custom_data(instance);
    if (!module || !(module->limits.capabilities & GB_WASM_CAP_ENTROPY))
        return import_failure(instance, module, -EPERM, "entropy capability denied");
    if (!length)
        return 0;
    if (!wasm_runtime_validate_app_addr(instance, offset, length))
        return import_failure(instance, module, -EFAULT, "invalid entropy destination");
    uint8_t *p = wasm_runtime_addr_app_to_native(instance, offset);
    while (length) {
        ssize_t n = getrandom(p, length, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return n < 0 ? -errno : -EIO;
        p += (size_t)n;
        length -= (uint32_t)n;
    }
    return 0;
}
static uint64_t monotonic_ns(wasm_exec_env_t environment)
{
    wasm_module_inst_t instance = wasm_runtime_get_module_inst(environment);
    struct gb_wasm_module *module = wasm_runtime_get_custom_data(instance);
    if (!module || !(module->limits.capabilities & GB_WASM_CAP_MONOTONIC)) {
        (void)import_failure(instance, module, -EPERM, "monotonic clock capability denied");
        return 0;
    }
    uint64_t now;
    int result = gb_sys_monotonic(&now);
    if (result < 0) {
        (void)import_failure(instance, module, result, "monotonic clock unavailable");
        return 0;
    }
    return now;
}

static int64_t calendar(wasm_exec_env_t environment, gb_wasm_addr_t input_offset,
                        uint32_t input_length, gb_wasm_addr_t output_offset,
                        uint32_t output_capacity)
{
    wasm_module_inst_t instance = wasm_runtime_get_module_inst(environment);
    struct gb_wasm_module *module = wasm_runtime_get_custom_data(instance);
    if (!module || !(module->limits.capabilities & GB_WASM_CAP_CALENDAR) || !module->calendar)
        return import_failure(instance, module, -EPERM, "calendar capability denied");
    if (input_length > module->limits.max_input_bytes ||
        output_capacity > module->limits.max_output_bytes)
        return -EMSGSIZE;
    if (!wasm_runtime_validate_app_addr(instance, input_offset, input_length) ||
        !wasm_runtime_validate_app_addr(instance, output_offset, output_capacity))
        return import_failure(instance, module, -EFAULT, "invalid calendar exchange span");
    /* No shared memory, guest threads or backend-to-guest callbacks exist in
     * this profile. No guest pointer survives the synchronous call. Complete
     * input is consumed before publication, including overlapping buffers. */
    return gb_wasm_calendar_call(
        module->calendar,
        (struct gb_bytes){wasm_runtime_addr_app_to_native(instance, input_offset), input_length},
        wasm_runtime_addr_app_to_native(instance, output_offset), output_capacity);
}
static NativeSymbol imports[] = {{"emit", (void *)(uintptr_t)emit, "(ii)i", nullptr},
                                 {"entropy", (void *)(uintptr_t)entropy, "(ii)i", nullptr},
                                 {"monotonic_ns", (void *)(uintptr_t)monotonic_ns, "()I", nullptr},
                                 {"calendar", (void *)(uintptr_t)calendar, "(iiii)I", nullptr}};

int gb_wasm_start(void)
{
    const void *expected = nullptr;
    if (!atomic_compare_exchange_strong_explicit(&runtime_owner, &expected, &runtime_cookie,
                                                 memory_order_acq_rel, memory_order_acquire))
        return expected == &runtime_cookie ? -EALREADY : -EXDEV;
    if (!wasm_runtime_init()) {
        atomic_store_explicit(&runtime_owner, nullptr, memory_order_release);
        return -ENOMEM;
    }
    if (!wasm_runtime_register_natives("bar", imports, sizeof(imports) / sizeof(imports[0]))) {
        wasm_runtime_destroy();
        atomic_store_explicit(&runtime_owner, nullptr, memory_order_release);
        return -EIO;
    }
    return 0;
}

int gb_wasm_stop(void)
{
    int result = runtime_owned();
    if (result < 0)
        return result;
    if (module_count)
        return -EBUSY;
    wasm_runtime_destroy();
    atomic_store_explicit(&runtime_owner, nullptr, memory_order_release);
    return 0;
}

static wasm_function_inst_t lookup_export(struct gb_wasm_module *module, const char *name,
                                          const wasm_valkind_t *expected_params, unsigned arguments,
                                          wasm_valkind_t expected_result)
{
    wasm_function_inst_t function = wasm_runtime_lookup_function(module->instance, name);
    if (!function || wasm_func_get_param_count(function, module->instance) != arguments ||
        wasm_func_get_result_count(function, module->instance) != 1 || arguments > 2)
        return nullptr;
    wasm_valkind_t types[2], result;
    if (arguments)
        wasm_func_get_param_types(function, module->instance, types);
    wasm_func_get_result_types(function, module->instance, &result);
    if (result != expected_result)
        return nullptr;
    for (unsigned i = 0; i < arguments; ++i)
        if (types[i] != expected_params[i])
            return nullptr;
    return function;
}

static void release_module(struct gb_wasm_module *module)
{
    if (module->instance)
        wasm_runtime_deinstantiate(module->instance);
    if (module->code)
        wasm_runtime_unload(module->code);
    gb_artifact_unmap(&module->artifact);
    if (module->source)
        free_sized(module->source, module->source_length);
    if (module->output)
        free_sized(module->output, module->output_capacity);
    gb_wasm_calendar_destroy(&module->calendar);
    free_sized(module, sizeof(*module));
}

static int load_image(struct gb_wasm_module **out, const void *image, size_t length,
                      const struct gb_wasm_requirements *prepared,
                      struct gb_artifact_mapping *adopted, const struct gb_wasm_limits *limits,
                      struct gb_wasm_error *error)
{
    int result = runtime_owned();
    if (!out || !limits || !error || !image)
        return -EINVAL;
    *out = nullptr;
    if (result < 0)
        return failure(error, GB_WASM_RUNTIME, result, "runtime owner mismatch");
    static const uint8_t magic[] = {0, 'a', 's', 'm', 1, 0, 0, 0};
    if (length < sizeof(magic) || length > UINT32_MAX ||
        (!prepared && memcmp(image, magic, sizeof(magic))))
        return failure(error, GB_WASM_LOAD, -ENOEXEC, "expected WebAssembly source binary");
    if (!limits->stack_bytes || !limits->max_memory_pages ||
        limits->max_memory_pages > GB_WASM_MAX_PAGES || !limits->max_input_bytes ||
        limits->max_output_bytes < 4 || (limits->capabilities & ~GB_WASM_CAP_ALL))
        return failure(error, GB_WASM_LOAD, -EINVAL, "invalid module limits or capabilities");
    struct gb_wasm_requirements requirements;
    if (prepared)
        requirements = *prepared;
    else
        result = gb_wasm_memory_requirements(image, length, &requirements);
    if (!result)
        result = gb_wasm_check_limits(&requirements, limits);
    if (result < 0)
        return failure(error, GB_WASM_LOAD, result,
                       "memory declaration violates worker profile or quota");
    struct gb_wasm_module *module = calloc(1, sizeof(*module));
    if (!module)
        return failure(error, GB_WASM_LOAD, -ENOMEM, "module allocation failed");
    module->limits = *limits;
    bool use_adopted = adopted != nullptr && ((uintptr_t)image & 7u) == 0;
    uint8_t *load_buf = nullptr;
    if (use_adopted) {
        load_buf = (uint8_t *)(uintptr_t)image;
    } else {
        module->source_length = length;
        module->source = malloc(length);
        if (!module->source) {
            release_module(module);
            return failure(error, GB_WASM_LOAD, -ENOMEM, "source allocation failed");
        }
        memcpy(module->source, image, length);
        load_buf = module->source;
    }
    char message[256] = {};
    module->code = wasm_runtime_load(load_buf, (uint32_t)length, message, sizeof(message));
    if (!module->code) {
        result = failure(error, GB_WASM_LOAD, -ENOEXEC, message);
        goto fail;
    }
    if (!prepared)
        result = gb_wasm_import_requirements(module->code, &requirements);
    if (!result)
        result = gb_wasm_check_limits(&requirements, limits);
    if (result < 0) {
        result = failure(error, GB_WASM_LOAD, result, "undeclared or mistyped native import");
        goto fail;
    }
    if (limits->capabilities & GB_WASM_CAP_CALENDAR) {
        result = gb_wasm_calendar_create(&module->calendar, limits, error);
        if (result)
            goto fail;
    }
    struct InstantiationArgs2 *arguments;
    if (!wasm_runtime_instantiation_args_create(&arguments)) {
        result =
            failure(error, GB_WASM_INSTANTIATE, -ENOMEM, "instance argument allocation failed");
        goto fail;
    }
    wasm_runtime_instantiation_args_set_default_stack_size(arguments, limits->stack_bytes);
    uint32_t memory_pages = limits->max_memory_pages < requirements.maximum_pages
                                ? limits->max_memory_pages
                                : requirements.maximum_pages;
    wasm_runtime_instantiation_args_set_max_memory_pages(arguments, memory_pages);
    wasm_runtime_instantiation_args_set_host_managed_heap_size(arguments, 0);
    /* Start functions execute during instantiation and may invoke imports. */
    wasm_runtime_instantiation_args_set_custom_data(arguments, module);
    module->instance =
        wasm_runtime_instantiate_ex2(module->code, arguments, message, sizeof(message));
    wasm_runtime_instantiation_args_destroy(arguments);
    if (!module->instance || module->import_error) {
        result = failure(error, GB_WASM_INSTANTIATE,
                         module->import_error ? module->import_error : -ENOEXEC, message);
        goto fail;
    }
    module->execution = wasm_runtime_get_exec_env_singleton(module->instance);
    if (!module->execution) {
        result =
            failure(error, GB_WASM_INSTANTIATE, -ENOMEM, "execution environment allocation failed");
        goto fail;
    }
    static constexpr wasm_valkind_t reserve_params[] = {WASM_I32};
    static constexpr wasm_valkind_t handle_params[] = {WASM_I32, WASM_I32};
    static constexpr wasm_valkind_t reserve_result = WASM_I32;
    wasm_function_inst_t version = lookup_export(module, "bar_abi_version", nullptr, 0, WASM_I32);
    module->reserve = lookup_export(module, "bar_reserve", reserve_params, 1, reserve_result);
    module->handle = lookup_export(module, "bar_handle", handle_params, 2, WASM_I32);
    if (!version || !module->reserve || !module->handle) {
        result = failure(error, GB_WASM_EXPORTS, -EPROTO, "missing or mistyped ABI exports");
        goto fail;
    }
    uint32_t value[1] = {};
    if (!wasm_runtime_call_wasm(module->execution, version, 0, value) || module->import_error) {
        result =
            failure(error, GB_WASM_VERSION, module->import_error ? module->import_error : -EFAULT,
                    wasm_runtime_get_exception(module->instance));
        goto fail;
    }
    if (value[0] != GB_WASM_ABI) {
        result = failure(error, GB_WASM_VERSION, -EPROTO, "unsupported module ABI");
        goto fail;
    }
    if (use_adopted) {
        module->artifact = *adopted;
        *adopted = (struct gb_artifact_mapping){};
        if (module->artifact.address && module->artifact.length)
            (void)madvise(module->artifact.address, module->artifact.length, MADV_DONTNEED);
    }
    ++module_count;
    *out = module;
    *error = (struct gb_wasm_error){};
    return 0;
fail:
    release_module(module);
    return result;
}

int gb_wasm_load(struct gb_wasm_module **out, const void *wasm, size_t length,
                 const struct gb_wasm_limits *limits, struct gb_wasm_error *error)
{
    return load_image(out, wasm, length, nullptr, nullptr, limits, error);
}

int gb_wasm_load_prepared(struct gb_wasm_module **out, const struct gb_artifact_view *prepared,
                          const struct gb_wasm_limits *limits, struct gb_wasm_error *error)
{
    if (!prepared)
        return -EINVAL;
    return load_image(out, prepared->code, prepared->code_length, &prepared->requirements, nullptr,
                      limits, error);
}

int gb_wasm_adopt_prepared(struct gb_wasm_module **out, struct gb_artifact_mapping *artifact,
                           const struct gb_wasm_limits *limits, struct gb_wasm_error *error)
{
    if (!artifact || !artifact->address || !artifact->length)
        return -EINVAL;
    return load_image(out, artifact->view.code, artifact->view.code_length,
                      &artifact->view.requirements, artifact, limits, error);
}

int gb_wasm_unload(struct gb_wasm_module **handle)
{
    int result = runtime_owned();
    if (result < 0 || !handle)
        return result < 0 ? result : -EINVAL;
    struct gb_wasm_module *module = *handle;
    if (!module)
        return 0;
    if (module->invoking)
        return -EBUSY;
    release_module(module);
    --module_count;
    *handle = nullptr;
    return 0;
}

int gb_wasm_initial_output(struct gb_wasm_module *module, const uint8_t **output, uint32_t *length)
{
    int result = runtime_owned();
    if (result < 0 || !module || !output || !length)
        return result < 0 ? result : -EINVAL;
    *output = module->output;
    *length = module->output_length;
    return 0;
}

uint32_t gb_wasm_memory_pages(const struct gb_wasm_module *module)
{
    if (!module || !module->instance)
        return 0;
    wasm_memory_inst_t mem = wasm_runtime_get_default_memory(module->instance);
    return mem ? (uint32_t)wasm_memory_get_cur_page_count(mem) : 0;
}

int gb_wasm_invoke(struct gb_wasm_module *module, const void *input, uint32_t length,
                   const uint8_t **output, uint32_t *output_length, struct gb_wasm_error *error)
{
    int result = runtime_owned();
    if (!module || !output || !output_length || !error || (length && !input))
        return -EINVAL;
    *output = nullptr;
    *output_length = 0;
    if (result < 0)
        return failure(error, GB_WASM_RUNTIME, result, "runtime owner mismatch");
    if (module->invoking)
        return failure(error, GB_WASM_INVOKE, -EBUSY, "reentrant invocation");
    module->output_length = 0;
    module->import_error = 0;
    if (length > module->limits.max_input_bytes)
        return failure(error, GB_WASM_RESERVE, -EMSGSIZE, "input quota exceeded");
    module->invoking = true;
    wasm_runtime_clear_exception(module->instance);
    uint32_t arguments[3] = {length, 0, 0};
    enum gb_wasm_stage stage = GB_WASM_RESERVE;
    if (!wasm_runtime_call_wasm(module->execution, module->reserve, 1, arguments) ||
        module->import_error)
        goto trap;
    gb_wasm_addr_t address = arguments[0];
    if (!address || !wasm_runtime_validate_app_addr(module->instance, address, length)) {
        result =
            failure(error, stage, address ? -EFAULT : -ENOMEM, "invalid module input reservation");
        goto failed;
    }
    if (length)
        memcpy(wasm_runtime_addr_app_to_native(module->instance, address), input, length);
    arguments[0] = address;
    arguments[1] = length;
    constexpr uint32_t handle_cells = 2;
    stage = GB_WASM_INVOKE;
    if (!wasm_runtime_call_wasm(module->execution, module->handle, handle_cells, arguments) ||
        module->import_error)
        goto trap;
    if (arguments[0]) {
        result = failure(error, stage, -ECANCELED, "module rejected invocation");
        error->guest_status = (int32_t)arguments[0];
        goto failed;
    }
    module->invoking = false;
    *output = module->output;
    *output_length = module->output_length;
    *error = (struct gb_wasm_error){};
    return 0;
trap:
    result = failure(error, stage, module->import_error ? module->import_error : -EFAULT,
                     wasm_runtime_get_exception(module->instance));
failed:
    module->output_length = 0;
    module->invoking = false;
    return result;
}
