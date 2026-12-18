#ifndef GAYBAR_SCENE_STYLES_H
#define GAYBAR_SCENE_STYLES_H
#include "box_style.h"
#include "typography.h"
#include "view.h"

struct gb_style_engine;
struct gb_style_sheet;
/* One owner-thread engine per output/base cascade. Base tables are weak to
 * strong and include the theme. Definitions belong to this exact declaration
 * owner. Engines cache distinct (parent context, local declaration sequence)
 * pairs across topology changes. Destroy/recreate on configuration generation
 * change. budget covers engine, caches, scratch and all retained sheets; shared
 * declarations/topologies and allocator bookkeeping are excluded. */
[[nodiscard]] int gb_style_engine_create(struct gb_style_engine **out,
                                         struct gb_declarations *declarations, const uint32_t *base,
                                         uint32_t count, size_t budget);
void gb_style_engine_destroy(struct gb_style_engine **engine);
size_t gb_style_engine_allocation(const struct gb_style_engine *engine);
uint64_t gb_style_engine_contexts(const struct gb_style_engine *engine);
/* Synchronous cold preparation. Consecutive reference nodes override the
 * referenced concrete root from inner to outer. Inherited properties are
 * computed values; tokens are lexical. All local nested values, including
 * unclaimed properties, are resolved into an acyclic shared graph before
 * publication. Failed preparation preserves *sheet and rolls back new cache
 * storage. Successful replacement releases the previous sheet. Same engine
 * and topology is an allocation-free no-op. Sheets retain no model snapshot. */
[[nodiscard]] int gb_style_sheet_prepare(struct gb_style_engine *engine,
                                         const struct gb_view_snapshot *snapshot,
                                         struct gb_style_sheet **sheet,
                                         struct gb_style_error *error);
void gb_style_sheet_acquire(struct gb_style_sheet *sheet);
void gb_style_sheet_release(struct gb_style_sheet *sheet);
const struct gb_view_topology *gb_style_sheet_topology(const struct gb_style_sheet *sheet);
const struct gb_typography *gb_style_sheet_typography(const struct gb_style_sheet *sheet,
                                                      uint64_t node);
const struct gb_box_profile *gb_style_sheet_box(const struct gb_style_sheet *sheet, uint64_t node);
/* Stable indexes within this sheet's engine, never cross-engine capabilities.
 * Index zero is the default. Subsequent artifacts can consume established
 * sharing without re-interning profile contents. */
uint64_t gb_style_sheet_box_count(const struct gb_style_sheet *sheet);
/* Prepared context identities and parent relations. IDs are stable within this
 * engine; parents precede children. Read/capture on the native owner thread.
 * Consumers can compile another domain once per context without reconstructing
 * reference chains or inheritance from view traversal. */
uint64_t gb_style_sheet_context_count(const struct gb_style_sheet *sheet);
uint64_t gb_style_sheet_context(const struct gb_style_sheet *sheet, uint64_t node);
uint64_t gb_style_sheet_context_parent(const struct gb_style_sheet *sheet, uint64_t context);
const struct gb_typography *gb_style_sheet_context_typography(const struct gb_style_sheet *sheet,
                                                              uint64_t context);
int gb_style_sheet_context_reader(const struct gb_style_sheet *sheet, uint64_t context,
                                  struct gb_style_reader *reader);
uint64_t gb_style_sheet_box_index(const struct gb_style_sheet *sheet, uint64_t node);
const struct gb_box_profile *gb_style_sheet_box_at(const struct gb_style_sheet *sheet,
                                                   uint64_t index);
/* Borrowed immutable reader and typography last as long as the sheet. Generic
 * properties are local winning declarations, sorted by name; inheritance and
 * validity for each remaining domain belong to that domain's compiler. */
[[nodiscard]] int gb_style_sheet_reader(const struct gb_style_sheet *sheet, uint64_t node,
                                        struct gb_style_reader *reader);
#endif
