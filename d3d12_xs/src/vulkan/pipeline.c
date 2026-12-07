#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/vulkan/device.h"
#include "internal/vulkan/pipeline.h"

struct pso_entry {
    VkFormat rt, ds;
    unsigned blend, top, samples;
    bool alpha_target, reverse_z;
    VkPipeline pso;
    struct pso_entry *next;
};

static pthread_mutex_t pso_lock = PTHREAD_MUTEX_INITIALIZER;

static struct pso_entry *psos;

VkPipeline vulkan_get_replacement_pipeline(
    VkFormat rt, VkFormat ds, unsigned blend, unsigned topology, unsigned samples,
    bool alpha_target, bool reverse_z)
{
    pthread_mutex_lock(&pso_lock);
    for (struct pso_entry *e = psos; e; e = e->next)
        if (e->rt == rt && e->ds == ds && e->blend == blend && e->top == topology &&
            e->samples == samples && e->alpha_target == alpha_target && e->reverse_z == reverse_z) {
            pthread_mutex_unlock(&pso_lock);
            return e->pso;
        }
    struct pso_entry *e = calloc(1, sizeof(*e));
    if (!e) {
        pthread_mutex_unlock(&pso_lock);
        return VK_NULL_HANDLE;
    }
    static const VkPrimitiveTopology tops[] = {VK_PRIMITIVE_TOPOLOGY_POINT_LIST,
                                               VK_PRIMITIVE_TOPOLOGY_POINT_LIST,
                                               VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
                                               VK_PRIMITIVE_TOPOLOGY_LINE_STRIP,
                                               VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
                                               VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP};
    VkPipelineShaderStageCreateInfo stages[] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vulkan.replacement_vertex_module,
         .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vulkan.replacement_fragment_module,
         .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = tops[topology]};
    VkPipelineViewportStateCreateInfo vp = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1,
        .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
        .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = samples};
    VkPipelineDepthStencilStateCreateInfo depth = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = ds != VK_FORMAT_UNDEFINED,
        .depthWriteEnable = ds != VK_FORMAT_UNDEFINED,
        .depthCompareOp = reverse_z ? VK_COMPARE_OP_GREATER_OR_EQUAL : VK_COMPARE_OP_LESS_OR_EQUAL};
    VkPipelineColorBlendAttachmentState ba = {
        .blendEnable = blend != 2,
        .srcColorBlendFactor = blend == 1 ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_SRC_ALPHA,
        .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = blend == 3 ? VK_BLEND_FACTOR_SRC_ALPHA : VK_BLEND_FACTOR_ONE,
        .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .alphaBlendOp = VK_BLEND_OP_ADD,
        .colorWriteMask = 15};
    /* DXGI A8 is backed by Vulkan R8. Its stored red component represents
     * guest alpha, so use the guest alpha blend equation for that component.
     * Keep the fragment's alpha intact for SRC_ALPHA blend factors. */
    if (alpha_target) {
        ba.srcColorBlendFactor = ba.srcAlphaBlendFactor;
        ba.dstColorBlendFactor = ba.dstAlphaBlendFactor;
        ba.colorBlendOp = ba.alphaBlendOp;
        ba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT;
    }
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &ba};
    VkDynamicState states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyn = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2,
        .pDynamicStates = states};
    VkPipelineRenderingCreateInfo render = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount = 1,
        .pColorAttachmentFormats = &rt,
        .depthAttachmentFormat = ds,
        .stencilAttachmentFormat = ds == VK_FORMAT_D24_UNORM_S8_UINT ? ds : VK_FORMAT_UNDEFINED};
    VkGraphicsPipelineCreateInfo pc = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                                       .pNext = &render,
                                       .stageCount = 2,
                                       .pStages = stages,
                                       .pVertexInputState = &vi,
                                       .pInputAssemblyState = &ia,
                                       .pViewportState = &vp,
                                       .pRasterizationState = &rs,
                                       .pMultisampleState = &ms,
                                       .pDepthStencilState = &depth,
                                       .pColorBlendState = &cb,
                                       .pDynamicState = &dyn,
                                       .layout = vulkan.replacement_pipeline_layout};
    if (!VK(vkCreateGraphicsPipelines(
            vulkan.device, vulkan.pipeline_cache, 1, &pc, NULL, &e->pso))) {
        free(e);
        pthread_mutex_unlock(&pso_lock);
        return VK_NULL_HANDLE;
    }
    e->rt = rt;
    e->ds = ds;
    e->blend = blend;
    e->top = topology;
    e->samples = samples;
    e->alpha_target = alpha_target;
    e->reverse_z = reverse_z;
    e->next = psos;
    psos = e;
    pthread_mutex_unlock(&pso_lock);
    return e->pso;
}
