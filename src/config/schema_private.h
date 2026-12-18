#ifndef GAYBAR_CONFIG_SCHEMA_PRIVATE_H
#define GAYBAR_CONFIG_SCHEMA_PRIVATE_H
#include "schema.h"
struct gb_decl_plan {
    uint32_t first_source, source_count, first_cell, cell_count;
    union {
        struct {
            uint32_t first_part, part_count;
        };
        uint32_t activation_wait[2]; /* Action plans have no text-format parts. */
    };
    uint32_t flags;
};
struct gb_decl_bindings {
    struct gb_decl_plan *plans;
    struct gb_decl_model_source *sources;
    struct gb_binding_code_cell *cells;
    struct gb_binding_code_part *parts;
    struct gb_decl_origin *origins;
    uint8_t *strings;
    uint32_t plan_count, plan_capacity, source_count, source_capacity, cell_count, cell_capacity;
    uint32_t part_count, part_capacity, origin_capacity, string_count, string_capacity, fallback;
};
struct gb_decl_actions {
    struct gb_decl_action_group *groups;
    struct gb_decl_action *items;
    struct gb_argument_node *nodes;
    uint32_t group_count, group_capacity, count, capacity, node_count, node_capacity;
};
struct gb_declarations {
    size_t references;
    struct gb_config input;
    struct gb_decl_runtime runtime;
    struct gb_decl_provider *providers;
    struct gb_decl_view *views;
    struct gb_decl_node *nodes;
    struct gb_decl_output *outputs;
    struct gb_decl_alias *aliases;
    uint32_t *children, *reduction, *dependencies;
    uint32_t provider_count, view_count, node_count, node_capacity, output_count, alias_count;
    uint32_t child_count, child_capacity, reduction_count, reduction_capacity;
    struct gb_globs *globs;
    size_t allocation, budget;
    struct gb_schema_error *error;
    void *mapping;
    size_t mapping_bytes;
    struct gb_bytes source;
    struct gb_decl_bindings bindings;
    struct gb_decl_actions actions;
    struct gb_decl_provider_plan *provider_plans;
    struct gb_decl_grant *grants;
    struct gb_decl_stream *streams;
    uint32_t stream_count, stream_capacity;
    struct gb_decl_image *images;
    uint32_t image_count, image_capacity;
    char *paths;
    uint32_t grant_count, grant_capacity, path_length, path_capacity;
    uint8_t *configurations;
    uint32_t configuration_length, configuration_capacity;
    uint32_t *provider_order;
    uint32_t provider_buckets[6];
};
#endif
