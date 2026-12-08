#include "vulkan_renderer.hpp"
#include <SDL2/SDL_vulkan.h>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <algorithm>

VulkanRenderer::VulkanRenderer(SDL_Window* win) : window(win) {
    if (createInstance() < 0) {
        std::cerr << "vkCreateInstance failed" << std::endl;
        return;
    }
    createSurface();
    pickPhysicalDevice();
    createDevice();
    createSwapchain();
    createRenderPass();
    createPipeline();
    createVertexBuffer();
    createFramebuffers();
    updateVertexData();
    createCommandPool();
    createCommandBuffers();
    createSyncObjects();
    int w, h;
    SDL_Vulkan_GetDrawableSize(window, &w, &h);
    windowWidth = w;
    windowHeight = h;

    try {
        textRenderer.init(
            { device, physicalDevice, graphicsQueue, graphicsFamily },
            renderPass,
            // Pass in your actual swapchain/window width/height
            (float)w, (float)h, 
            "fonts/atlas.png", // Path to your pre-generated MSDF texture atlas
            4.0f                         // The range value used when generating the atlas
        );
    } catch (const std::exception& e) {
        std::cerr << "Text Renderer initialization failed: " << e.what() << std::endl;
        // Handle error
    }
    createTransientQuadBuffer();
}

// Reverse order of creation: everything made from the device goes before it,
// then the debug messenger and surface, then the instance.
VulkanRenderer::~VulkanRenderer() {
    vkDeviceWaitIdle(device);
    textRenderer.destroy();
    destroyTransientQuadBuffer();
    for (int id = 0; id < (int)spectroTex.size(); id++) destroySpectrogram(id);
    freeSpectroStaging();
    vkDestroyPipeline(device, spectroPipeline, nullptr);
    vkDestroyPipelineLayout(device, spectroPipelineLayout, nullptr);
    vkDestroyDescriptorPool(device, spectroDescPool, nullptr);
    vkDestroyDescriptorSetLayout(device, spectroSetLayout, nullptr);
    vkDestroySampler(device, spectroSampler, nullptr);
    vkDestroyBuffer(device, vertexBuffer, nullptr);
    vkFreeMemory(device, vertexMemory, nullptr);
    vkDestroySemaphore(device, renderFinished, nullptr);
    vkDestroySemaphore(device, imageAvailable, nullptr);
    vkDestroyCommandPool(device, commandPool, nullptr);
    for (auto fb : framebuffers) vkDestroyFramebuffer(device, fb, nullptr);
    vkDestroyPipeline(device, pipeline, nullptr);
    vkDestroyPipelineLayout(device, pipelineLayout, nullptr);
    vkDestroyRenderPass(device, renderPass, nullptr);
    for (auto iv : imageViews) vkDestroyImageView(device, iv, nullptr);
    vkDestroySwapchainKHR(device, swapchain, nullptr);
    vkDestroyDevice(device, nullptr);
    auto destroyMessenger = (PFN_vkDestroyDebugUtilsMessengerEXT)
        vkGetInstanceProcAddr(instance, "vkDestroyDebugUtilsMessengerEXT");
    if (destroyMessenger) destroyMessenger(instance, debugMessenger, nullptr);
    vkDestroySurfaceKHR(instance, surface, nullptr);
    if (debugMessenger) {
        auto destroy = (PFN_vkDestroyDebugUtilsMessengerEXT)
            vkGetInstanceProcAddr(instance, "vkDestroyDebugUtilsMessengerEXT");
        if (destroy) destroy(instance, debugMessenger, nullptr);
    }
    vkDestroyInstance(instance, nullptr);
}

void VulkanRenderer::createSpectrogramPipeline()
{
    // Descriptor set layout: combined image sampler at binding 0
    VkDescriptorSetLayoutBinding b{};
    b.binding = 0;
    b.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    b.descriptorCount = 1;
    b.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.bindingCount = 1;
    li.pBindings = &b;

    if (vkCreateDescriptorSetLayout(device, &li, nullptr, &spectroSetLayout) != VK_SUCCESS)
        throw std::runtime_error("spectroSetLayout failed");

    // Pipeline layout: descriptor set + push constants for the fragment params
    VkPushConstantRange pc{};
    pc.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    pc.offset = 0;
    pc.size = sizeof(float) * 4; // vec4 params

    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &spectroSetLayout;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &pc;

    if (vkCreatePipelineLayout(device, &pli, nullptr, &spectroPipelineLayout) != VK_SUCCESS)
        throw std::runtime_error("spectroPipelineLayout failed");

    // Load shaders
    VkShaderModule vert = loadShaderModule("shaders/spectro.vert.spv");
    VkShaderModule frag = loadShaderModule("shaders/spectro.frag.spv");

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vert;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = frag;
    stages[1].pName = "main";

    // Vertex input matches your Vertex {pos,color}
    VkVertexInputBindingDescription bindingDesc{};
    bindingDesc.binding = 0;
    bindingDesc.stride = sizeof(Vertex);
    bindingDesc.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

    std::array<VkVertexInputAttributeDescription, 2> attribs{};
    attribs[0] = {0, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(Vertex, pos)};
    attribs[1] = {1, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(Vertex, color)};

    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexBindingDescriptionCount = 1;
    vi.pVertexBindingDescriptions = &bindingDesc;
    vi.vertexAttributeDescriptionCount = (uint32_t)attribs.size();
    vi.pVertexAttributeDescriptions = attribs.data();

    // Input assembly (triangles)
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    // Viewport/scissor dynamic (or fixed like your existing pipeline)
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1;
    vp.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    // Drawn over the canvas: alpha blended, so the quiet parts let the grid through
    VkPipelineColorBlendAttachmentState cba{};
    cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT|VK_COLOR_COMPONENT_G_BIT|VK_COLOR_COMPONENT_B_BIT|VK_COLOR_COMPONENT_A_BIT;
    cba.blendEnable = VK_TRUE;
    cba.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    cba.colorBlendOp = VK_BLEND_OP_ADD;
    cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    cba.alphaBlendOp = VK_BLEND_OP_ADD;

    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1;
    cb.pAttachments = &cba;

    // Dynamic states
    VkDynamicState dynStates[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dynStates;

    VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};

    VkGraphicsPipelineCreateInfo pi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pi.stageCount = 2;
    pi.pStages = stages;
    pi.pVertexInputState = &vi;
    pi.pInputAssemblyState = &ia;
    pi.pViewportState = &vp;
    pi.pRasterizationState = &rs;
    pi.pMultisampleState = &ms;
    pi.pDepthStencilState = &dss;
    pi.pColorBlendState = &cb;
    pi.pDynamicState = &ds;
    pi.layout = spectroPipelineLayout;
    pi.renderPass = renderPass;
    pi.subpass = 0;

    if (vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pi, nullptr, &spectroPipeline) != VK_SUCCESS)
        throw std::runtime_error("spectroPipeline failed");

    vkDestroyShaderModule(device, vert, nullptr);
    vkDestroyShaderModule(device, frag, nullptr);

    // Descriptor pool: a set per spectrogram texture
    VkDescriptorPoolSize ps{};
    ps.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    ps.descriptorCount = MAX_SPECTROGRAMS;

    VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dp.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    dp.maxSets = MAX_SPECTROGRAMS;
    dp.poolSizeCount = 1;
    dp.pPoolSizes = &ps;

    if (vkCreateDescriptorPool(device, &dp, nullptr, &spectroDescPool) != VK_SUCCESS)
        throw std::runtime_error("spectroDescPool failed");

    // Sampler
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = VK_FILTER_LINEAR;
    si.minFilter = VK_FILTER_LINEAR;
    si.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    if (vkCreateSampler(device, &si, nullptr, &spectroSampler) != VK_SUCCESS)
        throw std::runtime_error("spectroSampler failed");
}

uint32_t VulkanRenderer::maxTextureSize() const
{
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(physicalDevice, &props);
    return props.limits.maxImageDimension2D;
}

// A barrier between the layouts a spectrogram texture goes through
static void spectroBarrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to)
{
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkPipelineStageFlags src, dst;
    if (to == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
        b.srcAccessMask = from == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_SHADER_READ_BIT;
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        src = from == VK_IMAGE_LAYOUT_UNDEFINED ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT
                                                : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        dst = VK_PIPELINE_STAGE_TRANSFER_BIT;
    } else {   // TRANSFER_DST -> SHADER_READ_ONLY
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        src = VK_PIPELINE_STAGE_TRANSFER_BIT;
        dst = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    }
    vkCmdPipelineBarrier(cmd, src, dst, 0, 0, nullptr, 0, nullptr, 1, &b);
}

int VulkanRenderer::createSpectrogram(int w, int h)
{
    if (w <= 0 || h <= 0) return -1;
    int id = 0;
    while (id < (int)spectroTex.size() && spectroTex[id].image) id++;
    if (id == MAX_SPECTROGRAMS) return -1;
    if (id == (int)spectroTex.size()) spectroTex.emplace_back();
    SpectroTex& t = spectroTex[id];
    t.w = w;
    t.h = h;

    createImage2D(w, h, VK_FORMAT_R8_UNORM,
                  VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, t.image, t.memory);
    t.view = createImageView2D(t.image, VK_FORMAT_R8_UNORM);

    VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    da.descriptorPool = spectroDescPool;
    da.descriptorSetCount = 1;
    da.pSetLayouts = &spectroSetLayout;
    if (vkAllocateDescriptorSets(device, &da, &t.set) != VK_SUCCESS)
        throw std::runtime_error("spectrogram descriptor set alloc failed");

    VkDescriptorImageInfo ii{spectroSampler, t.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet wds{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    wds.dstSet = t.set;
    wds.dstBinding = 0;
    wds.descriptorCount = 1;
    wds.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wds.pImageInfo = &ii;
    vkUpdateDescriptorSets(device, 1, &wds, 0, nullptr);

    // Cleared to zero, ready to sample
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = beginSingleTimeCommands(device, graphicsFamily, pool);
    spectroBarrier(cmd, t.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearColorValue zero{};
    VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cmd, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &range);
    spectroBarrier(cmd, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    endSingleTimeCommands(device, cmd, graphicsQueue, pool);
    return id;
}

void VulkanRenderer::freeSpectroStaging()
{
    if (!spectroStaging) return;
    vkUnmapMemory(device, spectroStagingMem);
    vkDestroyBuffer(device, spectroStaging, nullptr);
    vkFreeMemory(device, spectroStagingMem, nullptr);
    spectroStaging = VK_NULL_HANDLE;
    spectroStagingMem = VK_NULL_HANDLE;
    spectroStagingMapped = nullptr;
    spectroStagingSize = 0;
}

void VulkanRenderer::updateSpectrogram(int id, int x, int w, const uint8_t* data, size_t pitch)
{
    if (id < 0 || id >= (int)spectroTex.size() || !spectroTex[id].image) return;
    SpectroTex& t = spectroTex[id];
    x = std::max(x, 0);
    w = std::min(w, t.w - x);
    if (w <= 0) return;

    // Rows packed w bytes apart
    VkDeviceSize size = (VkDeviceSize)w * t.h;
    if (size > spectroStagingSize) {
        freeSpectroStaging();
        VkDeviceSize cap = std::max<VkDeviceSize>(size, 1 << 20);
        createVulkanBuffer(device, physicalDevice, cap, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                           spectroStaging, spectroStagingMem, &spectroStagingMapped);
        spectroStagingSize = cap;
    }
    uint8_t* dst = (uint8_t*)spectroStagingMapped;
    for (int r = 0; r < t.h; r++) memcpy(dst + (size_t)r * w, data + (size_t)r * pitch, (size_t)w);

    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = beginSingleTimeCommands(device, graphicsFamily, pool);
    spectroBarrier(cmd, t.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageOffset = {x, 0, 0};
    region.imageExtent = {(uint32_t)w, (uint32_t)t.h, 1};
    vkCmdCopyBufferToImage(cmd, spectroStaging, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    spectroBarrier(cmd, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    endSingleTimeCommands(device, cmd, graphicsQueue, pool);
}

void VulkanRenderer::destroySpectrogram(int id)
{
    if (id < 0 || id >= (int)spectroTex.size() || !spectroTex[id].image) return;
    vkDeviceWaitIdle(device);
    SpectroTex& t = spectroTex[id];
    vkFreeDescriptorSets(device, spectroDescPool, 1, &t.set);
    vkDestroyImageView(device, t.view, nullptr);
    vkDestroyImage(device, t.image, nullptr);
    vkFreeMemory(device, t.memory, nullptr);
    t = {};
}

void VulkanRenderer::addText(const char* text, float x, float y, float scale, const glm::vec4& colour) {
    texts.emplace_back(text, x, y, scale, colour);
}

void VulkanRenderer::drawFrame(uint32_t canvasX, uint32_t canvasY, uint32_t canvasW, uint32_t canvasH) {
    uint32_t imageIndex;
    vkAcquireNextImageKHR(device, swapchain, UINT64_MAX, imageAvailable, VK_NULL_HANDLE, &imageIndex);

    // --- Rebuild the command buffer every frame ---
    VkCommandBuffer cmd = commandBuffers[imageIndex];

    vkResetCommandPool(device, commandPool, 0);
    VkCommandBufferBeginInfo beginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    vkBeginCommandBuffer(cmd, &beginInfo);

    // // ============================================================
    // // 1) LIMIT DRAWING TO NOTE CANVAS
    // // ============================================================
    // VkRect2D canvasScissor{};
    // canvasScissor.offset = { canvasX, canvasY };
    // canvasScissor.extent = {
    //     (uint32_t)canvasW,
    //     (uint32_t)canvasH
    // };
    // vkCmdSetScissor(cmd, 0, 1, &canvasScissor);

    VkClearValue clearColor = {0.1f, 0.1f, 0.1f, 1.0f};
    VkRenderPassBeginInfo rpInfo{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rpInfo.renderPass = renderPass;
    rpInfo.framebuffer = framebuffers[imageIndex];
    rpInfo.renderArea.offset = {0, 0};
    rpInfo.renderArea.extent = swapchainExtent;
    rpInfo.clearValueCount = 1;
    rpInfo.pClearValues = &clearColor;

    vkCmdBeginRenderPass(cmd, &rpInfo, VK_SUBPASS_CONTENTS_INLINE);

    // ============================================================
    // 2) BLACK BACKGROUND (normal pipeline)
    // ============================================================
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);

    VkViewport viewport{};
    viewport.x = 0;
    viewport.y = 0;
    viewport.width  = (float)swapchainExtent.width;
    viewport.height = (float)swapchainExtent.height;
    viewport.minDepth = 0.0f;
    viewport.maxDepth = 1.0f;

    VkRect2D scissor{};
    scissor.offset = {0, 0};
    scissor.extent = swapchainExtent;

    vkCmdSetViewport(cmd, 0, 1, &viewport);
    vkCmdSetScissor(cmd, 0, 1, &scissor);

    float x0 = ((float)canvasX / swapchainExtent.width) * 2.0f - 1.0f;
    float x1 = ((float)(canvasX + canvasW) / swapchainExtent.width) * 2.0f - 1.0f;
    float y0 = ((float)canvasY / swapchainExtent.height) * (-2.0f) + 1.0f;
    float y1 = ((float)(canvasY + canvasH) / swapchainExtent.height) * (-2.0f) + 1.0f;

    // printf("x, y: (%f, %f, %f, %f)\n", x0, x1, y0, y1);
    // printf("canvas: (%d, %d, %d,%d)\n", canvasX, canvasY, canvasW, canvasH);

    (void)x0; (void)x1; (void)y0; (void)y1;

    // The spectrogram quads, six vertices each; texture coordinates go in the colour
    {
        std::vector<Vertex> quads;
        quads.reserve(spectroQuads.size() * 6);
        for (const SpectroQuad& q : spectroQuads) {
            float ax = normaliseX(q.x0), bx = normaliseX(q.x1);
            float ay = normaliseY(q.y0), by = normaliseY(q.y1);
            quads.insert(quads.end(), {
                {{ax, ay}, {q.u0, q.v0, 0}}, {{bx, ay}, {q.u1, q.v0, 0}}, {{bx, by}, {q.u1, q.v1, 0}},
                {{bx, by}, {q.u1, q.v1, 0}}, {{ax, by}, {q.u0, q.v1, 0}}, {{ax, ay}, {q.u0, q.v0, 0}},
            });
        }
        if (!quads.empty()) updateTransientVertexBuffer(quads.data(), quads.size() * sizeof(Vertex));
    }
    VkBuffer buffers[] = { transientQuadBuffer };
    VkDeviceSize offsets[] = {0};

    // ============================================================
    // 3) LAYERS
    // Each layer draws its rects, then its text, before the next
    // layer starts — so a later layer covers earlier text too.
    // ============================================================
    std::vector<LayerStart> starts;
    starts.push_back({0, 0});
    for (const auto& ls : layerStarts) starts.push_back(ls);
    const size_t layerCount = starts.size();

    // Stage all text once, remembering where each layer's glyphs begin.
    // textVertStart[L] .. textVertStart[L+1] are layer L's text vertices.
    textRenderer.beginTextSubmission();
    std::vector<uint32_t> textVertStart(layerCount + 1, 0);
    {
        size_t layer = 0;
        for (size_t i = 0; i < texts.size(); ++i) {
            while (layer + 1 < layerCount && i >= starts[layer + 1].text)
                textVertStart[++layer] = (uint32_t)textRenderer.stagedVertexCount();
            const Text& t = texts[i];
            textRenderer.addText(t.text, t.x, t.y, t.size, t.colour, cmd);
        }
        while (layer < layerCount)
            textVertStart[++layer] = (uint32_t)textRenderer.stagedVertexCount();
    }
    textRenderer.uploadStaged();
    texts.clear();

    VkBuffer rectBuffers[] = { vertexBuffer };
    auto drawRects = [&](size_t first, size_t end) {
        if (end <= first) return;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        vkCmdBindVertexBuffers(cmd, 0, 1, rectBuffers, offsets);
        vkCmdDraw(cmd, (uint32_t)(end - first), 1, (uint32_t)first, 0);
    };

    for (size_t L = 0; L < layerCount; ++L) {
        size_t vBegin = std::min(starts[L].vertex, vertices.size());
        size_t vEnd   = (L + 1 < layerCount) ? std::min(starts[L + 1].vertex, vertices.size())
                                             : vertices.size();

        // Spectrogram quads go between the rects added before and after their mark
        const bool lastLayer = L + 1 == layerCount;
        size_t drawn = vBegin;
        for (size_t qi = 0; qi < spectroQuads.size(); qi++) {
            const SpectroQuad& q = spectroQuads[qi];
            if (q.mark < vBegin || (q.mark >= vEnd && !lastLayer)) continue;
            size_t split = std::min(q.mark, vEnd);
            drawRects(drawn, split);
            drawn = std::max(drawn, split);

            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, spectroPipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, spectroPipelineLayout,
                                    0, 1, &spectroTex[q.tex].set, 0, nullptr);
            float params[4] = { q.opacity, 0.0f, 0.0f, 0.0f };
            vkCmdPushConstants(cmd, spectroPipelineLayout, VK_SHADER_STAGE_FRAGMENT_BIT,
                               0, sizeof(params), params);
            vkCmdBindVertexBuffers(cmd, 0, 1, buffers, offsets);
            vkCmdDraw(cmd, 6, 1, (uint32_t)(qi * 6), 0);
        }
        drawRects(drawn, vEnd);

        textRenderer.drawStaged(cmd, textVertStart[L], textVertStart[L + 1] - textVertStart[L]);
    }
    layerStarts.clear();
    spectroQuads.clear();   // set again by the next frame's drawing

    vkCmdEndRenderPass(cmd);
    vkEndCommandBuffer(cmd);

    // --- Submit ---
    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.waitSemaphoreCount = 1;
    submit.pWaitSemaphores = &imageAvailable;
    submit.pWaitDstStageMask = &waitStage;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cmd;
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores = &renderFinished;
    vkQueueSubmit(graphicsQueue, 1, &submit, VK_NULL_HANDLE);

    VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    present.waitSemaphoreCount = 1;
    present.pWaitSemaphores = &renderFinished;
    present.swapchainCount = 1;
    present.pSwapchains = &swapchain;
    present.pImageIndices = &imageIndex;
    vkQueuePresentKHR(graphicsQueue, &present);

    vkQueueWaitIdle(graphicsQueue);
}


VkShaderModule VulkanRenderer::loadShaderModule(const std::string& path) {
    auto code = readFile(path);
    VkShaderModuleCreateInfo createInfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    createInfo.codeSize = code.size();
    createInfo.pCode = reinterpret_cast<const uint32_t*>(code.data());
    VkShaderModule shaderModule;
    if (vkCreateShaderModule(device, &createInfo, nullptr, &shaderModule) != VK_SUCCESS)
        throw std::runtime_error("failed to create shader module");
    return shaderModule;
}
