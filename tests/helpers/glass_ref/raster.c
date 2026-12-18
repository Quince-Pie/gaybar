#include "raster.h"
#include <string.h>

void gb_glass_raster_destroy(struct gb_glass_raster *r)
{
    if (!r || !r->device)
        return;
    for (unsigned i = 0; i < GB_GLASS_SHADER_COUNT; ++i)
        vkDestroyPipeline(r->device, r->pipes[i], nullptr);
    vkDestroySampler(r->device, r->backdrop_sampler, nullptr);
    vkDestroySampler(r->device, r->linear_sampler, nullptr);
    vkDestroySampler(r->device, r->pyramid_sampler, nullptr);
    vkDestroyPipelineLayout(r->device, r->layout, nullptr);
    vkDestroyDescriptorSetLayout(r->device, r->sets, nullptr);
    *r = (struct gb_glass_raster){};
}

VkResult gb_glass_raster_create(struct gb_glass_raster *out, VkDevice dev, VkFormat format)
{
    struct gb_glass_raster r = {.device = dev, .format = format};
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                              .minFilter = VK_FILTER_LINEAR,
                              .magFilter = VK_FILTER_LINEAR,
                              .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                              .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    VkResult rc = vkCreateSampler(dev, &si, nullptr, &r.linear_sampler);
    si.unnormalizedCoordinates = true;
    if (rc == VK_SUCCESS)
        rc = vkCreateSampler(dev, &si, nullptr, &r.backdrop_sampler);
    si.unnormalizedCoordinates = false;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    si.maxLod = VK_LOD_CLAMP_NONE;
    if (rc == VK_SUCCESS)
        rc = vkCreateSampler(dev, &si, nullptr, &r.pyramid_sampler);
    const VkDescriptorSetLayoutBinding bindings[] = {
        {3, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {4, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {17, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {32, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {33, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, &r.linear_sampler},
        {64, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}};
    const VkDescriptorSetLayoutCreateInfo sets = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT,
        .bindingCount = sizeof(bindings) / sizeof(bindings[0]),
        .pBindings = bindings};
    if (rc == VK_SUCCESS)
        rc = vkCreateDescriptorSetLayout(dev, &sets, nullptr, &r.sets);
    const VkPushConstantRange push_range = {.stageFlags = VK_SHADER_STAGE_VERTEX_BIT |
                                                          VK_SHADER_STAGE_FRAGMENT_BIT,
                                            .offset = 0,
                                            .size = sizeof(struct gb_glass_push)};
    const VkPipelineLayoutCreateInfo layout = {.sType =
                                                   VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                               .setLayoutCount = 1,
                                               .pSetLayouts = &r.sets,
                                               .pushConstantRangeCount = 1,
                                               .pPushConstantRanges = &push_range};
    if (rc == VK_SUCCESS)
        rc = vkCreatePipelineLayout(dev, &layout, nullptr, &r.layout);
    if (rc != VK_SUCCESS)
        gb_glass_raster_destroy(&r);
    else
        *out = r;
    return rc;
}

static VkResult ensure_shader_module(VkDevice dev, struct gb_glass_spirv spv,
                                     struct gb_glass_spv_id *id_slot,
                                     PFN_vkGetShaderModuleIdentifierEXT get_id, VkShaderModule *out)
{
    const VkShaderModuleCreateInfo smci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                           .codeSize = spv.bytes,
                                           .pCode = spv.code};
    VkShaderModule mod = VK_NULL_HANDLE;
    VkResult rc = vkCreateShaderModule(dev, &smci, nullptr, &mod);
    if (rc != VK_SUCCESS)
        return rc;
    if (get_id && id_slot && !id_slot->size) {
        VkShaderModuleIdentifierEXT ident = {.sType =
                                                 VK_STRUCTURE_TYPE_SHADER_MODULE_IDENTIFIER_EXT};
        get_id(dev, mod, &ident);
        if (ident.identifierSize > 0 &&
            ident.identifierSize <= VK_MAX_SHADER_MODULE_IDENTIFIER_SIZE_EXT) {
            id_slot->size = ident.identifierSize;
            memcpy(id_slot->bytes, ident.identifier, ident.identifierSize);
        }
    }
    *out = mod;
    return VK_SUCCESS;
}

VkResult gb_glass_raster_pipelines_cached(struct gb_glass_raster *r, VkPipelineCache cache,
                                          const struct gb_glass_pipe_spec *specs, uint32_t count,
                                          PFN_vkGetShaderModuleIdentifierEXT get_id,
                                          uint32_t *cold_mask_out)
{
    if (cold_mask_out)
        *cold_mask_out = 0;
    if (!count)
        return VK_SUCCESS;
    if (count > GB_GLASS_SHADER_COUNT)
        return VK_ERROR_INITIALIZATION_FAILED;
    for (uint32_t i = 0; i < count; ++i)
        if (specs[i].shader >= GB_GLASS_SHADER_COUNT || r->pipes[specs[i].shader])
            return VK_ERROR_INITIALIZATION_FAILED;

    const VkVertexInputBindingDescription binding = {0, 48, VK_VERTEX_INPUT_RATE_VERTEX};
    const VkVertexInputAttributeDescription attrs[] = {{0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0},
                                                       {1, 0, VK_FORMAT_R32G32_SFLOAT, 16},
                                                       {2, 0, VK_FORMAT_R32G32_SFLOAT, 24},
                                                       {3, 0, VK_FORMAT_R16G16B16A16_SFLOAT, 32}};
    const VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1,
        .pVertexBindingDescriptions = &binding,
        .vertexAttributeDescriptionCount = 4,
        .pVertexAttributeDescriptions = attrs};
    const VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    const VkPipelineViewportStateCreateInfo vp = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1,
        .scissorCount = 1};
    const VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
        .lineWidth = 1};
    const VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    const VkPipelineColorBlendAttachmentState color_opaque = {.colorWriteMask = 0xf};
    const VkPipelineColorBlendAttachmentState color_blend = {
        .blendEnable = true,
        .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
        .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
        .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .colorWriteMask = 0xf};
    const VkPipelineColorBlendStateCreateInfo cb_opaque = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &color_opaque};
    const VkPipelineColorBlendStateCreateInfo cb_blend = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &color_blend};
    const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    const VkPipelineDynamicStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2,
        .pDynamicStates = dyn};

    VkPipeline final_pipes[GB_GLASS_SHADER_COUNT] = {};
    uint32_t warm_idx[GB_GLASS_SHADER_COUNT] = {};
    uint32_t warm_n = 0;

    if (get_id && cache) {
        VkPipelineShaderStageModuleIdentifierCreateInfoEXT id_ci[GB_GLASS_SHADER_COUNT][2] = {};
        VkPipelineShaderStageCreateInfo w_stages[GB_GLASS_SHADER_COUNT][2] = {};
        VkFormat w_formats[GB_GLASS_SHADER_COUNT] = {};
        VkPipelineRenderingCreateInfo w_rendering[GB_GLASS_SHADER_COUNT] = {};
        VkGraphicsPipelineCreateInfo w_infos[GB_GLASS_SHADER_COUNT] = {};
        VkPipeline w_created[GB_GLASS_SHADER_COUNT] = {};
        for (uint32_t i = 0; i < count; ++i) {
            const struct gb_glass_spv_id *vid = specs[i].vertex_id;
            const struct gb_glass_spv_id *fid = specs[i].fragment_id;
            if (!vid || !fid || !vid->size ||
                vid->size > VK_MAX_SHADER_MODULE_IDENTIFIER_SIZE_EXT || !fid->size ||
                fid->size > VK_MAX_SHADER_MODULE_IDENTIFIER_SIZE_EXT)
                continue;
            uint32_t w = warm_n++;
            warm_idx[w] = i;
            enum gb_glass_shader id = specs[i].shader;
            id_ci[w][0] = (VkPipelineShaderStageModuleIdentifierCreateInfoEXT){
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_MODULE_IDENTIFIER_CREATE_INFO_EXT,
                .identifierSize = vid->size,
                .pIdentifier = vid->bytes};
            id_ci[w][1] = (VkPipelineShaderStageModuleIdentifierCreateInfoEXT){
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_MODULE_IDENTIFIER_CREATE_INFO_EXT,
                .identifierSize = fid->size,
                .pIdentifier = fid->bytes};
            w_stages[w][0] = (VkPipelineShaderStageCreateInfo){
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .pNext = &id_ci[w][0],
                .stage = VK_SHADER_STAGE_VERTEX_BIT,
                .pName = "main"};
            w_stages[w][1] = (VkPipelineShaderStageCreateInfo){
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .pNext = &id_ci[w][1],
                .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
                .pName = "main"};
            w_formats[w] = gb_glass_distance_shader(id) ? VK_FORMAT_R16G16B16A16_SFLOAT : r->format;
            w_rendering[w] = (VkPipelineRenderingCreateInfo){
                .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
                .colorAttachmentCount = 1,
                .pColorAttachmentFormats = &w_formats[w]};
            bool glass = id == GB_GLASS_ANALYTIC || id == GB_GLASS_ANALYTIC_NO_BLEED ||
                         id == GB_GLASS_TEXTURE || id == GB_GLASS_TEXTURE_NO_BLEED;
            w_infos[w] = (VkGraphicsPipelineCreateInfo){
                .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                .pNext = &w_rendering[w],
                .flags = VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT,
                .stageCount = 2,
                .pStages = w_stages[w],
                .pVertexInputState = &vi,
                .pInputAssemblyState = &ia,
                .pViewportState = &vp,
                .pRasterizationState = &rs,
                .pMultisampleState = &ms,
                .pColorBlendState = glass ? &cb_blend : &cb_opaque,
                .pDynamicState = &ds,
                .layout = r->layout};
        }
        if (warm_n) {
            VkResult wrc =
                vkCreateGraphicsPipelines(r->device, cache, warm_n, w_infos, nullptr, w_created);
            if (wrc == VK_SUCCESS || wrc == VK_PIPELINE_COMPILE_REQUIRED) {
                for (uint32_t w = 0; w < warm_n; ++w)
                    final_pipes[warm_idx[w]] = w_created[w];
            } else {
                for (uint32_t w = 0; w < warm_n; ++w)
                    if (w_created[w])
                        vkDestroyPipeline(r->device, w_created[w], nullptr);
            }
        }
    }

    uint32_t cold_idx[GB_GLASS_SHADER_COUNT] = {};
    uint32_t cold_n = 0;
    for (uint32_t i = 0; i < count; ++i)
        if (!final_pipes[i])
            cold_idx[cold_n++] = i;

    if (cold_n) {
        VkShaderModuleCreateInfo smcis[GB_GLASS_SHADER_COUNT][2] = {};
        VkShaderModule mod_handles[GB_GLASS_SHADER_COUNT * 2] = {};
        const uint32_t *mod_codes[GB_GLASS_SHADER_COUNT * 2] = {};
        uint32_t mod_n = 0;
        VkPipelineShaderStageCreateInfo stages[GB_GLASS_SHADER_COUNT][2] = {};
        VkFormat att_formats[GB_GLASS_SHADER_COUNT] = {};
        VkPipelineRenderingCreateInfo rendering[GB_GLASS_SHADER_COUNT] = {};
        VkGraphicsPipelineCreateInfo infos[GB_GLASS_SHADER_COUNT] = {};
        VkPipeline created[GB_GLASS_SHADER_COUNT] = {};
        VkResult rc = VK_SUCCESS;

        for (uint32_t c = 0; c < cold_n && rc == VK_SUCCESS; ++c) {
            uint32_t i = cold_idx[c];
            enum gb_glass_shader id = specs[i].shader;
            if (cold_mask_out)
                *cold_mask_out |= 1u << id;
            if (get_id) {
                VkShaderModule vmod = VK_NULL_HANDLE, fmod = VK_NULL_HANDLE;
                for (uint32_t m = 0; m < mod_n; ++m)
                    if (mod_codes[m] == specs[i].vertex.code) {
                        vmod = mod_handles[m];
                        break;
                    }
                if (!vmod) {
                    rc = ensure_shader_module(r->device, specs[i].vertex, specs[i].vertex_id,
                                              get_id, &vmod);
                    if (rc != VK_SUCCESS)
                        break;
                    mod_codes[mod_n] = specs[i].vertex.code;
                    mod_handles[mod_n++] = vmod;
                }
                rc = ensure_shader_module(r->device, specs[i].fragment, specs[i].fragment_id,
                                          get_id, &fmod);
                if (rc != VK_SUCCESS)
                    break;
                mod_codes[mod_n] = specs[i].fragment.code;
                mod_handles[mod_n++] = fmod;
                stages[c][0] = (VkPipelineShaderStageCreateInfo){
                    .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                    .stage = VK_SHADER_STAGE_VERTEX_BIT,
                    .module = vmod,
                    .pName = "main"};
                stages[c][1] = (VkPipelineShaderStageCreateInfo){
                    .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                    .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
                    .module = fmod,
                    .pName = "main"};
            } else {
                smcis[c][0] =
                    (VkShaderModuleCreateInfo){.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                               .codeSize = specs[i].vertex.bytes,
                                               .pCode = specs[i].vertex.code};
                smcis[c][1] =
                    (VkShaderModuleCreateInfo){.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                               .codeSize = specs[i].fragment.bytes,
                                               .pCode = specs[i].fragment.code};
                stages[c][0] = (VkPipelineShaderStageCreateInfo){
                    .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                    .pNext = &smcis[c][0],
                    .stage = VK_SHADER_STAGE_VERTEX_BIT,
                    .pName = "main"};
                stages[c][1] = (VkPipelineShaderStageCreateInfo){
                    .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                    .pNext = &smcis[c][1],
                    .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
                    .pName = "main"};
            }
            att_formats[c] =
                gb_glass_distance_shader(id) ? VK_FORMAT_R16G16B16A16_SFLOAT : r->format;
            rendering[c] = (VkPipelineRenderingCreateInfo){
                .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
                .colorAttachmentCount = 1,
                .pColorAttachmentFormats = &att_formats[c]};
            bool glass = id == GB_GLASS_ANALYTIC || id == GB_GLASS_ANALYTIC_NO_BLEED ||
                         id == GB_GLASS_TEXTURE || id == GB_GLASS_TEXTURE_NO_BLEED;
            infos[c] = (VkGraphicsPipelineCreateInfo){
                .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                .pNext = &rendering[c],
                .stageCount = 2,
                .pStages = stages[c],
                .pVertexInputState = &vi,
                .pInputAssemblyState = &ia,
                .pViewportState = &vp,
                .pRasterizationState = &rs,
                .pMultisampleState = &ms,
                .pColorBlendState = glass ? &cb_blend : &cb_opaque,
                .pDynamicState = &ds,
                .layout = r->layout};
        }
        if (rc == VK_SUCCESS)
            rc = vkCreateGraphicsPipelines(r->device, cache, cold_n, infos, nullptr, created);
        for (uint32_t m = 0; m < mod_n; ++m)
            vkDestroyShaderModule(r->device, mod_handles[m], nullptr);
        if (rc != VK_SUCCESS) {
            for (uint32_t c = 0; c < cold_n; ++c)
                if (created[c])
                    vkDestroyPipeline(r->device, created[c], nullptr);
            for (uint32_t i = 0; i < count; ++i)
                if (final_pipes[i])
                    vkDestroyPipeline(r->device, final_pipes[i], nullptr);
            return rc;
        }
        for (uint32_t c = 0; c < cold_n; ++c)
            final_pipes[cold_idx[c]] = created[c];
    }

    for (uint32_t i = 0; i < count; ++i)
        r->pipes[specs[i].shader] = final_pipes[i];
    return VK_SUCCESS;
}

VkResult gb_glass_raster_pipelines_batch(struct gb_glass_raster *r, VkPipelineCache cache,
                                         const struct gb_glass_pipe_spec *specs, uint32_t count)
{
    return gb_glass_raster_pipelines_cached(r, cache, specs, count, nullptr, nullptr);
}

VkResult gb_glass_raster_pipeline(struct gb_glass_raster *r, VkPipelineCache cache,
                                  enum gb_glass_shader id, struct gb_glass_spirv vertex,
                                  struct gb_glass_spirv fragment)
{
    const struct gb_glass_pipe_spec spec = {.shader = id, .vertex = vertex, .fragment = fragment};
    return gb_glass_raster_pipelines_batch(r, cache, &spec, 1);
}

static bool rects_intersect(VkRect2D a, VkRect2D b)
{
    if (!a.extent.width || !a.extent.height || !b.extent.width || !b.extent.height)
        return false;
    int64_t ax1 = (int64_t)a.offset.x + a.extent.width;
    int64_t ay1 = (int64_t)a.offset.y + a.extent.height;
    int64_t bx1 = (int64_t)b.offset.x + b.extent.width;
    int64_t by1 = (int64_t)b.offset.y + b.extent.height;
    return a.offset.x < bx1 && b.offset.x < ax1 && a.offset.y < by1 && b.offset.y < ay1;
}

static VkRect2D rect_union(VkRect2D a, VkRect2D b)
{
    if (!b.extent.width || !b.extent.height)
        return a;
    if (!a.extent.width || !a.extent.height)
        return b;
    int32_t x0 = a.offset.x < b.offset.x ? a.offset.x : b.offset.x;
    int32_t y0 = a.offset.y < b.offset.y ? a.offset.y : b.offset.y;
    int64_t ax1 = (int64_t)a.offset.x + a.extent.width;
    int64_t bx1 = (int64_t)b.offset.x + b.extent.width;
    int64_t ay1 = (int64_t)a.offset.y + a.extent.height;
    int64_t by1 = (int64_t)b.offset.y + b.extent.height;
    int64_t x1 = ax1 > bx1 ? ax1 : bx1;
    int64_t y1 = ay1 > by1 ? ay1 : by1;
    return (VkRect2D){{x0, y0}, {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0)}};
}

void gb_glass_draw(const struct gb_glass_raster *r, VkCommandBuffer cmd, VkImage target_image,
                   VkImageView target_view, VkExtent2D render_area, enum gb_glass_stage stage,
                   VkBuffer arena, const struct gb_glass_mesh *meshes, uint32_t count)
{
    VkImageLayout att_layout = stage == GB_GLASS_CAPTURE_PASS
                                   ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                                   : VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ;
    const VkRenderingAttachmentInfo color_att = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = target_view,
        .imageLayout = att_layout,
        .loadOp =
            stage == GB_GLASS_FINAL_PASS ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    const VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
                                .renderArea = {{0, 0}, render_area},
                                .layerCount = 1,
                                .colorAttachmentCount = 1,
                                .pColorAttachments = &color_att};
    vkCmdBeginRendering(cmd, &ri);

    enum gb_glass_shader prev = GB_GLASS_SHADER_COUNT;
    VkRect2D dirty = {};
    for (uint32_t i = 0; i < count; ++i) {
        const struct gb_glass_mesh *m = meshes + i;
        if (!m->scissor.extent.width || !m->scissor.extent.height)
            continue;
        if (prev != m->shader) {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, r->pipes[m->shader]);
            prev = m->shader;
        }
        if (gb_glass_local_read_shader(m->shader) && rects_intersect(dirty, m->scissor)) {
            const VkImageMemoryBarrier2 read = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                .dstAccessMask = VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT |
                                 VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
                                 VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                .oldLayout = att_layout,
                .newLayout = att_layout,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = target_image,
                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
            const VkDependencyInfo dep = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                                          .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT,
                                          .imageMemoryBarrierCount = 1,
                                          .pImageMemoryBarriers = &read};
            vkCmdPipelineBarrier2(cmd, &dep);
            dirty = (VkRect2D){};
        }

        VkWriteDescriptorSet writes[5];
        uint32_t wcount = 0;
        const VkDescriptorBufferInfo ubo = {arena, m->frag_ubo.offset, m->frag_ubo.size};
        if (m->frag_ubo.size) {
            writes[wcount++] =
                (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                       .dstBinding = 17,
                                       .descriptorCount = 1,
                                       .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                                       .pBufferInfo = &ubo};
        }
        const VkDescriptorImageInfo imgs[4] = {
            {.imageView = m->sampled, .imageLayout = VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL},
            {.sampler = m->sampler},
            {.imageView = m->second, .imageLayout = VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL},
            {.imageView = m->destination, .imageLayout = VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ}};
        if (m->sampled) {
            writes[wcount++] =
                (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                       .dstBinding = 3,
                                       .descriptorCount = 1,
                                       .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                       .pImageInfo = &imgs[0]};
            writes[wcount++] =
                (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                       .dstBinding = 32,
                                       .descriptorCount = 1,
                                       .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
                                       .pImageInfo = &imgs[1]};
        }
        if (m->second) {
            writes[wcount++] =
                (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                       .dstBinding = 4,
                                       .descriptorCount = 1,
                                       .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                       .pImageInfo = &imgs[2]};
        }
        if (m->destination) {
            writes[wcount++] =
                (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                       .dstBinding = 64,
                                       .descriptorCount = 1,
                                       .descriptorType = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT,
                                       .pImageInfo = &imgs[3]};
        }
        vkCmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, r->layout, 0, wcount, writes);
        vkCmdPushConstants(cmd, r->layout,
                           VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                           sizeof(m->push), &m->push);
        vkCmdSetViewport(cmd, 0, 1, &m->viewport);
        vkCmdSetScissor(cmd, 0, 1, &m->scissor);
        vkCmdBindVertexBuffers(cmd, 0, 1, &arena, &m->vertices);
        vkCmdBindIndexBuffer(cmd, arena, m->indices, VK_INDEX_TYPE_UINT16);
        vkCmdDrawIndexed(cmd, m->index_count, 1, 0, 0, 0);
        dirty = rect_union(dirty, m->scissor);
    }
    vkCmdEndRendering(cmd);
}
