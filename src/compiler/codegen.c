#include "codegen.h"
#include "options.h"

#include <aot_export.h>
#include <errno.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wasm_export.h>

#if defined(__x86_64__)
static char target_arch[] = "x86_64";
#elif defined(__aarch64__)
static char target_arch[] = "aarch64";
#else
#error "Unqualified native code generation target"
#endif

static int failure(struct gb_wasm_error *error, enum gb_wasm_stage stage, int result,
                   const char *detail)
{
    *error = (struct gb_wasm_error){.stage = stage, .error = result};
    (void)snprintf(error->detail, sizeof(error->detail), "%s",
                   detail ? detail : "code generation failed");
    return result;
}

static int compile_module(uint8_t *source, uint32_t length, const struct gb_wasm_limits *limits,
                          char *cpu, char *features, gb_codegen_sink emit, void *emit_context,
                          uint32_t *code_length, struct gb_wasm_error *error)
{
    struct gb_wasm_requirements requirements;
    int result = gb_wasm_memory_requirements(source, length, &requirements);
    if (!result)
        result = gb_wasm_check_limits(&requirements, limits);
    if (result < 0)
        return failure(error, GB_WASM_LOAD, result, "module memory exceeds its profile or grant");
    if (!wasm_runtime_init())
        return failure(error, GB_WASM_RUNTIME, -ENOMEM, "compiler runtime initialization failed");
    wasm_module_t module = nullptr;
    aot_comp_data_t data = nullptr;
    aot_comp_context_t context = nullptr;
    uint8_t *code = nullptr;
    int stack_usage = -1;
    char message[256] = {};
    module = wasm_runtime_load(source, length, message, sizeof(message));
    if (!module) {
        result = failure(error, GB_WASM_LOAD, -ENOEXEC, message);
        goto done;
    }
    result = gb_wasm_import_requirements(module, &requirements);
    if (!result)
        result = gb_wasm_check_limits(&requirements, limits);
    if (result < 0) {
        result = failure(error, GB_WASM_LOAD, result, "module imports exceed their ABI or grant");
        goto done;
    }
    data = aot_create_comp_data(module, target_arch, false);
    if (!data) {
        result = failure(error, GB_WASM_COMPILE, -ENOEXEC, aot_get_last_error());
        goto done;
    }
    stack_usage =
        memfd_create("gaybar-stack-usage", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    if (stack_usage < 0) {
        result = failure(error, GB_WASM_COMPILE, -errno, "cannot allocate stack-usage storage");
        goto done;
    }
    char stack_usage_path[64];
    (void)snprintf(stack_usage_path, sizeof(stack_usage_path), "/proc/self/fd/%d", stack_usage);
    AOTCompOption options = {.target_arch = target_arch,
                             .target_cpu = cpu,
                             .cpu_features = features,
                             .opt_level = optimization_level,
                             .size_level = code_model,
                             .output_format = AOT_FORMAT_FILE,
                             .bounds_checks = !!(compile_flags & SW_BOUNDS),
                             .stack_bounds_checks = !!(compile_flags & STACK_BOUNDS),
                             .enable_aux_stack_check = !!(compile_flags & AUX_BOUNDS),
                             .enable_bulk_memory = !!(compile_flags & BULK),
                             .enable_bulk_memory_opt = !!(compile_flags & BULK_OPT),
                             .enable_ref_types = !!(compile_flags & REFERENCES),
                             .enable_call_indirect_overlong = !!(compile_flags & LONG_INDIRECT)};
    options.stack_usage_file = stack_usage_path;
    aot_call_stack_features_init_default(&options.call_stack_features);
    context = aot_create_comp_context(data, &options);
    if (!context || !aot_compile_wasm(context)) {
        result = failure(error, GB_WASM_COMPILE, -ENOEXEC, aot_get_last_error());
        goto done;
    }
    code = aot_emit_aot_file_buf(context, data, code_length);
    if (!code) {
        result = failure(error, GB_WASM_COMPILE, -ENOMEM, aot_get_last_error());
        goto done;
    }
    result = emit(emit_context, &requirements, code, *code_length);
    if (result < 0)
        result = failure(error, GB_WASM_ARTIFACT, result, "cannot publish sealed compiler output");
done:
    /* The pinned emitter allocates with wasm_runtime_malloc; its public
     * aot_destroy_aot_file declaration has no definition in this revision. */
    if (code)
        wasm_runtime_free(code);
    if (context)
        aot_destroy_comp_context(context);
    if (stack_usage >= 0)
        (void)close(stack_usage);
    if (data)
        aot_destroy_comp_data(data);
    if (module)
        wasm_runtime_unload(module);
    wasm_runtime_destroy();
    return result;
}

const struct gb_codegen_api gb_codegen_api_v1 = {.version = 1,
                                                 .size = sizeof(struct gb_codegen_api),
                                                 .identity = gb_compiler_adapter_id,
                                                 .compile = compile_module};
