#ifndef GAYBAR_APP_CONFIGURATION_H
#define GAYBAR_APP_CONFIGURATION_H

#include "config/schema.h"

bool gb_bundle_immutable(const char *bundle);
struct gb_config_origin;
struct gb_configuration_options {
    const char *path, *display_path;
    uint64_t timeout_ns;
    size_t budget;
    uint32_t input_limit;
    bool resolve, gpu_buffers, present_test_frame, timeout_explicit;
    bool no_preflight, no_winners, winners, allow_missing_files, builtin_default;
    const char *render_node, *sample_node, *bar_filter;
    uint64_t gpu_bytes;
    struct gb_bytes bar;
    struct gb_output_identity output;
};
[[nodiscard]] int gb_check_configuration(const struct gb_configuration_options *options);
/* Foreground wrappers drive the same asynchronous admission used by a live
 * owner. The returned declarations own their source and prepared image. */
int gb_load_configuration_at(const struct gb_configuration_options *options,
                             const struct gb_config_origin *origin, struct gb_declarations **out);
int gb_load_configuration(const struct gb_configuration_options *options,
                          struct gb_declarations **declarations);
#endif
