#include "layout_input.h"
#include <errno.h>

static uint64_t index_at(const struct gb_layout_input *in, const void *p, uint64_t at)
{
    return in->wide ? ((const uint64_t *)p)[at] : ((const uint32_t *)p)[at];
}
int gb_layout_input_node(const struct gb_layout_input *in, uint64_t index,
                         struct gb_layout_node *out)
{
    if (!in || !out || index >= in->count || !in->style)
        return -EINVAL;
    const struct gb_box_style *style = in->style(in->owner, index_at(in, in->profiles, index));
    if (!style)
        return -EPROTO;
    *out = (struct gb_layout_node){
        .source = index_at(in, in->sources, index),
        .parent = index ? index - index_at(in, in->parents, index) : UINT64_MAX,
        .children = in->implicit
                        ? index_at(in, in->offsets, index)
                        : index_at(in, in->offsets, index + 1) - index_at(in, in->offsets, index),
        .style = style,
        .kind = (enum gb_view_kind)(in->kinds[index] & GB_LAYOUT_KIND_MASK),
        .direct = (in->kinds[index] & GB_LAYOUT_DIRECT_CHILDREN) != 0};
    return 0;
}
void gb_layout_input_children(const struct gb_layout_input *in, uint64_t index,
                              const struct gb_layout_node *node, struct gb_layout_children *out)
{
    if (node->direct)
        *out = (struct gb_layout_children){index + 1, index + 1 + node->children, true};
    else if (in->implicit)
        *out = (struct gb_layout_children){index + 1, index + index_at(in, in->children, index),
                                           false};
    else
        *out = (struct gb_layout_children){index_at(in, in->offsets, index),
                                           index_at(in, in->offsets, index + 1), false};
}
uint64_t gb_layout_input_next(const struct gb_layout_input *in, struct gb_layout_children *cursor)
{
    if (cursor->at >= cursor->end)
        return UINT64_MAX;
    if (cursor->direct)
        return cursor->at++;
    if (in->implicit) {
        uint64_t child = cursor->at;
        cursor->at += index_at(in, in->children, child);
        return child;
    }
    return index_at(in, in->children, cursor->at++);
}
