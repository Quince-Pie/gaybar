#include "output.h"
#include <errno.h>
#include <math.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

static int coordinate(double value, int32_t *out)
{
    if (!isfinite(value) || value <= (double)INT32_MIN - 0.5 || value >= (double)INT32_MAX + 0.5)
        return -ERANGE;
    *out = (int32_t)(value + (value < 0 ? -0.5 : 0.5));
    return 0;
}
int gb_output_surface_config(const struct gb_output_effective *e, struct gb_surface_config *out)
{
    if (!e || !out)
        return -EINVAL;
    if (e->color_policy > GB_COLOR_AUTO)
        return -EINVAL;
    if (e->scale && !gb_scale_canonical(e->scale))
        return -EINVAL;
    if (e->ui_scale && !gb_scale_canonical(e->ui_scale))
        return -EINVAL;
    if (e->keyboard > 2 || e->exclusive_edge > 4 || e->exclusive_mode > 3 ||
        e->input_region > GB_INPUT_REGION_INTERACTIVE ||
        e->glass_backdrop > GB_GLASS_BACKDROP_COMPOSITOR ||
        e->popup_backdrop > GB_POPUP_BACKDROP_LIVE)
        return -EINVAL;
    bool horizontal = e->edge == GB_EDGE_TOP || e->edge == GB_EDGE_BOTTOM;
    uint8_t excl_mode = e->exclusive_mode == 3 ? (horizontal ? 1u : 2u) : e->exclusive_mode;
    double width = e->present & GB_OUTPUT_WIDTH ? e->width : horizontal ? 0 : 32;
    double height = e->present & GB_OUTPUT_HEIGHT ? e->height : horizontal ? 32 : 0;
    int32_t w, h;
    int r = coordinate(width, &w);
    if (!r)
        r = coordinate(height, &h);
    if (r)
        return r;
    if (w < 0 || h < 0 || (width > 0 && !w) || (height > 0 && !h))
        return -EINVAL;
    struct gb_surface_config c = {.width = (uint32_t)w,
                                  .raster_scale = e->scale,
                                  .ui_scale = e->ui_scale,
                                  .auto_ui_scale = e->ui_scale == 0,
                                  .height = (uint32_t)h,
                                  .preferred_width = w ? (uint32_t)w : 800,
                                  .preferred_height = h ? (uint32_t)h : 800,
                                  .layer = e->layer,
                                  .keyboard_mode = e->keyboard,
                                  .auto_exclusive_mode = excl_mode,
                                  .input_region_mode = e->input_region,
                                  .edge = e->edge,
                                  .autohide = e->autohide_enabled,
                                  .reveal_ns = e->reveal_ns,
                                  .hide_ns = e->hide_ns,
                                  .namespace = "gaybar"};
    const struct gb_decl_view *view = e->owner ? gb_declarations_view(e->owner, e->view) : nullptr;
    c.accepts_input =
        e->input_region == GB_INPUT_REGION_NONE ? false
        : e->input_region != GB_INPUT_REGION_AUTO
            ? true
            : (e->autohide_enabled || e->glass_interactive || (view && view->interactive));
    c.color_policy = e->color_policy;
    c.native_face = e->glass.kind != 0;
    c.interactive_face = e->glass_interactive && !gb_material_controls(e->glass_elements);
    c.requires_cursor =
        e->autohide_enabled || (e->glass_interactive && c.accepts_input) ||
        (view && (view->pointer_actions & (GB_VIEW_POINTER_ACTIONS | GB_VIEW_CURSOR_HINTS)));
    c.screen_hints = view && (view->pointer_actions & GB_VIEW_SCREEN_HINTS);
    c.activation_tokens = view && (view->pointer_actions & GB_VIEW_ACTIVATION);
    c.popup_actions = view && (view->pointer_actions & GB_VIEW_POPUP_ACTIONS);
    c.text_input = view && view->text_input && e->keyboard;
    static constexpr uint32_t edges[] = {1, 8, 2, 4};
    if (e->edge > GB_EDGE_LEFT)
        return -EINVAL;
    c.anchors = edges[e->edge] | (!w ? 12u : 0u) | (!h ? 3u : 0u);
    if (e->exclusive_edge) {
        c.exclusive_edge = edges[e->exclusive_edge - 1];
        if (!(c.anchors & c.exclusive_edge))
            return -EINVAL;
    }
    double exclusive = excl_mode == 1 ? h : excl_mode == 2 ? w : e->exclusive_zone;
    r = coordinate(exclusive, &c.exclusive_zone);
    int32_t *margins[] = {&c.margin_top, &c.margin_right, &c.margin_bottom, &c.margin_left};
    for (unsigned i = 0; !r && i < 4; ++i)
        r = coordinate(e->margin[i], margins[i]);
    if (r)
        return r;
    *out = c;
    return 0;
}
enum gb_output_change gb_output_compare(const struct gb_output_effective *a,
                                        const struct gb_output_effective *b)
{
    if (a->owner != b->owner || a->view != b->view || a->ui_scale != b->ui_scale ||
        ((a->present ^ b->present) &
         ~(uint32_t)(GB_OUTPUT_SCALE | GB_OUTPUT_UI_SCALE | GB_OUTPUT_RENDER_NODE |
                     GB_OUTPUT_SAMPLE_NODE | GB_OUTPUT_CONFIGURE_TIMEOUT | GB_OUTPUT_MIGRATION)) ||
        a->glass.kind != b->glass.kind || a->glass.radius != b->glass.radius ||
        a->glass.tint_amount != b->glass.tint_amount ||
        a->glass_interactive != b->glass_interactive || a->popup_backdrop != b->popup_backdrop ||
        a->glass_elements.length != b->glass_elements.length ||
        (a->glass_elements.length &&
         memcmp(a->glass_elements.data, b->glass_elements.data, a->glass_elements.length)) ||
        a->glass_backdrop != b->glass_backdrop || a->width != b->width || a->height != b->height ||
        a->exclusive_zone != b->exclusive_zone || a->reveal_ns != b->reveal_ns ||
        a->hide_ns != b->hide_ns || a->edge != b->edge || a->layer != b->layer ||
        a->keyboard != b->keyboard || a->exclusive_mode != b->exclusive_mode ||
        a->color_policy != b->color_policy || a->exclusive_edge != b->exclusive_edge ||
        a->input_region != b->input_region || a->visible != b->visible ||
        a->autohide_enabled != b->autohide_enabled || a->style_count != b->style_count)
        return GB_OUTPUT_RECREATE;
    for (unsigned i = 0; i < 4; ++i)
        if (a->margin[i] != b->margin[i])
            return GB_OUTPUT_RECREATE;
    for (uint32_t i = 0; i < a->style_count; ++i)
        if (a->styles[i].source != b->styles[i].source || a->styles[i].rule != b->styles[i].rule)
            return GB_OUTPUT_RECREATE;
    for (unsigned k = 0; k < 2; ++k)
        if (a->node_paths[k].length != b->node_paths[k].length ||
            (a->node_paths[k].length &&
             memcmp(a->node_paths[k].data, b->node_paths[k].data, a->node_paths[k].length)))
            return GB_OUTPUT_UPDATE;
    if (a->migration_mode != b->migration_mode ||
        a->migration_target.length != b->migration_target.length ||
        (a->migration_target.length &&
         memcmp(a->migration_target.data, b->migration_target.data, a->migration_target.length)))
        return GB_OUTPUT_UPDATE;
    return a->scale == b->scale ? GB_OUTPUT_UNCHANGED : GB_OUTPUT_UPDATE;
}

int gb_output_bar_order(const void *left, const void *right)
{
    const struct gb_bytes *a = left, *b = right;
    uint32_t n = a->length < b->length ? a->length : b->length;
    int r = n ? memcmp(a->data, b->data, n) : 0;
    return r ? r : (a->length > b->length) - (a->length < b->length);
}
int gb_output_bars(const struct gb_declarations *d, const char *filter, struct gb_bytes **out,
                   uint32_t *total)
{
    if (!d || !out || !total)
        return -EINVAL;
    uint32_t n = gb_declarations_output_count(d), used = 0;
    size_t bytes;
    if (ckd_mul(&bytes, n, sizeof(struct gb_bytes)))
        return -EOVERFLOW;
    struct gb_bytes *names = n ? malloc(bytes) : nullptr;
    if (n && !names)
        return -ENOMEM;
    for (uint32_t i = 0; i < n; ++i)
        names[i] = gb_declarations_output_bar(d, i);
    if (n)
        qsort(names, n, sizeof(*names), gb_output_bar_order);
    size_t length = filter ? strlen(filter) : 0;
    for (uint32_t i = 0; i < n; ++i) {
        struct gb_bytes b = names[i];
        if (filter && (length != b.length || memcmp(filter, b.data, b.length)))
            continue;
        if (!used || gb_output_bar_order(&b, names + used - 1))
            names[used++] = b;
    }
    if (!used && (n || filter || !gb_declarations_wallpaper(d).length)) {
        free(names);
        return -ENOENT;
    }
    *out = names;
    *total = used;
    return 0;
}
