#include "kdl.h"
#include "kdl_reader.h"
#include "protocol/configuration_private.h"
#include <errno.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Direct members of open nodes share a stack. At reduction, append the completed
 * siblings in final local order and rewind that stack. The wire allocation itself
 * supplies the breadth-first queue, reusing the first word of still-unwritten slots. */
enum group : uint8_t {
    FIELD,
    ALIASES,
    PROVIDERS,
    VIEWS,
    OUTPUTS,
    CHILDREN,
    WALL_OUTPUTS,
    WALL_IMAGES
};
enum entry_kind : uint8_t { PROPERTY, MEMBER, ITEM };
enum scalar_issue : uint8_t { VALID, BIG_INTEGER, DATE_TYPE, DATE_VALUE, BAD_ANNOTATION };
struct item {
    struct gb_config_value v;
    enum group group;
    enum entry_kind kind;
    enum scalar_issue issue;
};
struct frame {
    struct gb_bytes name, annotation;
    uint32_t start, base, args;
    enum group group;
    bool view, view_children, named;
};
struct builder {
    struct gb_kdl_memory memory;
    struct gb_schema_error *error;
    struct gb_config_image *out;
    struct frame *frames;
    struct item *stack;
    struct gb_config_value *records;
    uint32_t depth, stack_n, record_n, frames_cap, stack_cap, records_cap;
    uint64_t key_bytes, text_bytes;
};
static bool equal(struct gb_bytes v, const char *s)
{
    size_t n = strlen(s);
    return v.length == n && (!n || !memcmp(v.data, s, n));
}
static int fail(struct builder *b, int code, uint32_t start, uint32_t end, const char *message)
{
    *b->error = (struct gb_schema_error){.error = code, .start = start, .end = end};
    snprintf(b->error->message, sizeof(b->error->message), "%s", message);
    return code;
}
static int push(struct builder *b, struct item v)
{
    if (b->stack_n == UINT32_MAX)
        return -EOVERFLOW;
    int r = gb_kdl_grow(&b->memory, (void **)&b->stack, &b->stack_cap, b->stack_n + 1, sizeof(v));
    if (!r)
        b->stack[b->stack_n++] = v;
    return r;
}
static int keys(struct gb_bytes a, struct gb_bytes b)
{
    uint32_t n = a.length < b.length ? a.length : b.length;
    int c = n ? memcmp(a.data, b.data, n) : 0;
    return c ? c : (a.length > b.length) - (a.length < b.length);
}
static int compare_key(const struct item *x, const struct item *y)
{
    int c = keys(x->v.key, y->v.key);
    if (c)
        return c;
    return (x->v.start > y->v.start) - (x->v.start < y->v.start);
}
static int compare_group(const struct item *x, const struct item *y)
{
    if (x->group != y->group)
        return (int)x->group - (int)y->group;
    return (x->v.start > y->v.start) - (x->v.start < y->v.start);
}
typedef int (*item_compare)(const struct item *, const struct item *);

/* libc qsort can allocate an uncharged merge buffer. Use an in-place heap
 * for wide unsorted tables. Most siblings arrive in order or fit in one
 * short insertion sort. The source offset breaks ties without stability. */
static void sift(struct item *a, uint32_t pos, uint32_t n, struct item v, item_compare cmp)
{
    while (pos < n / 2) {
        uint32_t child = pos * 2 + 1;
        if (child + 1 < n && cmp(a + child, a + child + 1) < 0)
            ++child;
        if (cmp(&v, a + child) >= 0)
            break;
        a[pos] = a[child];
        pos = child;
    }
    a[pos] = v;
}
static void sort_items(struct item *a, uint32_t n, item_compare cmp)
{
    uint32_t i = 1;
    while (i < n && cmp(a + i - 1, a + i) <= 0)
        ++i;
    if (i >= n)
        return;
    if (n <= 16) {
        for (; i < n; ++i) {
            struct item v = a[i];
            uint32_t j = i;
            while (j && cmp(a + j - 1, &v) > 0) {
                a[j] = a[j - 1];
                --j;
            }
            a[j] = v;
        }
        return;
    }
    for (i = n / 2; i; --i)
        sift(a, i - 1, n, a[i - 1], cmp);
    while (--n) {
        struct item last = a[n];
        a[n] = a[0];
        sift(a, 0, n, last, cmp);
    }
}
static int scalar_problem(struct builder *b, enum scalar_issue issue,
                          const struct gb_config_value *v)
{
    static const char *const messages[] = {nullptr,
                                           "integer exceeds signed or unsigned 64-bit storage",
                                           "date or time requires a string", "invalid date or time",
                                           "unsupported or incompatible value annotation"};
    return fail(b, issue == BIG_INTEGER ? -ERANGE : -EINVAL, v->start, v->end, messages[issue]);
}
static int reduce(struct builder *b, struct gb_config_value *v, struct item *items, uint32_t n,
                  bool array)
{
    uint32_t count;
    if (ckd_add(&count, b->record_n, n))
        return -EOVERFLOW;
    int r =
        gb_kdl_grow(&b->memory, (void **)&b->records, &b->records_cap, count, sizeof(*b->records));
    if (r < 0)
        return r;
    v->kind = array ? GB_CONFIG_ARRAY : GB_CONFIG_TABLE;
    v->children.first = b->record_n;
    if (!array && n > 1)
        sort_items(items, n, compare_key);
    for (uint32_t i = 0; i < n; ++i) {
        if (!array && i + 1 < n && !keys(items[i].v.key, items[i + 1].v.key)) {
            if (items[i].kind == PROPERTY && items[i + 1].kind == PROPERTY)
                continue;
            return fail(b, -EINVAL, items[i + 1].v.start, items[i + 1].v.end,
                        "duplicate configuration field");
        }
        if (items[i].issue)
            return scalar_problem(b, items[i].issue, &items[i].v);
        struct gb_config_value cell = items[i].v;
        if (array)
            cell.key = (struct gb_bytes){};
        b->key_bytes += cell.key.length;
        if (gb_config_textual(cell.kind))
            b->text_bytes += cell.text.length;
        b->records[b->record_n++] = cell;
    }
    v->children.count = b->record_n - v->children.first;
    return 0;
}
static struct gb_bytes group_name(enum group group)
{
    static const struct gb_bytes names[] = {{},
                                            GB_BYTES_INITIALIZER("aliases"),
                                            GB_BYTES_INITIALIZER("providers"),
                                            GB_BYTES_INITIALIZER("views"),
                                            GB_BYTES_INITIALIZER("outputs"),
                                            GB_BYTES_INITIALIZER("children"),
                                            GB_BYTES_INITIALIZER("outputs"),
                                            GB_BYTES_INITIALIZER("images")};
    return names[group];
}
static int groups(struct builder *b, uint32_t base, uint32_t *count)
{
    struct item *items = b->stack + base;
    uint32_t n = *count, out = 0;
    sort_items(items, n, compare_group);
    while (out < n && items[out].group == FIELD)
        ++out;
    for (uint32_t i = out; i < n;) {
        enum group g = items[i].group;
        uint32_t first = i++;
        while (i < n && items[i].group == g)
            ++i;
        struct item v = {
            .v = {.start = items[first].v.start, .end = items[i - 1].v.end, .key = group_name(g)},
            .kind = MEMBER};
        int r = reduce(b, &v.v, items + first, i - first,
                       g == OUTPUTS || g == CHILDREN || g == WALL_IMAGES);
        if (r < 0)
            return r;
        items[out++] = v;
    }
    *count = out;
    return 0;
}
static bool view_tag(struct gb_bytes name, bool *layout)
{
    static const char *const layouts[] = {"row",    "column", "grid",    "overlay",
                                          "scroll", "popup",  "triband", "fits"};
    for (size_t i = 0; i < sizeof(layouts) / sizeof(*layouts); ++i)
        if (equal(name, layouts[i])) {
            *layout = true;
            return true;
        }
    *layout = false;
    return equal(name, "use") || equal(name, "text") || equal(name, "image") ||
           equal(name, "repeat") || equal(name, "provider");
}
static int begin(struct builder *b, const struct gb_kdl_entry *e)
{
    struct frame *parent = &b->frames[b->depth - 1];
    struct frame f = {
        .name = e->name, .annotation = e->annotation, .start = e->value.start, .base = b->stack_n};
    struct gb_bytes tag = e->name;
    bool layout = false, child = false;
    if (b->depth == 1) {
        if (equal(tag, "alias"))
            f.group = ALIASES;
        else if (equal(tag, "view"))
            f.group = VIEWS;
        else if (equal(tag, "provider"))
            f.group = PROVIDERS;
        else if (equal(tag, "output"))
            f.group = OUTPUTS;
        f.named = f.group == VIEWS || f.group == PROVIDERS || f.group == ALIASES;
        f.view = f.group == VIEWS;
    } else if (b->depth == 2 && equal(parent->name, "wallpaper") && equal(tag, "output")) {
        f.group = WALL_OUTPUTS;
        f.named = true;
    } else if (parent->group == WALL_OUTPUTS && equal(tag, "image")) {
        f.group = WALL_IMAGES;
    } else if (parent->view_children && view_tag(tag, &layout)) {
        child = true;
        f.group = CHILDREN;
        f.view = true;
        f.view_children = layout || equal(tag, "repeat");
    }
    if (f.annotation.data && !equal(f.annotation, "array") && !equal(f.annotation, "object"))
        return fail(b, -EINVAL, e->value.start, e->value.end,
                    "unknown configuration node annotation");
    if (b->depth == UINT32_MAX)
        return -EOVERFLOW;
    int r = gb_kdl_grow(&b->memory, (void **)&b->frames, &b->frames_cap, b->depth + 1, sizeof(f));
    if (r < 0)
        return r;
    b->frames[b->depth++] = f;
    if (child && !equal(tag, "use")) {
        struct gb_config_value v = e->value;
        v.key = layout ? GB_BYTES_LITERAL("layout") : GB_BYTES_LITERAL("type");
        return push(b, (struct item){.v = v, .kind = MEMBER});
    }
    return 0;
}
static int scalar(struct builder *b, struct frame *f, enum gb_kdl_event event,
                  const struct gb_kdl_entry *e)
{
    struct gb_config_value v = e->value;
    enum scalar_issue issue = e->big_integer ? BIG_INTEGER : VALID;
    if (!issue && e->annotation.data) {
        if (equal(e->annotation, "date") || equal(e->annotation, "time") ||
            equal(e->annotation, "date-time")) {
            if (v.kind != GB_CONFIG_STRING)
                issue = DATE_TYPE;
            else {
                if (equal(e->annotation, "date"))
                    v.kind = GB_CONFIG_DATE;
                else if (equal(e->annotation, "time"))
                    v.kind = GB_CONFIG_TIME;
                else {
                    v.kind = GB_CONFIG_DATETIME;
                    for (uint32_t i = 10; i < v.text.length; ++i)
                        if (strchr("Zz+-", v.text.data[i]))
                            v.kind = GB_CONFIG_OFFSET_DATETIME;
                }
                if (!gb_config_date_valid(v.kind, v.text))
                    issue = DATE_VALUE;
            }
        } else if (equal(e->annotation, "u64") &&
                   (v.kind == GB_CONFIG_U64 || (v.kind == GB_CONFIG_I64 && v.bits <= INT64_MAX)))
            v.kind = GB_CONFIG_U64;
        else if (!(equal(e->annotation, "i64") && v.kind == GB_CONFIG_I64) &&
                 !(equal(e->annotation, "f64") && v.kind == GB_CONFIG_F64))
            issue = BAD_ANNOTATION;
    }
    if (event == GB_KDL_ARG) {
        if (issue)
            return scalar_problem(b, issue, &v);
        if (f->named && !f->args) {
            if (v.kind != GB_CONFIG_STRING || !v.text.length)
                return fail(b, -EINVAL, v.start, v.end,
                            "declaration requires a nonempty string name");
            f->name = v.text;
            ++f->args;
            return 0;
        }
        if (f->group == WALL_IMAGES && !f->args) {
            v.key = GB_BYTES_LITERAL("path");
            ++f->args;
            return push(b, (struct item){.v = v, .kind = MEMBER});
        }
        if (f->group == CHILDREN && !f->args &&
            (equal(f->name, "text") || equal(f->name, "use") || equal(f->name, "provider"))) {
            v.key = f->name;
            ++f->args;
            return push(b, (struct item){.v = v, .kind = MEMBER});
        }
        if (f->group != FIELD && !(f->group == ALIASES && f->args == 1))
            return fail(b, -EINVAL, v.start, v.end, "unexpected positional argument");
        ++f->args;
        return push(b, (struct item){.v = v, .kind = ITEM});
    }
    v.key = e->name;
    if (f->view && equal(v.key, "layout"))
        f->view_children = true;
    if (f->view && equal(v.key, "type"))
        f->view_children = v.kind == GB_CONFIG_STRING && equal(v.text, "repeat");
    return push(b, (struct item){.v = v, .kind = PROPERTY, .issue = issue});
}
static int finish(struct builder *b, uint32_t end, bool root)
{
    struct frame f = b->frames[--b->depth];
    uint32_t n = b->stack_n - f.base;
    struct gb_config_value v = {.key = f.name, .start = f.start, .end = end};
    if (f.named && !f.args)
        return fail(b, -EINVAL, v.start, end, "missing declaration name");
    bool grouped = false;
    for (uint32_t i = f.base; i < b->stack_n && !grouped; ++i)
        grouped = b->stack[i].group != FIELD;
    int r = 0;
    if (grouped && (r = groups(b, f.base, &n)) < 0)
        return r;
    struct item *items = n ? b->stack + f.base : nullptr;
    bool explicit_array = equal(f.annotation, "array");
    bool object = root || f.group != FIELD || equal(f.annotation, "object");
    if (((f.group == FIELD && !object) || f.group == ALIASES) && !explicit_array && n == 1 &&
        items[0].kind == ITEM) {
        v = items[0].v;
        v.key = f.name;
        v.start = f.start;
    } else {
        bool list = explicit_array;
        if (!object && n &&
            (items[0].kind == ITEM || (items[0].kind == MEMBER && equal(items[0].v.key, "-"))))
            list = true;
        for (uint32_t i = 0; i < n; ++i) {
            bool item = items[i].kind == ITEM ||
                        (items[i].kind == MEMBER && equal(items[i].v.key, "-") && !object);
            if (item != list)
                return fail(b, -EINVAL, items[i].v.start, items[i].v.end,
                            "cannot mix list items and named fields");
        }
        if ((r = reduce(b, &v, items, n, list)) < 0)
            return r;
    }
    b->stack_n = f.base;
    return push(b, (struct item){.v = v, .group = f.group, .kind = MEMBER});
}
static int publish(struct builder *b)
{
    uint32_t count;
    if (ckd_add(&count, b->record_n, 1))
        return -EOVERFLOW;
    uint64_t length =
        GB_CONFIG_HEADER + (uint64_t)count * GB_CONFIG_NODE + b->key_bytes + b->text_bytes;
    if (length > UINT32_MAX)
        return -EOVERFLOW;
    uint8_t *out = nullptr;
    int r = gb_kdl_resize(&b->memory, (void **)&out, 0, (size_t)length);
    if (r < 0)
        return r;
    gb_config_header_write(out, count, (uint32_t)b->key_bytes, (uint32_t)b->text_bytes,
                           b->stack[0].v.end);
    uint8_t *nodes = out + GB_CONFIG_HEADER, *keys = nodes + (size_t)count * GB_CONFIG_NODE,
            *texts = keys + b->key_bytes;
    uint32_t next = 1, ko = 0, to = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint8_t *slot = nodes + (size_t)i * GB_CONFIG_NODE;
        struct gb_config_value v = i ? b->records[gb_get_u32(slot)] : b->stack[0].v;
        if (gb_config_container(v.kind)) {
            uint32_t first = v.children.first;
            v.children.first = next;
            for (uint32_t j = 0; j < v.children.count; ++j, ++next)
                gb_put_u32(nodes + (size_t)next * GB_CONFIG_NODE, first + j);
        }
        gb_config_node_write(slot, &v, ko, to);
        if (v.key.length) {
            memcpy(keys + ko, v.key.data, v.key.length);
            ko += v.key.length;
        }
        if (gb_config_textual(v.kind) && v.text.length) {
            memcpy(texts + to, v.text.data, v.text.length);
            to += v.text.length;
        }
    }
    *b->out = (struct gb_config_image){out, (uint32_t)length};
    return 0;
}
static int consume(void *context, enum gb_kdl_event event, const struct gb_kdl_entry *e)
{
    struct builder *b = context;
    struct frame *f = &b->frames[b->depth - 1];
    switch (event) {
    case GB_KDL_NODE:
        return begin(b, e);
    case GB_KDL_ARG:
    case GB_KDL_PROP:
        return scalar(b, f, event, e);
    case GB_KDL_CHILDREN:
        return 0;
    case GB_KDL_END:
        return finish(b, e->value.start, false);
    case GB_KDL_EOF: {
        int r = finish(b, e->value.start, true);
        return r < 0 ? r : publish(b);
    }
    }
    unreachable();
}
int gb_kdl_config(struct gb_bytes source, size_t budget, struct gb_config_image *out,
                  struct gb_schema_error *error)
{
    if (!out || out->data || out->length || !error || (source.length && !source.data))
        return -EINVAL;
    *error = (struct gb_schema_error){};
    struct builder b = {.memory = {.limit = budget}, .error = error, .out = out};
    int r = gb_kdl_grow(&b.memory, (void **)&b.frames, &b.frames_cap, 1, sizeof(*b.frames));
    if (!r) {
        b.frames[b.depth++] = (struct frame){};
        r = gb_kdl_read(source, &b.memory, consume, &b, error);
    } else
        fail(&b, r, 0, 0, "unable to allocate KDL reader");
    free_sized(b.frames, b.frames_cap * sizeof(*b.frames));
    free_sized(b.stack, b.stack_cap * sizeof(*b.stack));
    free_sized(b.records, b.records_cap * sizeof(*b.records));
    return r;
}
