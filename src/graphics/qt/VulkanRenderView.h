#pragma once

#include <QElapsedTimer>
#include <QVulkanInstance>
#include <QVulkanWindow>
#include <QWidget>

#include <array>
#include <memory>
#include <vector>

#include "graphics/qt/RenderView.h"

namespace ps5v::gfx {

class VulkanDisplayWindow;

// Draws the guest framebuffer as a texture (or the test scene) with a
// fullscreen triangle. GPU time is measured with timestamp queries when the
// graphics queue supports them.
class VulkanFrameRenderer final : public QVulkanWindowRenderer {
public:
    explicit VulkanFrameRenderer(VulkanDisplayWindow* window);

    void initResources() override;
    void initSwapChainResources() override {}
    void releaseSwapChainResources() override {}
    void releaseResources() override;
    void startNextFrame() override;
    void logicalDeviceLost() override;
    void physicalDeviceLost() override;

private:
    uint32_t findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags flags) const;
    bool createTexture();
    bool createPipeline();
    void recordUpload(VkCommandBuffer cb, int frameSlot);
    void readTimestamps(int frameSlot);

    VulkanDisplayWindow* window_;
    QVulkanDeviceFunctions* df_ = nullptr;
    VkDevice dev_ = VK_NULL_HANDLE;
    bool ready_ = false;

    VkSampler sampler_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout setLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout_ = VK_NULL_HANDLE;
    VkPipelineCache pipelineCache_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    VkDescriptorPool descPool_ = VK_NULL_HANDLE;
    VkDescriptorSet descSet_ = VK_NULL_HANDLE;

    VkImage image_ = VK_NULL_HANDLE;
    VkDeviceMemory imageMemory_ = VK_NULL_HANDLE;
    VkImageView imageView_ = VK_NULL_HANDLE;
    bool imageInitialised_ = false;

    struct Staging {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        void* mapped = nullptr;
    };
    std::array<Staging, QVulkanWindow::MAX_CONCURRENT_FRAME_COUNT> staging_{};

    // True when the swapchain only offered an *_SRGB format: the texture is then
    // created as SRGB too, so guest values round-trip unchanged (no double gamma).
    bool srgbSwapchain_ = false;

    VkQueryPool queryPool_ = VK_NULL_HANDLE;
    bool timestamps_ = false;
    double timestampPeriodNs_ = 1.0;
    uint64_t timestampMask_ = ~uint64_t{0};
    std::array<bool, QVulkanWindow::MAX_CONCURRENT_FRAME_COUNT> queryWritten_{};
};

class VulkanDisplayWindow final : public QVulkanWindow {
    Q_OBJECT
public:
    static constexpr int kTextureWidth = 320;
    static constexpr int kTextureHeight = 180;

    QVulkanWindowRenderer* createRenderer() override;

    // Frame data shared with the renderer (both live on the GUI thread).
    std::vector<uint8_t> pendingFrame;
    bool hasPendingFrame = false;
    bool hasGuestFrame = false;
    QElapsedTimer clock;
    QElapsedTimer sincePresent;
    RenderStats stats;
    FrameStats intervals{120};
    FrameStats recordTimes{120};
    FrameStats gpuTimes{120};

signals:
    void renderingFailed(const QString& reason);
};

// QWidget wrapper (window container) implementing RenderView.
class VulkanRenderView final : public QWidget, public RenderView {
    Q_OBJECT
public:
    // Returns nullptr (with `error`) if no Vulkan instance or device is usable.
    static VulkanRenderView* create(QWidget* parent, QString* error, const QString& preferredGpu);
    ~VulkanRenderView() override;

    QWidget* widget() override { return this; }
    void setFrame(const uint8_t* bgra, int width, int height) override;
    void clearFrame() override;
    [[nodiscard]] RenderStats stats() const override;
    QImage grabFrame() override;

signals:
    void renderingFailed(const QString& reason);

private:
    VulkanRenderView(QWidget* parent, std::unique_ptr<QVulkanInstance> instance, const QString& preferredGpu);
    std::unique_ptr<QVulkanInstance> instance_;
    VulkanDisplayWindow* window_ = nullptr;
};

}  // namespace ps5v::gfx
