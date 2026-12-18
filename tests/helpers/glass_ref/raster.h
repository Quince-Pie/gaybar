#ifndef GAYBAR_GLASS_RASTER_H
#define GAYBAR_GLASS_RASTER_H
#include "pyramid.h"

/* A single analytic element uses separate piecewise SDF, face and highlight
 * meshes. Dynamic rendering local-read gives each vibrant blend the result
 * of the previous draw, including the target format's per-draw quantization. */
enum gb_glass_shader {
    GB_GLASS_CAPTURE4,
    GB_GLASS_CAPTURE6,
    GB_GLASS_CAPTURE8,
    GB_GLASS_COPY,
    GB_GLASS_ANALYTIC,
    GB_GLASS_ANALYTIC_NO_BLEED,
    GB_GLASS_FACE,
    GB_GLASS_FACE_AA,
    GB_GLASS_KEY_CORNER,
    GB_GLASS_KEY_EDGE,
    GB_GLASS_TEXTURE,
    GB_GLASS_TEXTURE_NO_BLEED,
    GB_GLASS_SDF_CORNER,
    GB_GLASS_SDF_EDGE,
    GB_GLASS_UNION_CORNER,
    GB_GLASS_UNION_EDGE,
    GB_GLASS_KEY_FROM_MAP,
    GB_GLASS_SHADER_COUNT
};
enum gb_glass_stage { GB_GLASS_FINAL_PASS, GB_GLASS_CAPTURE_PASS, GB_GLASS_DISTANCE_PASS };
static inline bool gb_glass_distance_shader(unsigned id)
{
    return id >= GB_GLASS_SDF_CORNER && id <= GB_GLASS_UNION_EDGE;
}
static inline bool gb_glass_local_read_shader(unsigned id)
{
    return (id >= GB_GLASS_FACE && id <= GB_GLASS_KEY_EDGE) || id == GB_GLASS_KEY_FROM_MAP ||
           id == GB_GLASS_UNION_CORNER || id == GB_GLASS_UNION_EDGE;
}
struct gb_glass_push {
    float mvp[16];
    float texmat[8];
    float aux[4];
    uint16_t edr_scale;
    uint16_t pad;
};
static_assert(sizeof(struct gb_glass_push) == 116);

struct gb_glass_raster {
    VkDevice device;
    VkFormat format;
    VkDescriptorSetLayout sets;
    VkPipelineLayout layout;
    VkPipeline pipes[GB_GLASS_SHADER_COUNT];
    VkSampler backdrop_sampler, linear_sampler, pyramid_sampler;
};
struct gb_glass_uniform {
    VkDeviceSize offset, size;
};
struct gb_glass_mesh {
    enum gb_glass_shader shader;
    uint32_t index_count;
    VkRect2D scissor;
    VkViewport viewport;
    VkDeviceSize vertices, indices;
    struct gb_glass_uniform frag_ubo;
    VkImageView sampled, second, destination;
    VkSampler sampler;
    struct gb_glass_push push;
};
struct gb_glass_pipe_spec {
    enum gb_glass_shader shader;
    struct gb_glass_spirv vertex, fragment;
    struct gb_glass_spv_id *vertex_id, *fragment_id;
};
VkResult gb_glass_raster_create(struct gb_glass_raster *out, VkDevice device, VkFormat format);
VkResult gb_glass_raster_pipeline(struct gb_glass_raster *r, VkPipelineCache cache,
                                  enum gb_glass_shader shader, struct gb_glass_spirv vertex,
                                  struct gb_glass_spirv fragment);
VkResult gb_glass_raster_pipelines_batch(struct gb_glass_raster *r, VkPipelineCache cache,
                                         const struct gb_glass_pipe_spec *specs, uint32_t count);
VkResult gb_glass_raster_pipelines_cached(struct gb_glass_raster *r, VkPipelineCache cache,
                                          const struct gb_glass_pipe_spec *specs, uint32_t count,
                                          PFN_vkGetShaderModuleIdentifierEXT get_id,
                                          uint32_t *cold_mask_out);
void gb_glass_raster_destroy(struct gb_glass_raster *r);
void gb_glass_draw(const struct gb_glass_raster *r, VkCommandBuffer cmd, VkImage target_image,
                   VkImageView target_view, VkExtent2D render_area, enum gb_glass_stage stage,
                   VkBuffer arena, const struct gb_glass_mesh *meshes, uint32_t count);
#endif
