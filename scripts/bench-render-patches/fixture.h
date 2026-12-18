#include "memory.h"
#define gb_scene_image_pixels fixture_pixels
#define gb_scene_image_provider fixture_provider
#define gb_scene_image_provider_id fixture_provider_id
#define gb_scene_image_followers fixture_followers
#define gb_geometry_attach_box_follower fixture_attach_box
#define gb_geometry_set_box_follower fixture_set_box
#define gb_scene_image_acquire fixture_image_acquire
#define gb_scene_image_release fixture_image_release
#define gb_scene_image_marquee_nodes fixture_image_marquee_nodes
#define gb_scene_image_revision fixture_image_revision
#define gb_scene_image_layout fixture_image_layout
#define gb_scene_image_text fixture_image_text
#define gb_scene_image_background fixture_image_background
#define gb_scene_image_visual fixture_image_visual
#ifndef GSP_SERVICE_FILE
#define GSP_SERVICE_FILE "render/service.c"
#endif
#include GSP_SERVICE_FILE
#include <assert.h>
#include <stdio.h>
#include <sys/resource.h>
struct gb_scene_image {
    struct gb_layout_input input;
    struct gb_box_style box;
    struct gb_text_run base_text;
    struct gb_visual_style base_style;
    uint64_t references;
};
static const struct gb_box_style *fixture_style(const void *p, uint64_t ignored)
{
    (void)ignored;
    return &((const struct gb_scene_image *)p)->box;
}
void gb_scene_image_acquire(struct gb_scene_image *p)
{
    assert(p);
    p->references++;
}
void gb_scene_image_release(struct gb_scene_image *p)
{
    assert(p->references);
    p->references--;
}
uint64_t gb_scene_image_revision(const struct gb_scene_image *p)
{
    return 1;
}
uint64_t gb_scene_image_marquee_nodes(const struct gb_scene_image *p)
{
    return 0;
}
const struct gb_layout_input *gb_scene_image_layout(const struct gb_scene_image *p)
{
    return &p->input;
}
const struct gb_text_run *gb_scene_image_text(const struct gb_scene_image *p, uint64_t n)
{
    return n < p->input.count ? &p->base_text : NULL;
}
uint32_t gb_scene_image_background(const struct gb_scene_image *p, uint64_t n)
{
    return 0x1234321;
}
const struct gb_visual_style *gb_scene_image_visual(const struct gb_scene_image *p, uint64_t n)
{
    return &p->base_style;
}
bool gb_renderer_reclaim_pixels(struct gb_renderer *r)
{
    return false;
}
static void init_fixture(struct gb_scene_image *img, struct scene *scene,
                         struct gb_render_service *service, uint32_t nodes)
{
    uint8_t *kinds = malloc(nodes);
    uint32_t *plane = calloc(nodes + 1, 4);
    assert(kinds && plane);
    memset(kinds, GB_VIEW_TEXT, nodes);
    for (uint32_t n = 0; n < nodes; n++)
        plane[n] = n;
    img->box.overflow = GB_BOX_SCROLL;
    img->base_style = gb_visual_style_default();
    img->base_text = (struct gb_text_run){.text = GB_BYTES_LITERAL("base"), .identity = 1};
    img->input = (struct gb_layout_input){.count = nodes,
                                          .kinds = kinds,
                                          .sources = plane,
                                          .parents = plane,
                                          .offsets = plane,
                                          .profiles = plane,
                                          .style = fixture_style,
                                          .owner = img};
    *service = (struct gb_render_service){
        .scene_limit = SIZE_MAX, .work_limit = SIZE_MAX, .has_clock = true, .now_ns = 1};
    scene->identity = 1;
    scene->admitted = 1;
    scene->active.image = img;
    scene->active.owner = scene;
}
static void free_fixture(struct gb_scene_image *img, struct scene *scene,
                         struct gb_render_service *service)
{
    patch_state_release(scene->active.patch);
    scene->active.patch = NULL;
    assert(service->scene_used == (size_t)scene->dirty_text_cap * sizeof(*scene->dirty_text_nodes));
    free(scene->dirty_text_nodes);
    free((void *)img->input.kinds);
    free((void *)img->input.sources);
    assert(!img->references);
}
static int submit(struct gb_render_service *svc, struct scene *scene, unsigned char *wire,
                  uint32_t cap, const struct gb_render_patch_op *ops, uint32_t n, uint64_t *node)
{
    uint32_t end = GB_RENDER_PATCH_BYTES;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t count = 0;
        int err = gb_render_patch_op_write(wire + end, cap - end, ops + i, &count);
        if (err)
            return err;
        end += count;
    }
    struct gb_render_patch_header h = {.scene = 1,
                                       .base_revision = scene->admitted,
                                       .revision = scene->admitted + 1,
                                       .total_length = end,
                                       .op_count = n};
    int e = gb_render_patch_header_write(wire, &h);
    if (e)
        return e;
    e = gb_render_patch_validate(wire, end, &h);
    if (e)
        return e;
    struct gb_render_result r = {.scene = 1, .revision = h.revision};
    e = patch_scene(svc, scene, wire, end, &h, &r);
    if (node)
        *node = r.node;
    return e;
}

uint32_t fixture_followers(const struct gb_scene_image *p)
{
    return 0;
}
int32_t fixture_attach_box(struct gb_geometry_state *s, uint64_t n, uint32_t t,
                           const struct gb_layout_log_box *origin)
{
    abort();
}
int fixture_set_box(struct gb_geometry_state *s, int32_t i, uint64_t n, uint32_t t)
{
    abort();
}

const struct gb_image_run *fixture_pixels(const struct gb_scene_image *p, uint64_t n)
{
    return NULL;
}
struct gb_bytes fixture_provider(const struct gb_scene_image *p, uint64_t n)
{
    return (struct gb_bytes){};
}
uint64_t fixture_provider_id(const struct gb_scene_image *p, uint64_t n)
{
    return 0;
}
