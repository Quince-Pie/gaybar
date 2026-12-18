#include "terminal.h"
#include "ghostty-keymap.h"
#include "module/buffer.h"
#include "module/model_writer.h"
#include "module/sdk.h"
#include "protocol/key.h"
#include <ghostty/vt.h>
#include <limits.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

/* Zig and the RVVM/SDK C code share the module's libc heap. In particular
 * an over-aligned block cannot go through ordinary realloc on growth. */
static void *vt_alloc(void *ctx, size_t n, uint8_t shift, uintptr_t pc)
{
    (void)ctx;
    (void)pc;
    if (shift >= sizeof(size_t) * CHAR_BIT)
        return nullptr;
    size_t alignment = (size_t)1 << shift;
    if (alignment <= alignof(max_align_t))
        return malloc(n);
    size_t rounded;
    if (ckd_add(&rounded, n, alignment - 1))
        return nullptr;
    return aligned_alloc(alignment, rounded & ~(alignment - 1));
}
static bool vt_resize(void *ctx, void *p, size_t length, uint8_t shift, size_t n, uintptr_t pc)
{
    (void)ctx;
    (void)p;
    (void)shift;
    (void)pc;
    return n <= length;
}
static void *vt_remap(void *ctx, void *p, size_t length, uint8_t shift, size_t n, uintptr_t pc)
{
    if (n <= length)
        return p;
    if (shift < sizeof(size_t) * CHAR_BIT && ((size_t)1 << shift) <= alignof(max_align_t))
        return realloc(p, n);
    void *next = vt_alloc(ctx, n, shift, pc);
    if (next) {
        memcpy(next, p, length);
        free(p);
    }
    return next;
}
static void vt_free(void *ctx, void *p, size_t n, uint8_t shift, uintptr_t pc)
{
    (void)ctx;
    (void)n;
    (void)shift;
    (void)pc;
    free(p);
}
static const GhosttyAllocatorVtable vtable = {
    .alloc = vt_alloc, .resize = vt_resize, .remap = vt_remap, .free = vt_free};
static const GhosttyAllocator allocator = {.vtable = &vtable};

enum : uint8_t {
    SPAN_BOLD = 1u << 0,
    SPAN_ITALIC = 1u << 1,
    SPAN_UNDERLINE = 1u << 2,
    SPAN_DIM = 1u << 3,
    SPAN_INVERSE = 1u << 4,
    SPAN_SELECTED = 1u << 5,
    SPAN_HAS_BG = 1u << 6
};

struct span {
    uint16_t start_col, end_col;
    uint32_t rel_offset, length;
    GhosttyColorRgb fg, bg;
    uint8_t flags, reserved;
};
static_assert(sizeof(struct span) == 20 && sizeof(GhosttyColorRgb) == 3);

struct span_vec {
    struct span *data;
    uint32_t length, capacity;
};

struct row {
    GhosttyRenderStateRowId id;
    uint32_t offset, length;
    uint32_t span_offset, span_count;
};

static const struct gb_column_spec columns[] = {
    {GB_BYTES_INITIALIZER("text"), {}, GB_VALUE_TEXT, false},
    {GB_BYTES_INITIALIZER("identity_a"), {}, GB_VALUE_U64, false},
    {GB_BYTES_INITIALIZER("identity_b"), {}, GB_VALUE_U64, false},
    {GB_BYTES_INITIALIZER("cursor"), {}, GB_VALUE_U64, true},
    {GB_BYTES_INITIALIZER("cursor_byte"), {}, GB_VALUE_U64, true}};

static const struct gb_column_spec span_columns[] = {
    {GB_BYTES_INITIALIZER("row"), {}, GB_WIRE_U16, false},
    {GB_BYTES_INITIALIZER("start_col"), {}, GB_WIRE_U16, false},
    {GB_BYTES_INITIALIZER("end_col"), {}, GB_WIRE_U16, false},
    {GB_BYTES_INITIALIZER("byte_offset"), {}, GB_WIRE_U32, false},
    {GB_BYTES_INITIALIZER("text"), {}, GB_VALUE_TEXT, false},
    {GB_BYTES_INITIALIZER("fg"), {}, GB_WIRE_FIXED_TEXT(7), false},
    {GB_BYTES_INITIALIZER("bg"), {}, GB_WIRE_FIXED_TEXT(7), false},
    {GB_BYTES_INITIALIZER("bold"), {}, GB_VALUE_BOOL, false},
    {GB_BYTES_INITIALIZER("italic"), {}, GB_VALUE_BOOL, false},
    {GB_BYTES_INITIALIZER("underline"), {}, GB_VALUE_BOOL, false},
    {GB_BYTES_INITIALIZER("dim"), {}, GB_VALUE_BOOL, false},
    {GB_BYTES_INITIALIZER("inverse"), {}, GB_VALUE_BOOL, false},
    {GB_BYTES_INITIALIZER("selected"), {}, GB_VALUE_BOOL, false},
    {GB_BYTES_INITIALIZER("has_bg"), {}, GB_VALUE_BOOL, false}};

static const struct gb_column_spec clipboard_columns[] = {
    {GB_BYTES_INITIALIZER("text"), {}, GB_VALUE_TEXT, false},
    {GB_BYTES_INITIALIZER("revision"), {}, GB_VALUE_U64, false},
    {GB_BYTES_INITIALIZER("bytes"), {}, GB_VALUE_U64, false}};

enum {
    TABLE_FRAMING = GB_RECORD_HEADER + 4 + sizeof("console") - 1,
    SPANS_FRAMING = GB_RECORD_HEADER + 4 + sizeof("console_spans") - 1,
    CLIPBOARD_FRAMING = GB_RECORD_HEADER + 4 + sizeof("clipboard") - 1,
    CONTINUATION_LIMIT = 65536
};

static const GhosttyColorRgb default_fg = {0xf1, 0xf1, 0xf1};
static const GhosttyColorRgb default_bg = {0x16, 0x18, 0x21};

static struct terminal_state {
    GhosttyTerminal terminal;
    GhosttyKeyEncoder encoder;
    GhosttyKeyEvent key;
    GhosttyRenderState render;
    GhosttyRenderStateRowIterator iterator;
    GhosttyRenderStateRowCells cells;
    struct row *row;
    uint64_t *caret_offsets;
    struct span_vec spans, next_spans;
    struct gb_buffer text, next, key_bytes, clipboard;
    /* Frozen screen image lives only during a multi-reply publication. */
    struct {
        uint8_t *data;
        uint32_t console, total, sent;
    } transfer;
    uint64_t clipboard_revision;
    uint32_t offset_row, frame_budget;
    uint16_t width, height, count;
    uint16_t cursor_x, cursor_y;
    int reply_error;
    bool published, cached, cursor_visible, clipboard_dirty, spans_dirty;
} vt;

static void pty_reply(GhosttyTerminal terminal, void *userdata, const uint8_t *p, size_t length)
{
    (void)terminal;
    (void)userdata;
    int r = gb_workspace_uart_enqueue(p, (uint32_t)length);
    if (r && !vt.reply_error)
        vt.reply_error = r;
}
static int vt_error(GhosttyResult r)
{
    return r == GHOSTTY_SUCCESS         ? 0
           : r == GHOSTTY_OUT_OF_MEMORY ? -GB_ENOMEM
           : r == GHOSTTY_INVALID_VALUE ? -GB_EINVAL
           : r == GHOSTTY_NO_VALUE      ? -GB_ENOENT
                                        : -GB_EIO;
}
static bool same_bytes(struct gb_bytes name, const char *s)
{
    return name.length == strlen(s) && !memcmp(name.data, s, name.length);
}
static int span_vec_push(struct span_vec *vec, const struct span *item)
{
    if (vec->length == vec->capacity) {
        uint32_t next_cap = vec->capacity ? vec->capacity * 2 : 64;
        if (next_cap < vec->capacity)
            return -GB_EOVERFLOW;
        size_t bytes;
        if (ckd_mul(&bytes, (size_t)next_cap, sizeof(*vec->data)))
            return -GB_EOVERFLOW;
        struct span *grown = realloc(vec->data, bytes);
        if (!grown)
            return -GB_ENOMEM;
        vec->data = grown;
        vec->capacity = next_cap;
    }
    vec->data[vec->length++] = *item;
    return 0;
}
static int span_vec_append(struct span_vec *vec, const struct span *items, uint32_t count)
{
    if (!count)
        return 0;
    uint32_t needed;
    if (ckd_add(&needed, vec->length, count))
        return -GB_EOVERFLOW;
    if (needed > vec->capacity) {
        uint32_t next_cap = vec->capacity ? vec->capacity : 64;
        while (next_cap < needed) {
            if (next_cap > UINT32_MAX / 2) {
                next_cap = needed;
                break;
            }
            next_cap *= 2;
        }
        size_t bytes;
        if (ckd_mul(&bytes, (size_t)next_cap, sizeof(*vec->data)))
            return -GB_EOVERFLOW;
        struct span *grown = realloc(vec->data, bytes);
        if (!grown)
            return -GB_ENOMEM;
        vec->data = grown;
        vec->capacity = next_cap;
    }
    memcpy(vec->data + vec->length, items, (size_t)count * sizeof(*items));
    vec->length = needed;
    return 0;
}
static GhosttyResult configure_terminal(GhosttyTerminal term, uint32_t scrollback,
                                        bool preserve_colors)
{
    size_t history = scrollback;
    GhosttyResult r =
        ghostty_terminal_set(term, GHOSTTY_TERMINAL_OPT_SCROLLBACK_MAX_BYTES, &history);
    size_t cont = CONTINUATION_LIMIT;
    if (!r)
        r = ghostty_terminal_set(term, GHOSTTY_TERMINAL_OPT_CONTINUATION_MAX_BYTES, &cont);
    if (!r)
        r = ghostty_terminal_set(term, GHOSTTY_TERMINAL_OPT_WRITE_PTY,
                                 (const void *)(uintptr_t)pty_reply);
    GhosttyColorRgb existing;
    if (!r && (!preserve_colors ||
               ghostty_terminal_get(term, GHOSTTY_TERMINAL_DATA_COLOR_FOREGROUND_DEFAULT,
                                    &existing) == GHOSTTY_NO_VALUE))
        r = ghostty_terminal_set(term, GHOSTTY_TERMINAL_OPT_COLOR_FOREGROUND, &default_fg);
    if (!r && (!preserve_colors ||
               ghostty_terminal_get(term, GHOSTTY_TERMINAL_DATA_COLOR_BACKGROUND_DEFAULT,
                                    &existing) == GHOSTTY_NO_VALUE))
        r = ghostty_terminal_set(term, GHOSTTY_TERMINAL_OPT_COLOR_BACKGROUND, &default_bg);
    return r;
}
static void close_handles(struct terminal_state *state)
{
    if (state->key)
        ghostty_key_event_free(state->key);
    if (state->encoder)
        ghostty_key_encoder_free(state->encoder);
    gb_buffer_free(&state->key_bytes);
    gb_buffer_free(&state->clipboard);
    if (state->cells)
        ghostty_render_state_row_cells_free(state->cells);
    if (state->iterator)
        ghostty_render_state_row_iterator_free(state->iterator);
    if (state->render)
        ghostty_render_state_free(state->render);
    if (state->terminal)
        ghostty_terminal_free(state->terminal);
    gb_buffer_free(&state->text);
    gb_buffer_free(&state->next);
    free(state->spans.data);
    free(state->next_spans.data);
    free(state->row);
    free(state->caret_offsets);
    free(state->transfer.data);
    *state = (struct terminal_state){};
}
static int setup_handles(struct terminal_state *state, uint16_t width, uint16_t rows,
                         uint32_t scrollback, uint32_t frame_budget, GhosttyTerminal restored)
{
    state->terminal = restored;
    uint32_t clip_min;
    int check = gb_model_size(clipboard_columns, 3, 1, 0, &clip_min);
    if (check || frame_budget < TABLE_FRAMING + SPANS_FRAMING + 16)
        return check ? check : -GB_EMSGSIZE;
    state->row = calloc(rows, sizeof(*state->row));
    if (!state->row)
        return -GB_ENOMEM;
    state->caret_offsets = calloc(width, sizeof(*state->caret_offsets));
    if (!state->caret_offsets)
        return -GB_ENOMEM;
    state->offset_row = UINT32_MAX;
    state->width = width;
    state->height = rows;
    state->frame_budget = frame_budget;
    state->text.limit = state->next.limit = UINT32_MAX;
    state->clipboard.limit = frame_budget > clip_min + CLIPBOARD_FRAMING
                                 ? frame_budget - clip_min - CLIPBOARD_FRAMING
                                 : 0;
    GhosttyResult r = GHOSTTY_SUCCESS;
    if (restored) {
        r = configure_terminal(state->terminal, scrollback, true);
        if (!r) {
            uint16_t cur_cols = 0, cur_rows = 0;
            (void)ghostty_terminal_get(state->terminal, GHOSTTY_TERMINAL_DATA_COLS, &cur_cols);
            (void)ghostty_terminal_get(state->terminal, GHOSTTY_TERMINAL_DATA_ROWS, &cur_rows);
            if (cur_cols != width || cur_rows != rows)
                r = ghostty_terminal_resize(state->terminal, width, rows, 0, 0);
        }
    } else {
        r = ghostty_terminal_new(&allocator, &state->terminal, width, rows);
        if (!r)
            r = configure_terminal(state->terminal, scrollback, false);
    }
    if (!r)
        r = ghostty_key_encoder_new(&allocator, &state->encoder);
    if (!r)
        r = ghostty_key_event_new(&allocator, &state->key);
    if (!r)
        r = ghostty_render_state_new(&allocator, &state->render);
    if (!r)
        r = ghostty_render_state_row_iterator_new(&allocator, &state->iterator);
    if (!r)
        r = ghostty_render_state_row_cells_new(&allocator, &state->cells);
    return vt_error(r);
}
int gb_workspace_terminal_open(uint16_t width, uint16_t rows, uint32_t scrollback,
                               uint32_t frame_budget)
{
    if (!width || !rows || vt.terminal)
        return -GB_EINVAL;
    int r = setup_handles(&vt, width, rows, scrollback, frame_budget, nullptr);
    if (r)
        close_handles(&vt);
    return r;
}
void gb_workspace_terminal_close(void)
{
    close_handles(&vt);
}
void gb_workspace_terminal_write(const uint8_t *p, uint32_t n)
{
    ghostty_terminal_vt_write(vt.terminal, p, n);
}
int gb_workspace_terminal_scroll(intptr_t lines)
{
    if (!vt.terminal)
        return -GB_ENOENT;
    GhosttyTerminalScrollViewport scroll = {.tag = GHOSTTY_SCROLL_VIEWPORT_DELTA};
    scroll.value.delta = lines;
    ghostty_terminal_scroll_viewport(vt.terminal, scroll);
    vt.published = false;
    return 0;
}
int gb_workspace_terminal_resize(uint16_t width, uint16_t rows, uint32_t cell_width,
                                 uint32_t cell_height)
{
    if (!vt.terminal)
        return -GB_ENOENT;
    if (!width || !rows)
        return -GB_EINVAL;
    struct row *next_row = calloc(rows, sizeof(*next_row));
    uint64_t *next_caret = calloc(width, sizeof(*next_caret));
    if (!next_row || !next_caret) {
        free(next_row);
        free(next_caret);
        return -GB_ENOMEM;
    }
    GhosttyResult r = ghostty_terminal_resize(vt.terminal, width, rows, cell_width, cell_height);
    if (r) {
        free(next_row);
        free(next_caret);
        return vt_error(r);
    }
    free(vt.row);
    free(vt.caret_offsets);
    vt.row = next_row;
    vt.caret_offsets = next_caret;
    vt.width = width;
    vt.height = rows;
    vt.count = 0;
    vt.offset_row = UINT32_MAX;
    vt.text.limit = vt.next.limit = UINT32_MAX;
    vt.cached = false;
    vt.published = false;
    return 0;
}
static int config_int_field(const struct gb_config *args, const char *name, bool *found,
                            int64_t *out)
{
    *found = false;
    uint32_t id;
    int r = gb_config_find(args, 0,
                           (struct gb_bytes){(const uint8_t *)name, (uint32_t)strlen(name)}, &id);
    if (r == -GB_ENOENT)
        return 0;
    if (r)
        return r;
    struct gb_config_value v;
    r = gb_config_get(args, id, &v);
    if (r)
        return r;
    if (v.kind == GB_CONFIG_I64)
        *out = (int64_t)v.bits;
    else if (v.kind == GB_CONFIG_U64 && v.bits <= INT64_MAX)
        *out = (int64_t)v.bits;
    else
        return -GB_EINVAL;
    *found = true;
    return 0;
}
static int config_bool_field(const struct gb_config *args, const char *name, bool default_val,
                             bool *out)
{
    *out = default_val;
    uint32_t id;
    int r = gb_config_find(args, 0,
                           (struct gb_bytes){(const uint8_t *)name, (uint32_t)strlen(name)}, &id);
    if (r == -GB_ENOENT)
        return 0;
    if (r)
        return r;
    struct gb_config_value v;
    r = gb_config_get(args, id, &v);
    if (r)
        return r;
    if (v.kind != GB_CONFIG_BOOL)
        return -GB_EINVAL;
    *out = v.bits != 0;
    return 0;
}
static int resolve_selection_args(const struct gb_config *args, bool *has_explicit, bool *clear_out,
                                  GhosttySelection *out_sel)
{
    *has_explicit = false;
    *clear_out = false;
    bool clear = false, all = false, rectangle = false;
    int r = config_bool_field(args, "clear", false, &clear);
    if (!r)
        r = config_bool_field(args, "all", false, &all);
    if (!r)
        r = config_bool_field(args, "rectangle", false, &rectangle);
    if (r)
        return r;
    GhosttyPointTag space = GHOSTTY_POINT_TAG_VIEWPORT;
    uint32_t space_id;
    r = gb_config_find(args, 0, GB_BYTES_LITERAL("space"), &space_id);
    if (!r) {
        struct gb_config_value sv;
        r = gb_config_get(args, space_id, &sv);
        if (r)
            return r;
        if (sv.kind != GB_CONFIG_STRING)
            return -GB_EINVAL;
        if (same_bytes(sv.text, "viewport"))
            space = GHOSTTY_POINT_TAG_VIEWPORT;
        else if (same_bytes(sv.text, "screen"))
            space = GHOSTTY_POINT_TAG_SCREEN;
        else if (same_bytes(sv.text, "active"))
            space = GHOSTTY_POINT_TAG_ACTIVE;
        else if (same_bytes(sv.text, "history"))
            space = GHOSTTY_POINT_TAG_HISTORY;
        else
            return -GB_EINVAL;
    } else if (r != -GB_ENOENT)
        return r;

    enum { MODE_CELL, MODE_WORD, MODE_LINE } mode = MODE_CELL;
    uint32_t mode_id;
    r = gb_config_find(args, 0, GB_BYTES_LITERAL("mode"), &mode_id);
    if (!r) {
        struct gb_config_value mv;
        r = gb_config_get(args, mode_id, &mv);
        if (r)
            return r;
        if (mv.kind != GB_CONFIG_STRING)
            return -GB_EINVAL;
        if (same_bytes(mv.text, "clear"))
            clear = true;
        else if (same_bytes(mv.text, "all"))
            all = true;
        else if (same_bytes(mv.text, "cell"))
            mode = MODE_CELL;
        else if (same_bytes(mv.text, "word"))
            mode = MODE_WORD;
        else if (same_bytes(mv.text, "line"))
            mode = MODE_LINE;
        else
            return -GB_EINVAL;
    } else if (r != -GB_ENOENT)
        return r;

    if (clear) {
        *has_explicit = true;
        *clear_out = true;
        return 0;
    }
    if (all) {
        *has_explicit = true;
        *out_sel = GHOSTTY_INIT_SIZED(GhosttySelection);
        return vt_error(ghostty_terminal_select_all(vt.terminal, out_sel));
    }

    bool have_sc, have_sr, have_ec, have_er;
    int64_t sc = 0, sr = 0, ec = 0, er = 0;
    r = config_int_field(args, "start_col", &have_sc, &sc);
    if (!r)
        r = config_int_field(args, "start_row", &have_sr, &sr);
    if (!r)
        r = config_int_field(args, "end_col", &have_ec, &ec);
    if (!r)
        r = config_int_field(args, "end_row", &have_er, &er);
    if (r)
        return r;
    if (!have_sc && !have_sr && !have_ec && !have_er)
        return 0;
    if (!have_sc || !have_sr)
        return -GB_EINVAL;
    if (!have_ec)
        ec = sc;
    if (!have_er)
        er = sr;
    if (sc < 0)
        sc = 0;
    if (ec < 0)
        ec = 0;
    if (sr < 0)
        sr = 0;
    if (er < 0)
        er = 0;
    if (sc >= vt.width)
        sc = vt.width - 1;
    if (ec >= vt.width)
        ec = vt.width - 1;
    if (space == GHOSTTY_POINT_TAG_VIEWPORT || space == GHOSTTY_POINT_TAG_ACTIVE) {
        if (sr >= vt.height)
            sr = vt.height - 1;
        if (er >= vt.height)
            er = vt.height - 1;
    } else if (sr > UINT32_MAX || er > UINT32_MAX)
        return -GB_ERANGE;

    GhosttyPoint sp = {.tag = space, .value = {.coordinate = {(uint16_t)sc, (uint32_t)sr}}};
    GhosttyPoint ep = {.tag = space, .value = {.coordinate = {(uint16_t)ec, (uint32_t)er}}};
    GhosttyGridRef sref = GHOSTTY_INIT_SIZED(GhosttyGridRef);
    GhosttyGridRef eref = GHOSTTY_INIT_SIZED(GhosttyGridRef);
    GhosttyResult gr = ghostty_terminal_grid_ref(vt.terminal, sp, &sref);
    if (!gr)
        gr = ghostty_terminal_grid_ref(vt.terminal, ep, &eref);
    if (gr)
        return vt_error(gr);

    *out_sel = GHOSTTY_INIT_SIZED(GhosttySelection);
    if (mode == MODE_WORD && sc == ec && sr == er) {
        GhosttyTerminalSelectWordOptions wopts =
            GHOSTTY_INIT_SIZED(GhosttyTerminalSelectWordOptions);
        wopts.ref = sref;
        gr = ghostty_terminal_select_word(vt.terminal, &wopts, out_sel);
    } else if (mode == MODE_LINE && sr == er) {
        GhosttyTerminalSelectLineOptions lopts =
            GHOSTTY_INIT_SIZED(GhosttyTerminalSelectLineOptions);
        lopts.ref = sref;
        gr = ghostty_terminal_select_line(vt.terminal, &lopts, out_sel);
    } else {
        out_sel->start = sref;
        out_sel->end = eref;
        out_sel->rectangle = rectangle;
    }
    if (gr)
        return vt_error(gr);
    *has_explicit = true;
    return 0;
}
int gb_workspace_terminal_select(const struct gb_config *args, uint64_t *selected)
{
    if (!vt.terminal)
        return -GB_ENOENT;
    bool has_explicit = false, clear = false;
    GhosttySelection sel = GHOSTTY_INIT_SIZED(GhosttySelection);
    int r = resolve_selection_args(args, &has_explicit, &clear, &sel);
    if (r)
        return r;
    if (!has_explicit)
        return -GB_EINVAL;
    GhosttyResult gr =
        ghostty_terminal_set(vt.terminal, GHOSTTY_TERMINAL_OPT_SELECTION, clear ? nullptr : &sel);
    if (gr)
        return vt_error(gr);
    vt.cached = false;
    vt.published = false;
    *selected = clear ? 0 : 1;
    return 0;
}
int gb_workspace_terminal_copy(const struct gb_config *args, uint64_t *copied_bytes)
{
    if (!vt.terminal)
        return -GB_ENOENT;
    bool unwrap = true, trim = true;
    int r = config_bool_field(args, "unwrap", true, &unwrap);
    if (!r)
        r = config_bool_field(args, "trim", true, &trim);
    if (r)
        return r;
    bool has_explicit = false, clear = false;
    GhosttySelection sel = GHOSTTY_INIT_SIZED(GhosttySelection);
    r = resolve_selection_args(args, &has_explicit, &clear, &sel);
    if (r)
        return r;
    if (clear)
        return -GB_EINVAL;

    GhosttyTerminalSelectionFormatOptions fopts =
        GHOSTTY_INIT_SIZED(GhosttyTerminalSelectionFormatOptions);
    fopts.emit = GHOSTTY_FORMATTER_FORMAT_PLAIN;
    fopts.unwrap = unwrap;
    fopts.trim = trim;
    fopts.selection = has_explicit ? &sel : nullptr;

    uint8_t *formatted = nullptr;
    size_t len = 0;
    GhosttyResult gr =
        ghostty_terminal_selection_format_alloc(vt.terminal, &allocator, fopts, &formatted, &len);
    if (gr)
        return vt_error(gr);
    if (len > vt.clipboard.limit) {
        ghostty_free(&allocator, formatted, len);
        return -GB_EMSGSIZE;
    }
    if (vt.clipboard_revision == UINT64_MAX)
        r = -GB_EOVERFLOW;
    else
        r = gb_buffer_reserve(&vt.clipboard, (uint32_t)len);
    if (!r && len)
        memcpy(vt.clipboard.data, formatted, len);
    ghostty_free(&allocator, formatted, len);
    if (r)
        return r;
    vt.clipboard.length = (uint32_t)len;
    ++vt.clipboard_revision;
    vt.clipboard_dirty = true;
    vt.published = false;
    *copied_bytes = len;
    return 0;
}
struct gb_bytes gb_workspace_terminal_clipboard(uint64_t *revision)
{
    *revision = vt.clipboard_revision;
    return (struct gb_bytes){vt.clipboard.data, vt.clipboard.length};
}
static bool write_snapshot_chunk(void *userdata, const uint8_t *data, size_t length)
{
    int *error = userdata;
    uint32_t bytes;
    *error = ckd_add(&bytes, length, 0) ? -GB_EOVERFLOW
                                        : gb_module_state_append((struct gb_bytes){data, bytes});
    return *error == 0;
}
int gb_workspace_terminal_snapshot_write(void)
{
    int error = 0;
    GhosttyWriter writer = {.write = write_snapshot_chunk, .userdata = &error};
    GhosttyResult r = ghostty_snapshot_encode(vt.terminal, writer);
    return error ? error : vt_error(r);
}
int gb_workspace_terminal_snapshot_restore(const uint8_t *bytes, uint32_t len, uint16_t width,
                                           uint16_t rows, uint32_t scrollback,
                                           uint32_t frame_budget, struct gb_bytes clipboard,
                                           uint64_t clipboard_revision)
{
    if (!bytes || len < 10 || !width || !rows)
        return -GB_EPROTO;
    GhosttySnapshotDecoder decoder = nullptr;
    GhosttyResult r = ghostty_snapshot_decoder_new_buf(&allocator, &decoder, bytes, len);
    if (r)
        return r == GHOSTTY_OUT_OF_MEMORY ? -GB_ENOMEM : -GB_EPROTO;
    size_t max_cont = CONTINUATION_LIMIT;
    bool retain_cont = true;
    uint64_t no_kitty = 0;
    (void)ghostty_snapshot_decoder_set(decoder, GHOSTTY_SNAPSHOT_DECODER_OPT_MAX_CONTINUATION_BYTES,
                                       &max_cont);
    (void)ghostty_snapshot_decoder_set(decoder, GHOSTTY_SNAPSHOT_DECODER_OPT_RETAIN_CONTINUATION,
                                       &retain_cont);
    (void)ghostty_snapshot_decoder_set(
        decoder, GHOSTTY_SNAPSHOT_DECODER_OPT_KITTY_IMAGE_STORAGE_LIMIT, &no_kitty);
    GhosttyTerminal restored = nullptr;
    r = ghostty_snapshot_decoder_decode(decoder, &restored);
    size_t consumed = 0;
    if (!r)
        r = ghostty_snapshot_decoder_get(decoder, GHOSTTY_SNAPSHOT_DECODER_DATA_SOURCE_OFFSET,
                                         &consumed);
    ghostty_snapshot_decoder_free(decoder);
    if (r || !restored || consumed != len) {
        if (restored)
            ghostty_terminal_free(restored);
        return r == GHOSTTY_OUT_OF_MEMORY ? -GB_ENOMEM : -GB_EPROTO;
    }
    struct terminal_state next = {};
    int setup = setup_handles(&next, width, rows, scrollback, frame_budget, restored);
    if (!setup && clipboard.length > next.clipboard.limit)
        setup = -GB_EMSGSIZE;
    if (!setup && clipboard.length)
        setup = gb_buffer_append(&next.clipboard, clipboard.data, clipboard.length);
    if (setup) {
        close_handles(&next);
        return setup;
    }
    next.clipboard_revision = clipboard_revision;
    next.clipboard_dirty = clipboard_revision > 0;
    close_handles(&vt);
    vt = next;
    return 0;
}

static bool writing_key(GhosttyKey key)
{
    return key >= GHOSTTY_KEY_BACKQUOTE && key <= GHOSTTY_KEY_SLASH;
}
static GhosttyKey terminal_key(uint32_t code, uint32_t sym)
{
    GhosttyKey physical = code < sizeof(physical_keys) / sizeof(*physical_keys)
                              ? (GhosttyKey)physical_keys[code]
                              : GHOSTTY_KEY_UNIDENTIFIED;
    GhosttyKey mapped = logical_key(sym);
    if (mapped != GHOSTTY_KEY_UNIDENTIFIED && (!writing_key(physical) || !writing_key(mapped)))
        return mapped;
    return !sym || sym == 0xffffff || modifier_symbol(sym) ? GHOSTTY_KEY_UNIDENTIFIED : physical;
}
int gb_workspace_terminal_key(const struct gb_config *args, uint32_t available, uint64_t *written)
{
    static const char *const names[] = {"keycode",  "state",          "keysym",    "modifiers",
                                        "consumed", "base_codepoint", "composing", "text"};
    uint32_t n[7];
    struct gb_config_value v;
    for (unsigned i = 0; i < 8; ++i) {
        struct gb_bytes name = {(const uint8_t *)names[i], (uint32_t)strlen(names[i])};
        uint32_t id;
        int r = gb_config_find(args, 0, name, &id);
        if (!r)
            r = gb_config_get(args, id, &v);
        if (r)
            return r;
        if (i < 7) {
            if ((v.kind != GB_CONFIG_U64 && v.kind != GB_CONFIG_I64) || v.bits > UINT32_MAX)
                return -GB_EINVAL;
            n[i] = (uint32_t)v.bits;
        }
    }
    if (v.kind != GB_CONFIG_STRING || n[1] > GB_KEY_REPEAT || n[3] > 63 || (n[4] & ~n[3]) ||
        n[5] > 0x10ffff || (n[5] >= 0xd800 && n[5] <= 0xdfff) || n[6] > 1)
        return -GB_EINVAL;
    ghostty_key_encoder_setopt_from_terminal(vt.encoder, vt.terminal);
    ghostty_key_event_set_action(vt.key, (GhosttyKeyAction)n[1]);
    ghostty_key_event_set_key(vt.key, terminal_key(n[0], n[2]));
    ghostty_key_event_set_mods(vt.key, (GhosttyMods)n[3]);
    ghostty_key_event_set_consumed_mods(vt.key, (GhosttyMods)n[4]);
    ghostty_key_event_set_unshifted_codepoint(vt.key, n[5]);
    ghostty_key_event_set_composing(vt.key, n[6] != 0);
    ghostty_key_event_set_utf8(vt.key, (const char *)v.text.data, v.text.length);
    char local[64], *bytes = local;
    size_t size = 0;
    GhosttyResult result =
        ghostty_key_encoder_encode(vt.encoder, vt.key, local, sizeof(local), &size);
    int r = 0;
    if (result == GHOSTTY_OUT_OF_SPACE) {
        vt.key_bytes.limit = available;
        r = size > available ? -GB_ENOSPC : gb_buffer_reserve(&vt.key_bytes, (uint32_t)size);
        if (!r) {
            bytes = (char *)vt.key_bytes.data;
            result = ghostty_key_encoder_encode(vt.encoder, vt.key, bytes, size, &size);
        }
    }
    ghostty_key_event_set_utf8(vt.key, nullptr, 0);
    if (!r)
        r = vt_error(result);
    if (!r)
        r = gb_workspace_uart_enqueue((const uint8_t *)bytes, (uint32_t)size);
    if (!r)
        *written = size;
    return r;
}
static bool same_rgb(GhosttyColorRgb a, GhosttyColorRgb b)
{
    return a.r == b.r && a.g == b.g && a.b == b.b;
}
static bool same_span_style(const struct span *s, GhosttyColorRgb fg, GhosttyColorRgb bg,
                            uint8_t flags)
{
    return s->flags == flags && same_rgb(s->fg, fg) && same_rgb(s->bg, bg);
}
static void format_hex_color(GhosttyColorRgb c, uint8_t out[7])
{
    static const char digits[] = "0123456789abcdef";
    out[0] = '#';
    out[1] = (uint8_t)digits[c.r >> 4];
    out[2] = (uint8_t)digits[c.r & 15];
    out[3] = (uint8_t)digits[c.g >> 4];
    out[4] = (uint8_t)digits[c.g & 15];
    out[5] = (uint8_t)digits[c.b >> 4];
    out[6] = (uint8_t)digits[c.b & 15];
}
static int row_text(struct gb_buffer *text, struct span_vec *spans, bool caret,
                    const GhosttyRenderStateColors *colors)
{
    GhosttyRenderStateRowSelection row_sel = GHOSTTY_INIT_SIZED(GhosttyRenderStateRowSelection);
    bool has_row_sel =
        spans && ghostty_render_state_row_get(vt.iterator, GHOSTTY_RENDER_STATE_ROW_DATA_SELECTION,
                                              &row_sel) == GHOSTTY_SUCCESS;
    if (ghostty_render_state_row_get(vt.iterator, GHOSTTY_RENDER_STATE_ROW_DATA_CELLS, &vt.cells))
        return -GB_EIO;
    uint32_t blanks = 0, pending_span_blanks = 0, col = 0;
    uint64_t logical = 0, previous = 0;
    struct span active = {};
    bool has_active = false;

    while (ghostty_render_state_row_cells_next(vt.cells)) {
        if (col >= vt.width)
            return -GB_EPROTO;
        uint64_t start_byte = logical + blanks;
        if (caret)
            vt.caret_offsets[col] = start_byte;
        uint8_t small[16];
        GhosttyBuffer b = {.ptr = small, .cap = sizeof(small)};
        GhosttyResult result = ghostty_render_state_row_cells_get(
            vt.cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_GRAPHEMES_UTF8, &b);
        if (result && result != GHOSTTY_OUT_OF_SPACE)
            return vt_error(result);
        if (!b.len) {
            GhosttyCell raw;
            GhosttyCellWide wide;
            if (ghostty_render_state_row_cells_get(vt.cells,
                                                   GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_RAW, &raw) ||
                ghostty_cell_get(raw, GHOSTTY_CELL_DATA_WIDE, &wide))
                return -GB_EIO;
            if (wide == GHOSTTY_CELL_WIDE_SPACER_TAIL) {
                if (caret)
                    vt.caret_offsets[col] = previous;
                if (has_active && active.end_col == col && !pending_span_blanks)
                    active.end_col = (uint16_t)(col + 1);
                previous = start_byte;
                ++col;
                continue;
            }
        }

        GhosttyColorRgb eff_fg = colors ? colors->foreground : default_fg;
        GhosttyColorRgb eff_bg = colors ? colors->background : default_bg;
        uint8_t flags = 0;
        bool invisible = false;
        if (spans) {
            bool has_styling = false;
            if (ghostty_render_state_row_cells_get(
                    vt.cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_HAS_STYLING, &has_styling))
                return -GB_EIO;
            GhosttyColorRgb cell_bg = eff_bg;
            bool explicit_bg = ghostty_render_state_row_cells_get(
                                   vt.cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_BG_COLOR,
                                   &cell_bg) == GHOSTTY_SUCCESS;
            if (explicit_bg)
                eff_bg = cell_bg;
            if (has_styling) {
                GhosttyStyle st = GHOSTTY_INIT_SIZED(GhosttyStyle);
                if (ghostty_render_state_row_cells_get(
                        vt.cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_STYLE, &st))
                    return -GB_EIO;
                GhosttyColorRgb cell_fg = eff_fg;
                if (ghostty_render_state_row_cells_get(vt.cells,
                                                       GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_FG_COLOR,
                                                       &cell_fg) == GHOSTTY_SUCCESS)
                    eff_fg = cell_fg;
                if (st.bold)
                    flags |= SPAN_BOLD;
                if (st.italic)
                    flags |= SPAN_ITALIC;
                if (st.underline != GHOSTTY_SGR_UNDERLINE_NONE)
                    flags |= SPAN_UNDERLINE;
                if (st.faint)
                    flags |= SPAN_DIM;
                if (st.inverse)
                    flags |= SPAN_INVERSE;
                invisible = st.invisible;
            }
            if (has_row_sel && col >= row_sel.start_x && col <= row_sel.end_x)
                flags |= SPAN_SELECTED;
            bool has_bg = explicit_bg;
            if (flags & SPAN_INVERSE) {
                GhosttyColorRgb tmp = eff_fg;
                eff_fg = eff_bg;
                eff_bg = tmp;
                has_bg = true;
            }
            if (flags & SPAN_SELECTED) {
                eff_fg = (GhosttyColorRgb){0xff, 0xff, 0xff};
                eff_bg = (GhosttyColorRgb){0x33, 0x55, 0x88};
                has_bg = true;
            }
            if (invisible)
                eff_fg = eff_bg;
            if (has_bg)
                flags |= SPAN_HAS_BG;
        }

        bool styled_blank = !b.len && (flags & (SPAN_HAS_BG | SPAN_UNDERLINE | SPAN_SELECTED));
        if (!b.len && !styled_blank) {
            ++blanks;
            if (has_active && same_span_style(&active, eff_fg, eff_bg, flags) &&
                (uint32_t)active.end_col + pending_span_blanks == col) {
                ++pending_span_blanks;
            } else if (has_active) {
                int pr = span_vec_push(spans, &active);
                if (pr)
                    return pr;
                has_active = false;
                pending_span_blanks = 0;
            }
            previous = start_byte;
            ++col;
            continue;
        }

        uint32_t cell_len = b.len ? (uint32_t)b.len : 1u;
        logical = start_byte + cell_len;
        previous = start_byte;
        if (text) {
            uint32_t start, end;
            if (ckd_add(&start, text->length, blanks) || ckd_add(&end, start, cell_len))
                return -GB_EOVERFLOW;
            int r = gb_buffer_reserve(text, end);
            if (r)
                return r;
            if (blanks)
                memset(text->data + text->length, ' ', blanks);
            if (!b.len) {
                text->data[start] = ' ';
            } else if (result == GHOSTTY_OUT_OF_SPACE) {
                b.ptr = text->data + start;
                b.cap = end - start;
                if (ghostty_render_state_row_cells_get(
                        vt.cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_GRAPHEMES_UTF8, &b))
                    return -GB_EIO;
            } else {
                memcpy(text->data + start, small, b.len);
            }
            text->length = end;
        }
        if (spans) {
            if (has_active && same_span_style(&active, eff_fg, eff_bg, flags) &&
                (uint32_t)active.end_col + pending_span_blanks == col) {
                active.end_col = (uint16_t)(col + 1);
                active.length += pending_span_blanks + cell_len;
            } else {
                if (has_active) {
                    int pr = span_vec_push(spans, &active);
                    if (pr)
                        return pr;
                }
                active = (struct span){.start_col = (uint16_t)col,
                                       .end_col = (uint16_t)(col + 1),
                                       .rel_offset = (uint32_t)start_byte,
                                       .length = cell_len,
                                       .fg = eff_fg,
                                       .bg = eff_bg,
                                       .flags = flags};
                has_active = true;
            }
            pending_span_blanks = 0;
        }
        blanks = 0;
        ++col;
    }
    if (has_active) {
        int pr = span_vec_push(spans, &active);
        if (pr)
            return pr;
    }
    return col == vt.width ? 0 : -GB_EPROTO;
}
/* Only the native VT grid is authoritative. A failed refresh invalidates the
 * slot offsets. The next refresh reconstructs them before any consumer can
 * read partial data. Both packed text arenas share the frame's size bound. */
static int prepare_rows(uint32_t caret_row, GhosttyRenderStateDirty dirty_state)
{
    vt.spans_dirty |= !vt.cached;
    bool reuse = vt.cached && dirty_state != GHOSTTY_RENDER_STATE_DIRTY_FULL;
    vt.cached = false;
    vt.next.length = 0;
    vt.next_spans.length = 0;
    GhosttyRenderStateColors colors = GHOSTTY_INIT_SIZED(GhosttyRenderStateColors);
    GhosttyResult e =
        ghostty_render_state_get(vt.render, GHOSTTY_RENDER_STATE_DATA_COLORS, &colors);
    if (!e)
        e = ghostty_render_state_get(vt.render, GHOSTTY_RENDER_STATE_DATA_ROW_ITERATOR,
                                     &vt.iterator);
    if (e)
        return vt_error(e);
    uint32_t n = 0;
    while (ghostty_render_state_row_iterator_next(vt.iterator)) {
        GhosttyRenderStateRowId id;
        bool dirty;
        if (n >= vt.height ||
            ghostty_render_state_row_get(vt.iterator, GHOSTTY_RENDER_STATE_ROW_DATA_ID, &id) ||
            ghostty_render_state_row_get(vt.iterator, GHOSTTY_RENDER_STATE_ROW_DATA_DIRTY, &dirty))
            return -GB_EIO;
        struct row *row = &vt.row[n++];
        uint32_t offset = vt.next.length;
        uint32_t span_offset = vt.next_spans.length;
        int r = 0;
        if (!reuse || dirty || row->id.bits[0] != id.bits[0] || row->id.bits[1] != id.bits[1] ||
            (n - 1 == caret_row && vt.offset_row != caret_row)) {
            r = row_text(&vt.next, &vt.next_spans, n - 1 == caret_row, &colors);
            if (!r && !vt.spans_dirty)
                vt.spans_dirty =
                    row->length != vt.next.length - offset ||
                    row->span_count != vt.next_spans.length - span_offset ||
                    (row->length &&
                     memcmp(vt.text.data + row->offset, vt.next.data + offset, row->length)) ||
                    (row->span_count &&
                     memcmp(vt.spans.data + row->span_offset, vt.next_spans.data + span_offset,
                            (size_t)row->span_count * sizeof(struct span)));
        } else {
            if (row->length)
                r = gb_buffer_append(&vt.next, vt.text.data + row->offset, row->length);
            if (!r && row->span_count)
                r = span_vec_append(&vt.next_spans, vt.spans.data + row->span_offset,
                                    row->span_count);
        }
        if (r)
            return r;
        *row = (struct row){.id = id,
                            .offset = offset,
                            .length = vt.next.length - offset,
                            .span_offset = span_offset,
                            .span_count = vt.next_spans.length - span_offset};
    }
    struct gb_buffer former_text = vt.text;
    vt.text = vt.next;
    vt.next = former_text;
    struct span_vec former_spans = vt.spans;
    vt.spans = vt.next_spans;
    vt.next_spans = former_spans;
    vt.cached = true;
    vt.spans_dirty |= vt.count != n;
    vt.count = (uint16_t)n;
    vt.offset_row = caret_row;
    return 0;
}
static int write_spans(uint8_t *p, uint64_t now, uint64_t source, uint32_t spans_length)
{
    struct gb_model_writer writer;
    struct gb_write_column fields[14];
    int r = gb_model_write_begin_dense(&writer, p, spans_length, span_columns, fields, 14,
                                       vt.spans.length, vt.text.length, now, source);
    if (!r)
        r = gb_model_write_text_pool(&writer, (struct gb_bytes){vt.text.data, vt.text.length});
    uint32_t idx = 0;
    for (uint32_t row_idx = 0; row_idx < vt.count && !r; ++row_idx) {
        const struct row *row = &vt.row[row_idx];
        for (uint32_t j = 0; j < row->span_count && !r; ++j, ++idx) {
            const struct span *s = &vt.spans.data[row->span_offset + j];
            uint8_t fg_hex[7], bg_hex[7];
            format_hex_color(s->fg, fg_hex);
            format_hex_color(s->bg, bg_hex);
            r = gb_model_write_u64(&writer, idx, 0, row_idx);
            if (!r)
                r = gb_model_write_u64(&writer, idx, 1, s->start_col);
            if (!r)
                r = gb_model_write_u64(&writer, idx, 2, s->end_col);
            if (!r)
                r = gb_model_write_u64(&writer, idx, 3, s->rel_offset);
            if (!r)
                r = gb_model_write_text_at(&writer, idx, 4, row->offset + s->rel_offset, s->length);
            if (!r)
                r = gb_model_write_text(&writer, idx, 5, (struct gb_bytes){fg_hex, 7});
            if (!r)
                r = gb_model_write_text(&writer, idx, 6, (struct gb_bytes){bg_hex, 7});
            if (!r)
                r = gb_model_write_bool(&writer, idx, 7, (s->flags & SPAN_BOLD) != 0);
            if (!r)
                r = gb_model_write_bool(&writer, idx, 8, (s->flags & SPAN_ITALIC) != 0);
            if (!r)
                r = gb_model_write_bool(&writer, idx, 9, (s->flags & SPAN_UNDERLINE) != 0);
            if (!r)
                r = gb_model_write_bool(&writer, idx, 10, (s->flags & SPAN_DIM) != 0);
            if (!r)
                r = gb_model_write_bool(&writer, idx, 11, (s->flags & SPAN_INVERSE) != 0);
            if (!r)
                r = gb_model_write_bool(&writer, idx, 12, (s->flags & SPAN_SELECTED) != 0);
            if (!r)
                r = gb_model_write_bool(&writer, idx, 13, (s->flags & SPAN_HAS_BG) != 0);
        }
    }
    return r;
}
static int emit_clipboard_model(uint64_t now, uint64_t source, uint32_t clip_length)
{
    uint8_t *p;
    struct gb_model_writer writer;
    struct gb_write_column fields[3];
    int r = gb_module_model(GB_BYTES_LITERAL("clipboard"), clip_length, &p);
    if (!r)
        r = gb_model_write_begin(&writer, p, clip_length, clipboard_columns, fields, 3, 1,
                                 vt.clipboard.length, now, source);
    if (!r)
        r = gb_model_write_id(&writer, 0, 0);
    if (!r)
        r = gb_model_write_text(&writer, 0, 0,
                                (struct gb_bytes){vt.clipboard.length ? vt.clipboard.data : nullptr,
                                                  vt.clipboard.length});
    if (!r)
        r = gb_model_write_u64(&writer, 0, 1, vt.clipboard_revision);
    if (!r)
        r = gb_model_write_u64(&writer, 0, 2, vt.clipboard.length);
    return r;
}
static int write_console(uint8_t *p, uint64_t now, uint64_t source, uint32_t console_length,
                         GhosttyRenderStateCursor cursor, bool visible)
{
    struct gb_model_writer writer;
    struct gb_write_column fields[5];
    int r = gb_model_write_begin(&writer, p, console_length, columns, fields, 5, vt.count,
                                 vt.text.length, now, source);
    for (uint32_t i = 0; i < vt.count && !r; ++i) {
        struct row *row = &vt.row[i];
        r = gb_model_write_id(&writer, i, i);
        if (!r)
            r = gb_model_write_text(
                &writer, i, 0,
                (struct gb_bytes){row->length ? vt.text.data + row->offset : nullptr, row->length});
        if (!r)
            r = gb_model_write_u64(&writer, i, 1, row->id.bits[0]);
        if (!r)
            r = gb_model_write_u64(&writer, i, 2, row->id.bits[1]);
        if (!r && visible && cursor.viewport_y == i) {
            r = gb_model_write_u64(&writer, i, 3, cursor.viewport_x);
            if (r)
                return r;
            if (cursor.viewport_x >= vt.width)
                return -GB_EPROTO;
            r = gb_model_write_u64(&writer, i, 4, vt.caret_offsets[cursor.viewport_x]);
        }
    }
    return r;
}
/* A positive result preserves emitted fragments and requests another turn.
 * Only the last reply names the frozen tables, atomically advancing both. */
static int publish_transfer(uint32_t available)
{
    uint32_t remaining = vt.transfer.total - vt.transfer.sent;
    if (remaining) {
        uint32_t framing = GB_RECORD_HEADER + 8;
        if (available <= framing)
            return -GB_EAGAIN;
        uint32_t length = available - framing;
        if (length > remaining)
            length = remaining;
        int r =
            gb_module_model_part(vt.transfer.total, vt.transfer.sent,
                                 (struct gb_bytes){vt.transfer.data + vt.transfer.sent, length});
        if (r)
            return r;
        vt.transfer.sent += length;
        available -= framing + length;
        if (length < remaining)
            return 1;
    }
    uint32_t spans = vt.transfer.total - vt.transfer.console;
    uint32_t commit = TABLE_FRAMING + 8 + (spans ? SPANS_FRAMING + 8 : 0);
    if (available < commit)
        return remaining ? 1 : -GB_EAGAIN;
    int r = gb_module_model_publish(GB_BYTES_LITERAL("console"), 0, vt.transfer.console);
    if (!r && spans)
        r = gb_module_model_publish(GB_BYTES_LITERAL("console_spans"), vt.transfer.console, spans);
    if (r) {
        /* The caller discards this entire reply on error, including its part. */
        vt.transfer.sent -= remaining;
        return r;
    }
    free(vt.transfer.data);
    vt.transfer = (typeof(vt.transfer)){};
    return 1;
}
int gb_workspace_terminal_publish(uint64_t now, uint64_t source, uint32_t available)
{
    if (vt.reply_error) {
        int error = vt.reply_error;
        vt.reply_error = 0;
        return error;
    }
    if (vt.transfer.data)
        return publish_transfer(available);
    GhosttyResult e = ghostty_render_state_update(vt.render, vt.terminal);
    GhosttyRenderStateDirty dirty_state;
    if (!e)
        e = ghostty_render_state_get(vt.render, GHOSTTY_RENDER_STATE_DATA_DIRTY, &dirty_state);
    GhosttyRenderStateCursor cursor = GHOSTTY_INIT_SIZED(GhosttyRenderStateCursor);
    if (!e)
        e = ghostty_render_state_get(vt.render, GHOSTTY_RENDER_STATE_DATA_CURSOR, &cursor);
    if (e)
        return vt_error(e);
    bool visible = cursor.visible && cursor.viewport_has_value;
    bool screen_unchanged =
        vt.published && dirty_state == GHOSTTY_RENDER_STATE_DIRTY_FALSE &&
        visible == vt.cursor_visible &&
        (!visible || (cursor.viewport_x == vt.cursor_x && cursor.viewport_y == vt.cursor_y));
    if (screen_unchanged && !vt.clipboard_dirty)
        return 0;

    if (!screen_unchanged) {
        vt.published = false;
        if (!vt.cached || dirty_state != GHOSTTY_RENDER_STATE_DIRTY_FALSE) {
            int prepared = prepare_rows(visible ? cursor.viewport_y : UINT32_MAX, dirty_state);
            if (prepared)
                return prepared;
        } else if (visible && vt.offset_row != cursor.viewport_y) {
            if (ghostty_render_state_get(vt.render, GHOSTTY_RENDER_STATE_DATA_ROW_ITERATOR,
                                         &vt.iterator))
                return -GB_EIO;
            for (uint32_t i = 0; i <= cursor.viewport_y; ++i)
                if (!ghostty_render_state_row_iterator_next(vt.iterator))
                    return -GB_EIO;
            int prepared = row_text(nullptr, nullptr, true, nullptr);
            if (prepared)
                return prepared;
            vt.offset_row = cursor.viewport_y;
        }
    }

    uint64_t total_needed = 0;
    uint32_t console_length = 0, spans_length = 0, clip_length = 0;
    bool emit_spans = false, emit_clip = vt.clipboard_dirty;

    if (!screen_unchanged) {
        int r = gb_model_size(columns, 5, vt.count, vt.text.length, &console_length);
        if (r)
            return r;
        total_needed = (uint64_t)console_length + TABLE_FRAMING;

        if (vt.spans_dirty) {
            r = gb_model_dense_size(span_columns, 14, vt.spans.length, vt.text.length,
                                    &spans_length);
            if (r)
                return r;
            total_needed += (uint64_t)spans_length + SPANS_FRAMING;

            emit_spans = true;
        }
    }

    if (total_needed > vt.frame_budget) {
        uint32_t total;
        if (ckd_add(&total, console_length, spans_length))
            return -GB_EOVERFLOW;
        uint8_t *data = malloc(total);
        if (!data)
            return -GB_ENOMEM;
        int r = write_console(data, now, source, console_length, cursor, visible);
        if (!r && emit_spans)
            r = write_spans(data + console_length, now, source, spans_length);
        if (!r)
            r = vt_error(ghostty_render_state_clean(vt.render));
        if (r) {
            free(data);
            return r;
        }
        vt.transfer = (typeof(vt.transfer)){data, console_length, total, 0};
        vt.published = true;
        vt.spans_dirty = false;
        vt.cursor_visible = visible;
        vt.cursor_x = cursor.viewport_x;
        vt.cursor_y = cursor.viewport_y;
        return publish_transfer(available);
    }

    if (emit_clip) {
        int r = gb_model_size(clipboard_columns, 3, 1, vt.clipboard.length, &clip_length);
        if (r || (uint64_t)clip_length + CLIPBOARD_FRAMING > vt.frame_budget)
            return r ? r : -GB_EMSGSIZE;
        if (total_needed + clip_length + CLIPBOARD_FRAMING <= vt.frame_budget) {
            total_needed += (uint64_t)clip_length + CLIPBOARD_FRAMING;
        } else if (!screen_unchanged) {
            /* Emit screen now and clipboard on the immediate next priority turn. */
            emit_clip = false;
        } else {
            return -GB_EMSGSIZE;
        }
    }

    if (total_needed > available)
        return -GB_EAGAIN;

    int r = 0;
    if (!screen_unchanged) {
        uint8_t *p;
        r = gb_module_model(GB_BYTES_LITERAL("console"), console_length, &p);
        if (!r)
            r = write_console(p, now, source, console_length, cursor, visible);
        if (!r && emit_spans) {
            r = gb_module_model(GB_BYTES_LITERAL("console_spans"), spans_length, &p);
            if (!r)
                r = write_spans(p, now, source, spans_length);
        }
        if (!r)
            r = vt_error(ghostty_render_state_clean(vt.render));
    }
    if (!r && emit_clip)
        r = emit_clipboard_model(now, source, clip_length);
    if (!r) {
        if (!screen_unchanged) {
            vt.published = true;
            vt.spans_dirty = false;
            vt.cursor_visible = visible;
            if (visible) {
                vt.cursor_x = cursor.viewport_x;
                vt.cursor_y = cursor.viewport_y;
            }
        }
        if (emit_clip)
            vt.clipboard_dirty = false;
        if (vt.clipboard_dirty)
            return 1;
    }
    return r;
}
