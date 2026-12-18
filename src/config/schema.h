#ifndef GAYBAR_CONFIG_SCHEMA_H
#define GAYBAR_CONFIG_SCHEMA_H
#include "actions.h"
#include "glob.h"
#include "image.h"
#include "keyboard/limits.h"
#include "model/binding_program.h"
#include "protocol/color.h"
#include "protocol/material.h"
#include "protocol/scale.h"
#include "scene/kind.h"

struct gb_declarations;
enum gb_provider_scope : uint8_t { GB_SCOPE_GLOBAL, GB_SCOPE_OUTPUT, GB_SCOPE_SEAT };
enum gb_provider_start : uint8_t { GB_START_EAGER, GB_START_DEMAND };
enum gb_path_location : uint8_t { GB_PATH_CONFIG, GB_PATH_ABSOLUTE, GB_PATH_BUNDLE };
enum gb_decl_grant_kind : uint8_t {
    GB_GRANT_SNAPSHOT = 1,
    GB_GRANT_TIMER,
    GB_GRANT_STREAM,
    GB_GRANT_CLOCK,
    GB_GRANT_BUS,
    GB_GRANT_BLOCK,
    GB_GRANT_IMAGE_DECODE,
    GB_GRANT_FRAME,
    GB_GRANT_ASSET
};
static inline bool gb_decl_file_grant(enum gb_decl_grant_kind kind)
{
    return kind == GB_GRANT_SNAPSHOT || kind == GB_GRANT_BLOCK || kind == GB_GRANT_ASSET;
}
#ifndef GB_COLOR_AUTO
#define GB_COLOR_AUTO ((enum gb_color_policy)3)
#endif
enum gb_edge : uint8_t { GB_EDGE_TOP, GB_EDGE_RIGHT, GB_EDGE_BOTTOM, GB_EDGE_LEFT };
enum gb_input_region_mode : uint8_t {
    GB_INPUT_REGION_AUTO,
    GB_INPUT_REGION_FULL,
    GB_INPUT_REGION_NONE,
    GB_INPUT_REGION_INTERACTIVE
};
enum gb_migration_mode : uint8_t {
    GB_MIGRATE_NONE = 0,
    GB_MIGRATE_FALLBACK = 1,
    GB_MIGRATE_TARGET = 2
};
enum gb_runtime_renderer : uint8_t {
    GB_RENDERER_SOFTWARE_SDR = 0,
    GB_RENDERER_GRAPHITE_VULKAN = 1,
    GB_RENDERER_AUTO = 2
};
enum : uint32_t { GB_SCHEMA_NONE = UINT32_MAX };
struct gb_schema_error {
    int error;
    uint32_t start, end;
    char message[192];
};
struct gb_decl_restart {
    uint32_t max_attempts;
    bool disabled, restart_uninitialized;
    uint64_t initial_backoff_ns, max_backoff_ns, window_ns;
};
struct gb_decl_runtime {
    enum gb_runtime_renderer renderer;
    bool share_worker_group, explicit_renderer;
    uint32_t theme; /* Renderer-owned option table, or NONE. */
    struct gb_keyboard_limits keyboard;
    size_t composition_bytes;
    struct gb_decl_restart restart;
    uint64_t arena_bytes, cache_bytes, gpu_bytes;
    uint64_t view_bytes, text_bytes, registry_bytes, service_bytes, wasm_bytes;
    uint32_t buffers, max_instances, starting_limit;
    uint32_t wallpaper;
};
struct gb_decl_provider {
    /* Names are source keys; module is a string node in the typed input. */
    uint32_t source, module, config, grants, limits;
    enum gb_provider_scope scope;
    enum gb_provider_start start;
    enum gb_path_location module_location;
};
struct gb_decl_limits {
    uint64_t model_bytes, call_timeout_ns,
        startup_timeout_ns; /* Zero inherits the scope admission budget. */
    double cpu_share;       /* Zero means unspecified; enforcing it is an admission obligation. */
    uint32_t stack_bytes, memory_pages, input_bytes, output_bytes, pending_events, capabilities;
    uint64_t address_bytes, icu_bytes;
    uint32_t calendar_work;
    uint64_t slice_target_ns, shutdown_grace_ns;
};
struct gb_decl_provider_plan {
    struct gb_decl_limits limits;
    struct gb_decl_restart restart;
    uint32_t module_offset, config_offset, first_grant, grant_count;
    uint64_t service_bytes;
    uint32_t file_count, initial_bytes;
};
struct gb_decl_grant {
    uint32_t source;
    enum gb_decl_grant_kind kind;
    enum gb_path_location location;
    bool writable; /* Only a block grant can authorize writes. */
    union {
        struct {
            uint32_t path_offset, path_length, path_source, max_bytes;
            uint32_t seed_offset, seed_length, seed_source;
            enum gb_path_location seed_location;
        } file;
        struct {
            uint64_t minimum_ns;
            uint32_t minimum_source;
        } timer;
        struct {
            uint64_t allocation_bytes;
            uint32_t
                formatting; /* bit 0 timezone, bit 1 locale; native admission checks support. */
        } clock;
        struct {
            uint64_t allocation_bytes;
            uint32_t result_bytes;
        } frame;
        struct {
            uint32_t plan;
        } stream;
        struct {
            uint32_t plan;
        } image;
    };
};
struct gb_decl_image {
    uint64_t allocation_bytes, worker_bytes, timeout_ns;
    uint32_t files, chunk_bytes;
    uint32_t theme_offset, theme_length;
    uint32_t theme_dirs_offset, theme_dirs_length;
};
const struct gb_decl_image *gb_declarations_image(const struct gb_declarations *declarations,
                                                  uint32_t provider, uint32_t ordinal);
const char *gb_declarations_image_theme(const struct gb_declarations *declarations,
                                        uint32_t provider, uint32_t ordinal);
const char *gb_declarations_image_theme_dirs(const struct gb_declarations *declarations,
                                             uint32_t provider, uint32_t ordinal);
enum gb_decl_stream_kind : uint8_t { GB_DECL_TCP, GB_DECL_UNIX, GB_DECL_STREAM_AUTO };
struct gb_decl_stream {
    uint64_t connect_timeout_ns, attempt_delay_ns, allocation_bytes, resolution_bytes;
    uint32_t name_offset, name_length, name_source, connections, receive_bytes, send_bytes;
    uint32_t socket_receive_bytes, socket_send_bytes, address_bytes;
    uint16_t port;
    enum gb_decl_stream_kind kind;
    bool no_delay;
};
const struct gb_decl_stream *gb_declarations_stream(const struct gb_declarations *declarations,
                                                    uint32_t provider, uint32_t ordinal);
const char *gb_declarations_stream_name(const struct gb_declarations *declarations,
                                        uint32_t provider, uint32_t ordinal);
const struct gb_decl_provider_plan *
gb_declarations_provider_plan(const struct gb_declarations *declarations, uint32_t provider);
const struct gb_decl_grant *
gb_declarations_provider_grant(const struct gb_declarations *declarations, uint32_t provider,
                               uint32_t ordinal);
/* Prepared paths are nonempty, NUL-terminated, immutable, with location encoded
 * separately. Borrow through the operation using them, including cancellation. */
const char *gb_declarations_module_path(const struct gb_declarations *declarations,
                                        uint32_t provider);
const char *gb_declarations_file_path(const struct gb_declarations *declarations, uint32_t provider,
                                      uint32_t ordinal);
const char *gb_declarations_file_seed_path(const struct gb_declarations *declarations,
                                           uint32_t provider, uint32_t ordinal);
struct gb_bytes gb_declarations_provider_configuration(const struct gb_declarations *declarations,
                                                       uint32_t provider);
uint32_t gb_declarations_find_provider(const struct gb_declarations *declarations,
                                       struct gb_bytes name);
/* Compare the prepared execution and grant contracts. Source positions and
 * eager/on-demand scheduling belong to their configuration generation. File
 * object identity and current access are checked by resource admission. */
bool gb_declarations_same_provider(const struct gb_declarations *a, uint32_t ai,
                                   const struct gb_declarations *b, uint32_t bi);
bool gb_declarations_same_values(const struct gb_declarations *a, const struct gb_declarations *b);
/* Excludes only the first-configure wait policy of the output rules. */
bool gb_declarations_same_live_values(const struct gb_declarations *a,
                                      const struct gb_declarations *b);
enum : uint8_t {
    GB_VIEW_POINTER_ACTIONS = 1,
    GB_VIEW_SCREEN_HINTS = 2,
    GB_VIEW_ACTIVATION = 4,
    GB_VIEW_POPUP_ACTIONS = 8,
    GB_VIEW_RESIZE_ACTIONS = 16,
    GB_VIEW_CURSOR_HINTS = 32
};
struct gb_decl_view {
    uint32_t source, root, first, count;
    bool requires_row, interactive;
    uint8_t pointer_actions;
    bool text_input;
};
/* Nodes are produced directly in preorder. Child ranges are reserved when
 * their source arity becomes known and filled as children enter. The separate
 * completion order is emitted when nodes finish, never reconstructed later. */
struct gb_decl_node {
    uint32_t source, parent, subtree_end, style, actions,
        when_plan; /* actions/when_plan: or NONE */
    enum gb_view_kind kind;
    uint8_t flags, cursor, when_flags;
    union {
        struct {
            uint32_t first, count;
        } children;
        struct {
            uint32_t provider, representation, config;
        } widget;
        struct {
            uint32_t view;
        } reference;
        struct {
            uint32_t child, provider, table;
        } repeat;
        struct {
            uint32_t plan, caret_cell;
        } text;
        struct {
            uint32_t source, representation, cell;
        } image;
        struct {
            uint32_t offset, length, source;
        } literal;
    };
};
enum : uint8_t {
    GB_NODE_ROW_CONTEXT = 1,
    GB_NODE_REQUIRES_ROW = 2,
    GB_NODE_CONTENT_PLAN = 4,
    GB_NODE_ACTION_ROW = 8,
    GB_NODE_IME_END = 16,
    GB_NODE_IME_CELL = 32,
    GB_NODE_IME_SPACES = 64,
    GB_NODE_POPUP_OWNER = 128
};
struct gb_decl_model_source {
    uint32_t provider, table;
};
/* source names a GBC string (decoded byte range) or parts array (ordinal range).
 * The range preserves the original contributing items after literal folding. */
struct gb_decl_origin {
    uint32_t source, first, end;
};
struct gb_decl_content_program {
    struct gb_binding_program program;
    const struct gb_decl_model_source *sources;
    const struct gb_decl_origin *origins;
};
enum : uint8_t { GB_NODE_WHEN_NEGATE = 1 };
struct gb_decl_node_when {
    struct gb_decl_model_source source;
    struct gb_binding_code_cell cell;
    struct gb_bytes column;
    uint32_t origin;
    bool negate;
};
[[nodiscard]] int gb_declarations_node_when(const struct gb_declarations *declarations,
                                            uint32_t node, struct gb_decl_node_when *out);
/* Prepared text/image source programs borrow their immutable declaration owner.
 * Image plans have one source/cell and no formatting parts. ENODATA identifies
 * literal text or an image kind without a model binding. No schema/name parsing. */
[[nodiscard]] int gb_declarations_content_program(const struct gb_declarations *declarations,
                                                  uint32_t node,
                                                  struct gb_decl_content_program *program);
[[nodiscard]] int gb_declarations_text_literal(const struct gb_declarations *declarations,
                                               uint32_t node, struct gb_bytes *text);
struct gb_decl_alias {
    uint32_t source, patterns[4], flags;
};
enum gb_popup_backdrop : uint8_t {
    GB_POPUP_BACKDROP_AUTO,
    GB_POPUP_BACKDROP_COMPOSITOR,
    GB_POPUP_BACKDROP_LIVE,
};
struct gb_decl_output {
    uint32_t source, bar, view, style, autohide; /* bar NONE means "main". */
    uint32_t patterns[4]; /* name, description, make, model; NONE is universal. */
    uint32_t present, node_paths[2];
    uint32_t alias_id, migration_target, glass_elements;
    float glass_radius, glass_tint_amount;
    double width, height, exclusive_zone, margin[4];
    gb_raster_scale scale, ui_scale;
    enum gb_edge edge;
    uint8_t layer, keyboard, specificity, exclusive_mode, color_policy;
    bool visible, autohide_enabled;
    uint8_t autohide_present, exclusive_edge, input_region, migration_mode, glass_kind,
        glass_backdrop;
    bool glass_interactive;
    uint8_t popup_backdrop;
    uint64_t reveal_ns, hide_ns, configure_timeout_ns;
};
enum : uint32_t {
    GB_OUTPUT_VIEW = 1u << 0,
    GB_OUTPUT_STYLE = 1u << 1,
    GB_OUTPUT_AUTOHIDE = 1u << 2,
    GB_OUTPUT_EDGE = 1u << 3,
    GB_OUTPUT_LAYER = 1u << 4,
    GB_OUTPUT_KEYBOARD = 1u << 5,
    GB_OUTPUT_WIDTH = 1u << 6,
    GB_OUTPUT_HEIGHT = 1u << 7,
    GB_OUTPUT_EXCLUSIVE = 1u << 8,
    GB_OUTPUT_MARGIN = 1u << 9,
    GB_OUTPUT_VISIBLE = 1u << 10,
    GB_OUTPUT_COLOR = 1u << 11,
    GB_OUTPUT_SCALE = 1u << 12,
    GB_OUTPUT_RENDER_NODE = 1u << 13,
    GB_OUTPUT_SAMPLE_NODE = 1u << 14,
    GB_OUTPUT_CONFIGURE_TIMEOUT = 1u << 15,
    GB_OUTPUT_EXCLUSIVE_EDGE = 1u << 16,
    GB_OUTPUT_INPUT_REGION = 1u << 17,
    GB_OUTPUT_MIGRATION = 1u << 18,
    GB_OUTPUT_UI_SCALE = 1u << 19,
    GB_OUTPUT_GLASS = 1u << 20
};
enum : uint32_t {
    GB_WIN_VIEW,
    GB_WIN_EDGE,
    GB_WIN_LAYER,
    GB_WIN_KEYBOARD,
    GB_WIN_WIDTH,
    GB_WIN_HEIGHT,
    GB_WIN_EXCLUSIVE,
    GB_WIN_MARGIN,
    GB_WIN_VISIBLE,
    GB_WIN_COLOR,
    GB_WIN_SCALE,
    GB_WIN_UI_SCALE,
    GB_WIN_RENDER_NODE,
    GB_WIN_SAMPLE_NODE,
    GB_WIN_CONFIGURE_TIMEOUT,
    GB_WIN_AUTOHIDE,
    GB_WIN_REVEAL_DELAY,
    GB_WIN_HIDE_DELAY,
    GB_WIN_EXCLUSIVE_EDGE,
    GB_WIN_INPUT_REGION,
    GB_WIN_MIGRATION,
    GB_WIN_GLASS,
    GB_WIN_COUNT
};
struct gb_output_identity {
    struct gb_bytes name, description, make, model;
    struct gb_bytes layout_name, layout_description, alias;
};
struct gb_style_declaration {
    uint32_t source, rule;
};
/* Geometry and autohide are resolved per field. Renderer style declarations
 * remain a complete ordered cascade, including the theme, never just its last
 * table. The declaration program/backing input must outlive this value. */
struct gb_output_effective {
    struct gb_bytes node_paths[2];
    const struct gb_declarations *owner;
    struct gb_bytes bar, migration_target, glass_elements;
    struct gb_panel_material glass;
    uint32_t view, present, winners[GB_WIN_COUNT];
    double width, height, exclusive_zone, margin[4];
    gb_raster_scale scale, ui_scale;
    uint64_t reveal_ns, hide_ns, configure_timeout_ns;
    enum gb_edge edge;
    uint8_t layer, keyboard, exclusive_mode, color_policy, exclusive_edge, input_region;
    uint8_t migration_mode, glass_backdrop;
    bool visible, autohide_enabled, glass_interactive;
    uint8_t popup_backdrop;
    struct gb_style_declaration *styles;
    uint32_t style_count, style_capacity;
};
void gb_output_effective_destroy(struct gb_output_effective *effective);
uint32_t gb_declarations_alias_count(const struct gb_declarations *declarations);
int gb_declarations_output_alias(const struct gb_declarations *declarations,
                                 const struct gb_output_identity *output,
                                 struct gb_glob_workspace **workspace, size_t work_budget,
                                 struct gb_bytes *out_alias);

/* Compiles host declaration structure, symbol references, inline view topology,
 * template dependencies and output selectors. Source is already validated GBC1
 * and remains immutable/live through destroy. Renderer-owned style/theme,
 * service-specific grant options and module options are explicit preflight
 * domains, not silently accepted runtime effects. Successful structural
 * compilation alone does not authorize publication or resource admission. */
[[nodiscard]] int gb_declarations_compile(struct gb_declarations **out,
                                          const struct gb_config *source, size_t budget,
                                          struct gb_schema_error *error);
void gb_declarations_destroy(struct gb_declarations **declarations);
/* Owner-thread reference ownership. Compiled (unmapped) declarations still
 * borrow their input image through the last reference. Mapped artifacts own it. */
void gb_declarations_acquire(struct gb_declarations *declarations);
size_t gb_declarations_allocation(const struct gb_declarations *declarations);
const struct gb_config *gb_declarations_input(const struct gb_declarations *declarations);
struct gb_bytes gb_declarations_wallpaper(const struct gb_declarations *declarations);
struct gb_bytes gb_declarations_output_bar(const struct gb_declarations *declarations, uint32_t id);
const struct gb_decl_runtime *gb_declarations_runtime(const struct gb_declarations *declarations);
uint32_t gb_declarations_provider_count(const struct gb_declarations *declarations);
/* Prepared provider IDs in declaration order for this scope/start class. */
[[nodiscard]] int gb_declarations_provider_bucket(const struct gb_declarations *declarations,
                                                  enum gb_provider_scope scope,
                                                  enum gb_provider_start start,
                                                  const uint32_t **ids, uint32_t *count);
const struct gb_decl_provider *gb_declarations_provider(const struct gb_declarations *declarations,
                                                        uint32_t id);
uint32_t gb_declarations_view_count(const struct gb_declarations *declarations);
const struct gb_decl_view *gb_declarations_view(const struct gb_declarations *declarations,
                                                uint32_t id);
uint32_t gb_declarations_node_count(const struct gb_declarations *declarations);
const struct gb_decl_node *gb_declarations_node(const struct gb_declarations *declarations,
                                                uint32_t id);
[[nodiscard]] int gb_declarations_child(const struct gb_declarations *declarations, uint32_t node,
                                        uint32_t ordinal, uint32_t *child);
/* Intrinsic/reduction order over all inline nodes. Referenced templates have a
 * separate dependency order, with callees before callers; neither order drops
 * original node/definition identity. */
const uint32_t *gb_declarations_reduction(const struct gb_declarations *declarations);
const uint32_t *gb_declarations_dependencies(const struct gb_declarations *declarations);
uint32_t gb_declarations_output_count(const struct gb_declarations *declarations);
const struct gb_decl_output *gb_declarations_output(const struct gb_declarations *declarations,
                                                    uint32_t id);
/* Exact > pattern > universal, then later source-array order. Returns ENOENT
 * if this bar has no matching declarations. out must be zero-initialized or a
 * previously returned value; failure preserves it. Success releases/replaces
 * its old style vector. work_budget covers scratch plus candidate style storage,
 * excluding the caller's previous result. Pure resolution: no Wayland I/O. */
[[nodiscard]] int gb_declarations_resolve(const struct gb_declarations *declarations,
                                          struct gb_bytes bar,
                                          const struct gb_output_identity *output,
                                          struct gb_glob_workspace **workspace, size_t work_budget,
                                          struct gb_output_effective *effective);
#endif
