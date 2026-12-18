#ifndef GAYBAR_SCENE_VIEW_PRIVATE_H
#define GAYBAR_SCENE_VIEW_PRIVATE_H
#include "view.h"

enum : uint32_t {
    GB_VIEW_DEFINITION_BITS = 27,
    GB_VIEW_DEFINITION_MASK = (1u << GB_VIEW_DEFINITION_BITS) - 1,
    GB_VIEW_ROW_ROOT = 1u << 31,
    GB_VIEW_SOURCE_REPEAT = 1u << 31,
    GB_VIEW_SOURCE_IDENTITY = 1u << 30
};
/* Every declaration consumes its own GBC table and an unshared discriminator
 * child (type/layout/use). References are not expanded by that compiler. Thus
 * all valid GBC1 inputs fit 27 definition bits, with no imposed node limit. */
static_assert((UINT32_MAX - GB_CONFIG_HEADER) / GB_CONFIG_NODE / 2 <= GB_VIEW_DEFINITION_MASK);
static_assert((UINT32_MAX - GB_CONFIG_HEADER) / GB_CONFIG_NODE < GB_VIEW_SOURCE_REPEAT);
static_assert(GB_VIEW_REPEAT < 16);
struct view_source {
    uint32_t provider, table_flags;
};
struct gb_view_program {
    size_t references, allocation;
    struct gb_declarations *declarations;
    uint32_t *offsets, *relocation;
    struct view_source *sources;
    uint32_t nodes, edges, source_count, action_count;
};
static inline bool view_container(enum gb_view_kind kind)
{
    return kind <= GB_VIEW_POPUP || kind == GB_VIEW_REFERENCE || kind == GB_VIEW_REPEAT;
}
#endif
