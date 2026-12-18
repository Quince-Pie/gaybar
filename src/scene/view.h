#ifndef GAYBAR_SCENE_VIEW_H
#define GAYBAR_SCENE_VIEW_H
#include "config/schema.h"
#include "model/binding.h"
#include "system/epoch.h"

struct gb_view_program;
struct gb_view_state;
struct gb_view_snapshot;
struct gb_view_topology;
struct gb_view_error {
    int error;
    uint32_t definition, source;
};
struct gb_view_input {
    struct gb_model *model;
    uint64_t owner; /* Trusted native provider-instance epoch, never a module-supplied number. */
    bool stale;
};
/* Source slot is local to the retained configuration program. A zero owner
 * selects an independent root; every 64-bit model row ID remains available. */
struct gb_view_row {
    uint64_t owner, id;
    uint32_t source;
};
int gb_view_snapshot_popup_node(const struct gb_view_snapshot *snapshot, uint64_t identity,
                                uint64_t *ordinal);
int gb_view_snapshot_popup_row(const struct gb_view_snapshot *snapshot, uint64_t node,
                               uint32_t action, struct gb_view_row *out);
int gb_view_state_create_popup(struct gb_view_state **out, struct gb_view_program *program,
                               uint32_t view, struct gb_epoch_allocator *epochs, size_t budget,
                               struct gb_view_row row);
/* Configuration-wide source interning and binding-source relocation. Retains
 * declarations. Unmapped declarations still borrow their original GBC input;
 * mapped declarations own their complete backing artifact. All reference
 * ownership in this API belongs to one native owner thread. */
[[nodiscard]] int gb_view_program_create(struct gb_view_program **out,
                                         struct gb_declarations *declarations, size_t budget,
                                         struct gb_view_error *error);
void gb_view_program_acquire(struct gb_view_program *program);
void gb_view_program_release(struct gb_view_program *program);
size_t gb_view_program_allocation(const struct gb_view_program *program);
const struct gb_declarations *gb_view_program_declarations(const struct gb_view_program *program);
uint32_t gb_view_program_sources(const struct gb_view_program *program);
struct gb_view_source_info {
    struct gb_bytes name;
    uint32_t provider;
    bool model, repeated; /* model=false is an explicit provider-identity dependency. */
};
[[nodiscard]] int gb_view_program_source(const struct gb_view_program *program, uint32_t slot,
                                         struct gb_view_source_info *info);
/* Returns UINT32_MAX when the program has no such model dependency. */
uint32_t gb_view_program_model_slot(const struct gb_view_program *program, uint32_t provider,
                                    struct gb_bytes name);
int gb_view_program_action_sources(const struct gb_view_program *program, uint32_t action,
                                   uint32_t *target, const uint32_t **sources);

/* Native prepared record, not a wire format. Preorder position is the index.
 * Extent is subtree size for containers/references/repeats, and a prepared
 * source/row-ordinal pair (or no-context sentinel) for leaves. Leaves implicitly
 * have size one. Parent is an index distance;
 * zero identifies the sole root. The tag packs proven-bounded declaration ID,
 * kind and repeat-child-root presence. Consumers use the accessors below. */
struct gb_view_node {
    uint64_t identity, extent, parent_distance;
    uint32_t tag, ordinal;
};
static_assert(sizeof(struct gb_view_node) == 32);
uint32_t gb_view_node_definition(const struct gb_view_node *node);
enum gb_view_kind gb_view_node_kind(const struct gb_view_node *node);
uint64_t gb_view_node_size(const struct gb_view_node *node);

/* A state instantiates one named view in one output/seat context. Epochs must
 * outlive the state and never be reset while any identity can remain visible.
 * budget counts state/candidate/retained snapshot/topology capacities sharing
 * this state, including externally held snapshots. It excludes shared program,
 * declaration/model storage and allocator bookkeeping. No source I/O occurs. */
[[nodiscard]] int gb_view_state_create(struct gb_view_state **out, struct gb_view_program *program,
                                       uint32_t view, struct gb_epoch_allocator *epochs,
                                       size_t budget);
/* Captures model refs and health in one synchronous owner-thread call. The
 * caller supplies one coherent directory in program source order. 1 means the
 * exact same input pointers/owners/health are already current, 0 starts a candidate.
 * A busy state returns -EBUSY; no caller buffer is borrowed after return. */
/* A present model requires a nonzero owner. Nonzero owners for source slots
 * belonging to the same provider must agree. Zero can describe an unavailable
 * slot. Instance replacement resets repeated identities even if model pointer,
 * module-supplied source number and row IDs are all unchanged. */
[[nodiscard]] int gb_view_state_begin(struct gb_view_state *state,
                                      const struct gb_view_input *sources, uint32_t count);
/* Bounded structural/source-edge steps: 0 suspended, 1 published, negative
 * candidate failure. Allocation, input capture and final reclamation are not
 * hard-real-time operations. Failure/cancel preserves the previous snapshot. */
[[nodiscard]] int gb_view_state_progress(struct gb_view_state *state, uint32_t steps);
bool gb_view_state_busy(const struct gb_view_state *state);
void gb_view_state_cancel(struct gb_view_state *state);
void gb_view_state_destroy(struct gb_view_state **state);
size_t gb_view_state_allocation(const struct gb_view_state *state);
size_t gb_view_state_peak_allocation(const struct gb_view_state *state);
struct gb_view_error gb_view_state_error(const struct gb_view_state *state);
struct gb_view_snapshot *gb_view_state_snapshot(struct gb_view_state *state);
void gb_view_snapshot_acquire(struct gb_view_snapshot *snapshot);
void gb_view_snapshot_release(struct gb_view_snapshot *snapshot);
uint64_t gb_view_snapshot_revision(const struct gb_view_snapshot *snapshot);
const struct gb_view_program *gb_view_snapshot_program(const struct gb_view_snapshot *snapshot);
const struct gb_binding_source *gb_view_snapshot_sources(const struct gb_view_snapshot *snapshot);
uint64_t gb_view_snapshot_source_owner(const struct gb_view_snapshot *snapshot, uint32_t source);
/* Changed source slots relative to the state publication this replaced. A new
 * topology independently invalidates structure. This is not a renderer-ready
 * frame: styles, images, widget content and geometry still need preflight. */
const uint32_t *gb_view_snapshot_changes(const struct gb_view_snapshot *snapshot, uint32_t *count);
const struct gb_view_topology *gb_view_snapshot_topology(const struct gb_view_snapshot *snapshot);
/* Metadata-only leases for static preparation. Model/row-ID access still uses
 * a snapshot; retain its program separately when interpreting definitions. */
void gb_view_topology_acquire(const struct gb_view_topology *topology);
void gb_view_topology_release(const struct gb_view_topology *topology);
uint64_t gb_view_topology_count(const struct gb_view_topology *topology);
const struct gb_view_node *gb_view_topology_nodes(const struct gb_view_topology *topology);
const uint64_t *gb_view_topology_reduction(const struct gb_view_topology *topology);
const uint64_t *gb_view_topology_contents(const struct gb_view_topology *topology, uint64_t *count);
/* Prepared CSR fanout. Entries are ordinals into topology_contents(), not view-node
 * indexes. Each text/image leaf appears once per unique source. Consumers index
 * content state directly; original node identities remain one contents()[ordinal] access
 * away. No inverse search, name resolution or tree reconstruction. */
[[nodiscard]] int gb_view_topology_consumers(const struct gb_view_topology *topology,
                                             uint32_t source, const uint64_t **nodes,
                                             uint64_t *count);
/* Actual membership dependencies of this instance, not the program's catalog
 * of possible sources. Together with consumers(), this supports demand-driven
 * provider acquisition even when a repeat currently has no rows. */
bool gb_view_topology_repeats_source(const struct gb_view_topology *topology, uint32_t source);
bool gb_view_topology_action_source(const struct gb_view_topology *topology, uint32_t source);
bool gb_view_topology_has_actions(const struct gb_view_topology *topology);
/* Prepared inherited routing: nearest matching exact/any-code binding wins;
 * an exact binding wins a tie at the same node. Returns 1/0/error. */
int gb_view_snapshot_match_action(const struct gb_view_snapshot *snapshot, uint64_t node,
                                  enum gb_action_trigger trigger, uint32_t code, uint64_t *owner,
                                  uint32_t *action);
/* Only an action belonging to this exact view node is accepted. Row context
 * is prepared during expansion, including actionable containers/references. */
int gb_view_snapshot_action(const struct gb_view_snapshot *snapshot, uint64_t node, uint32_t action,
                            struct gb_decl_action_program *program, uint32_t *target,
                            const uint32_t **sources, uint64_t *row);
int gb_view_snapshot_action_sources(const struct gb_view_snapshot *snapshot, uint64_t node,
                                    uint32_t action, struct gb_binding_source *sources,
                                    uint32_t count);
/* Literal text and non-model image kinds return ENODATA here. Dynamic content
 * exposes its original prepared program, relocated source slots
 * and exact current row, without walking ancestors to recover binding context. */
[[nodiscard]] int gb_view_snapshot_binding(const struct gb_view_snapshot *snapshot, uint64_t node,
                                           struct gb_decl_content_program *program,
                                           const uint32_t **sources, uint64_t *row);
/* Fills separate caller-owned storage with borrowed local model sources for immediate
 * gb_binding_begin(), adding an ordinal hint only where the binding consumes this exact repeat
 * source. */
[[nodiscard]] int gb_view_snapshot_binding_sources(const struct gb_view_snapshot *snapshot,
                                                   uint64_t node, struct gb_binding_source *sources,
                                                   uint32_t count);
/* Resolve one prepared image cell using this capture's exact row context.
 * Missing model/row/column or a null cell yields a null asset; a present column
 * of the wrong kind is EPROTOTYPE. Stale models retain their last data. The
 * result is borrowed through the snapshot; errors preserve *asset. */
int gb_view_snapshot_image(const struct gb_view_snapshot *snapshot, uint64_t node,
                           struct gb_pixel_asset **asset);
[[nodiscard]] int gb_view_snapshot_row_position(const struct gb_view_snapshot *snapshot,
                                                uint64_t node, uint32_t *source, uint32_t *ordinal);
/* Cold diagnostic context: walks only parent links to the nearest repeat row
 * boundary. ENODATA means no row context. Source slot and ordinal are already
 * prepared; no child search or row-ID lookup is performed. */
[[nodiscard]] int gb_view_snapshot_row(const struct gb_view_snapshot *snapshot, uint64_t node,
                                       uint32_t *source, uint64_t *row);
#endif
