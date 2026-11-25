#include "graphics/qt/VulkanRenderView.h"

#include <QPixmap>
#include <QScreen>
#include <QTimer>
#include <QVBoxLayout>
#include <QVulkanDeviceFunctions>
#include <QVulkanFunctions>

#include <algorithm>
#include <cstdint>
#include <cstring>

#include "core/Logger.h"
#include "graphics/qt/SoftwareRenderView.h"
#include "graphics/shaders/generated/frame.frag.h"
#include "graphics/shaders/generated/frame.vert.h"

namespace ps5v::gfx {

namespace {

struct PushConstants {
    float time;
    int32_t mode;  // 0 = guest framebuffer, 1 = test scene
    float pad0;
    float pad1;
};

const char* resultName(VkResult r) {
    switch (r) {
        case VK_SUCCESS: return "VK_SUCCESS";
        case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
        case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
        case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
        case VK_ERROR_INITIALIZATION_FAILED: return "VK_ERROR_INITIALIZATION_FAILED";
        default: return "VkResult inattendu";
    }
}

}  // namespace

// ============================================================================
// Renderer
// ============================================================================
VulkanFrameRenderer::VulkanFrameRenderer(VulkanDisplayWindow* window) : window_(window) {}

uint32_t VulkanFrameRenderer::findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags flags) const {
    VkPhysicalDeviceMemoryProperties props{};
    window_->vulkanInstance()->functions()->vkGetPhysicalDeviceMemoryProperties(window_->physicalDevice(), &props);
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
        if ((typeBits & (1U << i)) && (props.memoryTypes[i].propertyFlags & flags) == flags) return i;
    }
    return UINT32_MAX;
}

bool VulkanFrameRenderer::createTexture() {
    const int w = VulkanDisplayWindow::kTextureWidth;
    const int h = VulkanDisplayWindow::kTextureHeight;
    VkImageCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = VK_IMAGE_TYPE_2D;
    // B8G8R8A8 matches the guest's 0xAARRGGBB little-endian words.
    ici.format = srgbSwapchain_ ? VK_FORMAT_B8G8R8A8_SRGB : VK_FORMAT_B8G8R8A8_UNORM;
    ici.extent = {static_cast<uint32_t>(w), static_cast<uint32_t>(h), 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (VkResult r = df_->vkCreateImage(dev_, &ici, nullptr, &image_); r != VK_SUCCESS) {
        logError("Vulkan", "vkCreateImage : {}", resultName(r));
        return false;
    }
    VkMemoryRequirements req{};
    df_->vkGetImageMemoryRequirements(dev_, image_, &req);
    const uint32_t type = findMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == UINT32_MAX) {
        logError("Vulkan", "aucun type de memoire compatible pour la texture");
        return false;
    }
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, req.size, type};
    if (df_->vkAllocateMemory(dev_, &mai, nullptr, &imageMemory_) != VK_SUCCESS ||
        df_->vkBindImageMemory(dev_, image_, imageMemory_, 0) != VK_SUCCESS) {
        logError("Vulkan", "allocation memoire de la texture impossible");
        return false;
    }
    VkImageViewCreateInfo vci{};
    vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vci.image = image_;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = ici.format;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (df_->vkCreateImageView(dev_, &vci, nullptr, &imageView_) != VK_SUCCESS) return false;

    // One host-visible staging buffer per in-flight frame: a slot is only
    // rewritten after QVulkanWindow has waited for that frame's fence.
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(w) * h * 4;
    for (int i = 0; i < window_->concurrentFrameCount(); ++i) {
        Staging& s = staging_[static_cast<std::size_t>(i)];
        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = bytes;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        if (df_->vkCreateBuffer(dev_, &bci, nullptr, &s.buffer) != VK_SUCCESS) return false;
        VkMemoryRequirements breq{};
        df_->vkGetBufferMemoryRequirements(dev_, s.buffer, &breq);
        const uint32_t btype = findMemoryType(
            breq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (btype == UINT32_MAX) return false;
        VkMemoryAllocateInfo bmai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, breq.size, btype};
        if (df_->vkAllocateMemory(dev_, &bmai, nullptr, &s.memory) != VK_SUCCESS) return false;
        if (df_->vkBindBufferMemory(dev_, s.buffer, s.memory, 0) != VK_SUCCESS) return false;
        if (df_->vkMapMemory(dev_, s.memory, 0, bytes, 0, &s.mapped) != VK_SUCCESS) return false;
    }

    VkSamplerCreateInfo sci{};
    sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sci.magFilter = VK_FILTER_NEAREST;  // crisp pixels when scaling up
    sci.minFilter = VK_FILTER_NEAREST;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = 0.0f;
    return df_->vkCreateSampler(dev_, &sci, nullptr, &sampler_) == VK_SUCCESS;
}

bool VulkanFrameRenderer::createPipeline() {
    VkDescriptorSetLayoutBinding binding{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT,
                                         nullptr};
    VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 1, &binding};
    if (df_->vkCreateDescriptorSetLayout(dev_, &dslci, nullptr, &setLayout_) != VK_SUCCESS) return false;

    VkPushConstantRange pcr{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(PushConstants)};
    VkPipelineLayoutCreateInfo plci{};
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &setLayout_;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    if (df_->vkCreatePipelineLayout(dev_, &plci, nullptr, &pipelineLayout_) != VK_SUCCESS) return false;

    VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 1, 1, &poolSize};
    if (df_->vkCreateDescriptorPool(dev_, &dpci, nullptr, &descPool_) != VK_SUCCESS) return false;
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, descPool_, 1, &setLayout_};
    if (df_->vkAllocateDescriptorSets(dev_, &dsai, &descSet_) != VK_SUCCESS) return false;
    VkDescriptorImageInfo dii{sampler_, imageView_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet write{};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = descSet_;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &dii;
    df_->vkUpdateDescriptorSets(dev_, 1, &write, 0, nullptr);

    auto makeModule = [this](const uint32_t* code, std::size_t bytes) {
        VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, bytes, code};
        VkShaderModule m = VK_NULL_HANDLE;
        df_->vkCreateShaderModule(dev_, &smci, nullptr, &m);
        return m;
    };
    VkShaderModule vert = makeModule(kFrameVertSpv, sizeof(kFrameVertSpv));
    VkShaderModule frag = makeModule(kFrameFragSpv, sizeof(kFrameFragSpv));
    if (!vert || !frag) return false;

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vert,
                 "main", nullptr};
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, frag,
                 "main", nullptr};
    VkPipelineVertexInputStateCreateInfo vis{};
    vis.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    VkPipelineInputAssemblyStateCreateInfo ias{};
    ias.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ias.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vps{};
    vps.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vps.viewportCount = 1;
    vps.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{};
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{};
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = window_->sampleCountFlagBits();
    VkPipelineDepthStencilStateCreateInfo ds{};  // the default render pass has a depth buffer; unused here
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    VkPipelineColorBlendAttachmentState att{};
    att.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo cb{};
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = 1;
    cb.pAttachments = &att;
    const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dys{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0, 2, dyn};

    VkGraphicsPipelineCreateInfo gpci{};
    gpci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gpci.stageCount = 2;
    gpci.pStages = stages;
    gpci.pVertexInputState = &vis;
    gpci.pInputAssemblyState = &ias;
    gpci.pViewportState = &vps;
    gpci.pRasterizationState = &rs;
    gpci.pMultisampleState = &ms;
    gpci.pDepthStencilState = &ds;
    gpci.pColorBlendState = &cb;
    gpci.pDynamicState = &dys;
    gpci.layout = pipelineLayout_;
    gpci.renderPass = window_->defaultRenderPass();

    VkPipelineCacheCreateInfo pcci{};
    pcci.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
    df_->vkCreatePipelineCache(dev_, &pcci, nullptr, &pipelineCache_);
    const VkResult r = df_->vkCreateGraphicsPipelines(dev_, pipelineCache_, 1, &gpci, nullptr, &pipeline_);
    df_->vkDestroyShaderModule(dev_, vert, nullptr);
    df_->vkDestroyShaderModule(dev_, frag, nullptr);
    if (r != VK_SUCCESS) {
        logError("Vulkan", "vkCreateGraphicsPipelines : {}", resultName(r));
        return false;
    }
    return true;
}

void VulkanFrameRenderer::initResources() {
    dev_ = window_->device();
    df_ = window_->vulkanInstance()->deviceFunctions(dev_);
    const VkFormat swapFormat = window_->colorFormat();
    srgbSwapchain_ = swapFormat == VK_FORMAT_B8G8R8A8_SRGB || swapFormat == VK_FORMAT_R8G8B8A8_SRGB ||
                     swapFormat == VK_FORMAT_A8B8G8R8_SRGB_PACK32;
    ready_ = createTexture() && createPipeline();

    // Timestamp support on the graphics queue family.
    QVulkanFunctions* f = window_->vulkanInstance()->functions();
    uint32_t qCount = 0;
    f->vkGetPhysicalDeviceQueueFamilyProperties(window_->physicalDevice(), &qCount, nullptr);
    std::vector<VkQueueFamilyProperties> families(qCount);
    f->vkGetPhysicalDeviceQueueFamilyProperties(window_->physicalDevice(), &qCount, families.data());
    const uint32_t gfx = window_->graphicsQueueFamilyIndex();
    const VkPhysicalDeviceProperties* props = window_->physicalDeviceProperties();
    if (gfx < qCount && families[gfx].timestampValidBits > 0 && props->limits.timestampPeriod > 0.0f) {
        VkQueryPoolCreateInfo qpci{};
        qpci.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
        qpci.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qpci.queryCount = 2 * QVulkanWindow::MAX_CONCURRENT_FRAME_COUNT;
        timestamps_ = df_->vkCreateQueryPool(dev_, &qpci, nullptr, &queryPool_) == VK_SUCCESS;
        timestampPeriodNs_ = props->limits.timestampPeriod;
        const uint32_t bits = families[gfx].timestampValidBits;
        timestampMask_ = bits >= 64 ? ~uint64_t{0} : ((uint64_t{1} << bits) - 1);
    }
    queryWritten_.fill(false);
    imageInitialised_ = false;

    window_->stats.backend = QStringLiteral("Vulkan");
    window_->stats.device = QString::fromUtf8(props->deviceName);
    if (!ready_) {
        window_->stats.lastError = QStringLiteral("initialisation des ressources Vulkan echouee (voir les logs)");
        emit window_->renderingFailed(window_->stats.lastError);
    }
    logInfo("Vulkan", "rendu initialise sur '{}' (API {}.{}.{}), swapchain {} (format {}), timestamps GPU : {}",
            props->deviceName, VK_API_VERSION_MAJOR(props->apiVersion), VK_API_VERSION_MINOR(props->apiVersion),
            VK_API_VERSION_PATCH(props->apiVersion), srgbSwapchain_ ? "sRGB" : "UNORM", static_cast<int>(swapFormat),
            timestamps_ ? "oui" : "non");
}

void VulkanFrameRenderer::releaseResources() {
    if (!df_) return;
    if (queryPool_) df_->vkDestroyQueryPool(dev_, queryPool_, nullptr);
    if (pipeline_) df_->vkDestroyPipeline(dev_, pipeline_, nullptr);
    if (pipelineCache_) df_->vkDestroyPipelineCache(dev_, pipelineCache_, nullptr);
    if (pipelineLayout_) df_->vkDestroyPipelineLayout(dev_, pipelineLayout_, nullptr);
    if (descPool_) df_->vkDestroyDescriptorPool(dev_, descPool_, nullptr);
    if (setLayout_) df_->vkDestroyDescriptorSetLayout(dev_, setLayout_, nullptr);
    if (sampler_) df_->vkDestroySampler(dev_, sampler_, nullptr);
    if (imageView_) df_->vkDestroyImageView(dev_, imageView_, nullptr);
    if (image_) df_->vkDestroyImage(dev_, image_, nullptr);
    if (imageMemory_) df_->vkFreeMemory(dev_, imageMemory_, nullptr);
    for (Staging& s : staging_) {
        if (s.mapped) df_->vkUnmapMemory(dev_, s.memory);
        if (s.buffer) df_->vkDestroyBuffer(dev_, s.buffer, nullptr);
        if (s.memory) df_->vkFreeMemory(dev_, s.memory, nullptr);
        s = Staging{};
    }
    queryPool_ = VK_NULL_HANDLE;
    pipeline_ = VK_NULL_HANDLE;
    pipelineCache_ = VK_NULL_HANDLE;
    pipelineLayout_ = VK_NULL_HANDLE;
    descPool_ = VK_NULL_HANDLE;
    descSet_ = VK_NULL_HANDLE;
    setLayout_ = VK_NULL_HANDLE;
    sampler_ = VK_NULL_HANDLE;
    imageView_ = VK_NULL_HANDLE;
    image_ = VK_NULL_HANDLE;
    imageMemory_ = VK_NULL_HANDLE;
    timestamps_ = false;
    ready_ = false;
}

void VulkanFrameRenderer::logicalDeviceLost() {
    window_->stats.lastError = QStringLiteral("peripherique Vulkan perdu (VK_ERROR_DEVICE_LOST) : reinitialisation");
    logError("Vulkan", "peripherique logique perdu : Qt va recreer le peripherique et les ressources");
}

void VulkanFrameRenderer::physicalDeviceLost() {
    window_->stats.lastError = QStringLiteral("GPU perdu (pilote reinitialise ou GPU retire)");
    logError("Vulkan", "peripherique physique perdu");
    emit window_->renderingFailed(window_->stats.lastError);
}

void VulkanFrameRenderer::readTimestamps(int slot) {
    if (!timestamps_ || !queryWritten_[static_cast<std::size_t>(slot)]) return;
    uint64_t ts[2] = {0, 0};
    const VkResult r = df_->vkGetQueryPoolResults(dev_, queryPool_, static_cast<uint32_t>(slot * 2), 2, sizeof(ts), ts,
                                                  sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
    if (r == VK_SUCCESS) {
        const uint64_t delta = (ts[1] - ts[0]) & timestampMask_;
        window_->gpuTimes.add(static_cast<double>(delta) * timestampPeriodNs_ / 1e6);
    }
}

void VulkanFrameRenderer::recordUpload(VkCommandBuffer cb, int slot) {
    const int w = VulkanDisplayWindow::kTextureWidth;
    const int h = VulkanDisplayWindow::kTextureHeight;
    VkImageMemoryBarrier toTransfer{};
    toTransfer.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    toTransfer.srcAccessMask = imageInitialised_ ? VK_ACCESS_SHADER_READ_BIT : 0;
    toTransfer.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    toTransfer.oldLayout = imageInitialised_ ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
    toTransfer.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    toTransfer.srcQueueFamilyIndex = toTransfer.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toTransfer.image = image_;
    toTransfer.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    df_->vkCmdPipelineBarrier(cb,
                              imageInitialised_ ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &toTransfer);

    if (slot >= 0) {
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {static_cast<uint32_t>(w), static_cast<uint32_t>(h), 1};
        df_->vkCmdCopyBufferToImage(cb, staging_[static_cast<std::size_t>(slot)].buffer, image_,
                                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    } else {
        // First use without a guest frame: clear to black so the descriptor is valid.
        VkClearColorValue black{{0.0f, 0.0f, 0.0f, 1.0f}};
        VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        df_->vkCmdClearColorImage(cb, image_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
    }

    VkImageMemoryBarrier toShader = toTransfer;
    toShader.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    toShader.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    toShader.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    toShader.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    df_->vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr,
                              0, nullptr, 1, &toShader);
    imageInitialised_ = true;
}

void VulkanFrameRenderer::startNextFrame() {
    QElapsedTimer cpuTimer;
    cpuTimer.start();
    VulkanDisplayWindow& w = *window_;
    const int slot = w.currentFrame();
    VkCommandBuffer cb = w.currentCommandBuffer();

    if (ready_) {
        readTimestamps(slot);
        if (timestamps_) df_->vkCmdResetQueryPool(cb, queryPool_, static_cast<uint32_t>(slot * 2), 2);

        const std::size_t bytes = static_cast<std::size_t>(VulkanDisplayWindow::kTextureWidth) *
                                  VulkanDisplayWindow::kTextureHeight * 4;
        if (w.hasPendingFrame && w.pendingFrame.size() == bytes) {
            std::memcpy(staging_[static_cast<std::size_t>(slot)].mapped, w.pendingFrame.data(), bytes);
            recordUpload(cb, slot);
            w.hasPendingFrame = false;
            ++w.stats.guestFramesUploaded;
        } else if (!imageInitialised_) {
            recordUpload(cb, -1);
        }
        if (timestamps_) df_->vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queryPool_, static_cast<uint32_t>(slot * 2));
    }

    VkClearValue clear[3]{};
    // Letterbox colour #08090E; pre-linearised when the swapchain applies sRGB encoding.
    clear[0].color = srgbSwapchain_ ? VkClearColorValue{{0.0024f, 0.0027f, 0.0044f, 1.0f}}
                                    : VkClearColorValue{{0.031f, 0.035f, 0.055f, 1.0f}};
    clear[1].depthStencil = {1.0f, 0};
    clear[2].color = clear[0].color;
    const QSize size = w.swapChainImageSize();
    VkRenderPassBeginInfo rpb{};
    rpb.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rpb.renderPass = w.defaultRenderPass();
    rpb.framebuffer = w.currentFramebuffer();
    rpb.renderArea.extent = {static_cast<uint32_t>(size.width()), static_cast<uint32_t>(size.height())};
    rpb.clearValueCount = w.sampleCountFlagBits() > VK_SAMPLE_COUNT_1_BIT ? 3U : 2U;
    rpb.pClearValues = clear;
    df_->vkCmdBeginRenderPass(cb, &rpb, VK_SUBPASS_CONTENTS_INLINE);

    if (ready_) {
        // Letterbox to 16:9.
        const double scale = std::min(size.width() / 320.0, size.height() / 180.0);
        const float vw = static_cast<float>(320.0 * scale);
        const float vh = static_cast<float>(180.0 * scale);
        VkViewport vp{(static_cast<float>(size.width()) - vw) / 2.0f, (static_cast<float>(size.height()) - vh) / 2.0f,
                      vw, vh, 0.0f, 1.0f};
        df_->vkCmdSetViewport(cb, 0, 1, &vp);
        VkRect2D sc{{static_cast<int32_t>(vp.x), static_cast<int32_t>(vp.y)},
                    {static_cast<uint32_t>(vw), static_cast<uint32_t>(vh)}};
        df_->vkCmdSetScissor(cb, 0, 1, &sc);
        df_->vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_);
        df_->vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout_, 0, 1, &descSet_, 0, nullptr);
        const PushConstants pc{static_cast<float>(static_cast<double>(w.clock.elapsed()) / 1000.0), w.hasGuestFrame ? 0 : 1, 0.0f, 0.0f};
        df_->vkCmdPushConstants(cb, pipelineLayout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);
        df_->vkCmdDraw(cb, 3, 1, 0, 0);
    }
    df_->vkCmdEndRenderPass(cb);

    if (ready_ && timestamps_) {
        df_->vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queryPool_, static_cast<uint32_t>(slot * 2 + 1));
        queryWritten_[static_cast<std::size_t>(slot)] = true;
    }

    w.recordTimes.add(static_cast<double>(cpuTimer.nsecsElapsed()) / 1e6);
    if (w.stats.framesRendered > 0) w.intervals.add(static_cast<double>(w.sincePresent.nsecsElapsed()) / 1e6);
    w.sincePresent.restart();
    ++w.stats.framesRendered;
    w.frameReady();
    w.requestUpdate();  // continuous rendering, throttled by the swapchain (FIFO / VSync)
}

// ============================================================================
// Window
// ============================================================================
QVulkanWindowRenderer* VulkanDisplayWindow::createRenderer() {
    clock.start();
    sincePresent.start();
    return new VulkanFrameRenderer(this);
}

// ============================================================================
// Widget wrapper
// ============================================================================
VulkanRenderView* VulkanRenderView::create(QWidget* parent, QString* error, const QString& preferredGpu) {
    auto instance = std::make_unique<QVulkanInstance>();
    instance->setApiVersion(QVersionNumber(1, 1));
#ifndef NDEBUG
    // Validation layers in debug builds when installed (Vulkan SDK); silently skipped otherwise.
    if (instance->supportedLayers().contains("VK_LAYER_KHRONOS_validation")) {
        instance->setLayers({"VK_LAYER_KHRONOS_validation"});
    }
#endif
    if (!instance->create()) {
        if (error) *error = QStringLiteral("creation de l'instance Vulkan impossible (code %1) : pilote ou chargeur absent")
                               .arg(static_cast<int>(instance->errorCode()));
        return nullptr;
    }
    return new VulkanRenderView(parent, std::move(instance), preferredGpu);
}

VulkanRenderView::VulkanRenderView(QWidget* parent, std::unique_ptr<QVulkanInstance> instance,
                                   const QString& preferredGpu)
    : QWidget(parent), instance_(std::move(instance)) {
    window_ = new VulkanDisplayWindow;
    window_->setVulkanInstance(instance_.get());
    // Guest pixels are display-referred values: prefer a UNORM swapchain so they
    // are written as-is (QVulkanWindow otherwise takes the surface's first format).
    window_->setPreferredColorFormats({VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_A8B8G8R8_UNORM_PACK32});
    // The GPU named in the configuration, otherwise the discrete GPU with the
    // most dedicated memory, then an integrated one.
    const auto devices = window_->availablePhysicalDevices();
    int best = -1;
    for (int i = 0; i < devices.size() && preferredGpu != QLatin1String("auto"); ++i) {
        if (QString::fromUtf8(devices[i].deviceName) == preferredGpu) best = i;
    }
    if (best < 0 && preferredGpu != QLatin1String("auto")) {
        logWarning("Vulkan", "GPU '{}' introuvable : choix automatique", preferredGpu.toStdString());
    }
    if (best < 0) {
        // Dedicated memory per device (QVulkanWindow enumerates devices in the
        // same order as vkEnumeratePhysicalDevices).
        QVulkanFunctions* f = instance_->functions();
        uint32_t count = 0;
        f->vkEnumeratePhysicalDevices(instance_->vkInstance(), &count, nullptr);
        std::vector<VkPhysicalDevice> physical(count);
        if (count) f->vkEnumeratePhysicalDevices(instance_->vkInstance(), &count, physical.data());
        int bestScore = -1;
        VkDeviceSize bestMemory = 0;
        for (int i = 0; i < devices.size(); ++i) {
            const int score = devices[i].deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU     ? 3
                              : devices[i].deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2
                              : devices[i].deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU    ? 1
                                                                                                 : 0;
            VkDeviceSize memory = 0;
            if (static_cast<std::size_t>(i) < physical.size()) {
                VkPhysicalDeviceMemoryProperties mp{};
                f->vkGetPhysicalDeviceMemoryProperties(physical[static_cast<std::size_t>(i)], &mp);
                for (uint32_t h = 0; h < mp.memoryHeapCount; ++h) {
                    if (mp.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) memory += mp.memoryHeaps[h].size;
                }
            }
            if (score > bestScore || (score == bestScore && memory > bestMemory)) {
                bestScore = score;
                bestMemory = memory;
                best = i;
            }
        }
    }
    if (best >= 0) {
        window_->setPhysicalDeviceIndex(best);
        logInfo("Vulkan", "GPU choisi : {}", devices[best].deviceName);
    }
    window_->pendingFrame.reserve(static_cast<std::size_t>(VulkanDisplayWindow::kTextureWidth) *
                                  VulkanDisplayWindow::kTextureHeight * 4);
    connect(window_, &VulkanDisplayWindow::renderingFailed, this, &VulkanRenderView::renderingFailed);

    QWidget* container = QWidget::createWindowContainer(window_, this);
    container->setMinimumSize(320, 180);
    container->setFocusPolicy(Qt::NoFocus);
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addWidget(container);

    // QVulkanWindow reports initialisation failures only through warnings: if it
    // is still not valid after a while, ask the owner to fall back to software.
    QTimer::singleShot(2500, this, [this] {
        if (window_ && window_->isExposed() && !window_->isValid()) {
            window_->stats.lastError = QStringLiteral("QVulkanWindow n'a pas pu s'initialiser (voir les logs Qt)");
            emit renderingFailed(window_->stats.lastError);
        }
    });
}

VulkanRenderView::~VulkanRenderView() {
    // The window (owned by its container) must be destroyed before the instance.
    const auto children = findChildren<QWidget*>(QString(), Qt::FindDirectChildrenOnly);
    for (QWidget* child : children) delete child;
    window_ = nullptr;
}

void VulkanRenderView::setFrame(const uint8_t* bgra, int width, int height) {
    if (width != VulkanDisplayWindow::kTextureWidth || height != VulkanDisplayWindow::kTextureHeight) return;
    window_->pendingFrame.assign(bgra, bgra + static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4);
    window_->hasPendingFrame = true;
    window_->hasGuestFrame = true;
}

void VulkanRenderView::clearFrame() {
    window_->hasGuestFrame = false;
    window_->hasPendingFrame = false;
}

RenderStats VulkanRenderView::stats() const {
    RenderStats s = window_->stats;
    s.presentIntervalMs = window_->intervals.average();
    s.presentsPerSecond = s.presentIntervalMs > 0 ? 1000.0 / s.presentIntervalMs : 0.0;
    s.cpuRecordMs = window_->recordTimes.average();
    s.gpuFrameMs = window_->gpuTimes.count() ? window_->gpuTimes.average() : -1.0;
    s.showingTestScene = !window_->hasGuestFrame;
    if (s.device.isEmpty()) s.device = QStringLiteral("(initialisation en cours)");
    return s;
}

QImage VulkanRenderView::grabFrame() {
    if (!window_ || !window_->isValid()) return {};
    // Prefer the window system's copy: it is exactly what is on screen. Fall back
    // to QVulkanWindow::grab() (swapchain readback), whose channel order for BGRA
    // swapchains varies between Qt versions.
    if (QScreen* s = window_->screen()) {
        const QPixmap shot = s->grabWindow(window_->winId());
        if (!shot.isNull()) return shot.toImage();
    }
    return window_->supportsGrab() ? window_->grab() : QImage();
}

// ============================================================================
RenderView* createRenderView(RenderBackendChoice choice, QWidget* parent, QString* fallbackReason,
                             const QString& preferredGpu) {
    if (choice != RenderBackendChoice::Software) {
        QString error;
        if (VulkanRenderView* view = VulkanRenderView::create(parent, &error, preferredGpu)) return view;
        logWarning("Rendu", "Vulkan indisponible : {} - utilisation du rendu logiciel", error.toStdString());
        if (fallbackReason) *fallbackReason = error;
    }
    return new SoftwareRenderView(parent);
}

}  // namespace ps5v::gfx
