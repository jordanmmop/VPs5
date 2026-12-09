#include "gpu/VulkanGpu.h"

#include <algorithm>
#include <array>
#include <bit>
#include <map>
#include <span>
#include <chrono>
#include <functional>
#include <cstring>
#include <format>
#include <stdexcept>

#if PS5V_HAS_VULKAN
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include "gpu/shaders/generated/triangle.vert.h"
#include "gpu/shaders/generated/triangle_flat.frag.h"
#include "gpu/shaders/generated/triangle_smooth.frag.h"
#include "gpu/shaders/generated/program.vert.h"
#include "gpu/SpirvShader.h"
#include "gpu/rdna/RdnaShader.h"
#endif

namespace ps5v::gpu {

#if !PS5V_HAS_VULKAN

struct VulkanGpu::Impl {};
VulkanGpu::VulkanGpu() = default;
VulkanGpu::~VulkanGpu() = default;
Result<std::unique_ptr<VulkanGpu>> VulkanGpu::create() {
    return Result<std::unique_ptr<VulkanGpu>>::fail("PS5 Virtual a ete compile sans Vulkan (PS5V_WITH_VULKAN=OFF)");
}
std::string VulkanGpu::deviceName() const { return {}; }
void VulkanGpu::createSurface(unsigned, uint32_t, uint32_t) {}
void VulkanGpu::clear(unsigned, const Rect&, uint32_t) {}
void VulkanGpu::copy(unsigned, const Rect&, unsigned, uint32_t, uint32_t) {}
void VulkanGpu::upload(unsigned, const Rect&, std::span<const uint8_t>) {}
void VulkanGpu::download(unsigned, const Rect&, std::span<uint8_t>) {}
void VulkanGpu::draw(unsigned, std::span<const Vertex>, Shading) {}
void VulkanGpu::loadProgram(unsigned, const ShaderProgram&) {}
void VulkanGpu::loadRdnaProgram(unsigned, const RdnaProgram&) {}
double VulkanGpu::translationSeconds() const { return 0; }
bool VulkanGpu::exactFma() const { return false; }
bool VulkanGpu::quadOperations() const { return false; }
bool VulkanGpu::clippingStatistics(uint64_t&, uint64_t&) const { return false; }
void VulkanGpu::drawProgram(const ProgramDraw&, std::span<const Vertex>) {}
void VulkanGpu::dispatchRdna(const RdnaDispatch&) {}
void VulkanGpu::drawRdnaPipeline(const RdnaDraw&) {}
void VulkanGpu::finish() {}
std::vector<uint8_t> VulkanGpu::image(unsigned) { return {}; }

#else

namespace {

// Device-level functions used here (loaded through vkGetDeviceProcAddr).
#define PS5V_VK_DEVICE_FUNCTIONS(X)                                                                               \
    X(DestroyDevice) X(GetDeviceQueue) X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers)      \
    X(BeginCommandBuffer) X(EndCommandBuffer) X(ResetCommandBuffer) X(QueueSubmit) X(QueueWaitIdle)              \
    X(DeviceWaitIdle) X(CreateFence) X(DestroyFence) X(WaitForFences) X(ResetFences) X(CreateImage)             \
    X(DestroyImage) X(GetImageMemoryRequirements) X(AllocateMemory) X(FreeMemory) X(BindImageMemory)            \
    X(CreateImageView) X(DestroyImageView) X(CreateRenderPass) X(DestroyRenderPass) X(CreateFramebuffer)       \
    X(DestroyFramebuffer) X(CreateShaderModule) X(DestroyShaderModule) X(CreatePipelineLayout)                  \
    X(DestroyPipelineLayout) X(CreateGraphicsPipelines) X(DestroyPipeline) X(CreateBuffer) X(DestroyBuffer)      \
    X(GetBufferMemoryRequirements) X(BindBufferMemory) X(MapMemory) X(UnmapMemory) X(CmdPipelineBarrier)        \
    X(CmdBeginRenderPass) X(CmdEndRenderPass) X(CmdBindPipeline) X(CmdBindVertexBuffers) X(CmdSetViewport)      \
    X(CmdSetScissor) X(CmdDraw) X(CmdClearAttachments) X(CmdClearColorImage) X(CmdCopyImage)                   \
    X(CmdCopyBufferToImage) X(CmdCopyImageToBuffer) X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout)    \
    X(CreateDescriptorPool) X(DestroyDescriptorPool) X(ResetDescriptorPool) X(AllocateDescriptorSets)           \
    X(UpdateDescriptorSets) X(CmdBindDescriptorSets) X(CmdPushConstants) X(CreateComputePipelines) X(CmdDispatch)  \
    X(CreateQueryPool) X(DestroyQueryPool) X(CmdResetQueryPool) X(CmdBeginQuery) X(CmdEndQuery) X(GetQueryPoolResults) \
    X(CreateSampler) X(DestroySampler)

struct Library {
    void* handle = nullptr;
    Library() {
#if defined(_WIN32)
        handle = reinterpret_cast<void*>(LoadLibraryA("vulkan-1.dll"));
#else
        handle = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!handle) handle = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
#endif
    }
    ~Library() {
        if (!handle) return;
#if defined(_WIN32)
        FreeLibrary(static_cast<HMODULE>(handle));
#else
        dlclose(handle);
#endif
    }
    Library(const Library&) = delete;
    Library& operator=(const Library&) = delete;
    [[nodiscard]] PFN_vkGetInstanceProcAddr entry() const {
#if defined(_WIN32)
        return reinterpret_cast<PFN_vkGetInstanceProcAddr>(
            reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(handle), "vkGetInstanceProcAddr")));
#else
        return reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(handle, "vkGetInstanceProcAddr"));
#endif
    }
};

void check(VkResult r, const char* what) {
    if (r != VK_SUCCESS) throw std::runtime_error(std::format("{} : VkResult {}", what, static_cast<int>(r)));
}

constexpr VkFormat kFormat = VK_FORMAT_R8G8B8A8_UNORM;

// Zero-initialised Vulkan structure with its type.
template <typename T>
T vk(VkStructureType type) {
    T v{};
    v.sType = type;
    return v;
}

}  // namespace

struct VulkanGpu::Impl {
    Library lib;
    PFN_vkGetInstanceProcAddr getInstanceProcAddr = nullptr;
    PFN_vkDestroyInstance destroyInstance = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties getMemoryProperties = nullptr;
#define PS5V_DECLARE(name) PFN_vk##name name = nullptr;
    PS5V_VK_DEVICE_FUNCTIONS(PS5V_DECLARE)
#undef PS5V_DECLARE

    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queueFamily = 0;
    VkPhysicalDeviceMemoryProperties memory{};
    std::string name;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkRenderPass renderPass = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    std::array<VkPipeline, 2> pipelines{};  // flat, smooth
    bool recording = false;
    // PVS pixel shaders (v0.9): textures in set 0, constants and texture sizes in push constants.
    VkDescriptorSetLayout textureLayout = VK_NULL_HANDLE;
    VkPipelineLayout programLayout = VK_NULL_HANDLE;
    // v0.15: the samplers of image_sample* (set 0, bindings 4 to 7), one per state (samplerState), made when needed.
    std::array<VkSampler, 1U << kSamplerBits> samplers{};
    VkSampler sampler(uint32_t state) {
        VkSampler& s = samplers[state & ((1U << kSamplerBits) - 1)];
        if (s) return s;
        auto mode = [](uint32_t m) {
            return m == kAddressRepeat           ? VK_SAMPLER_ADDRESS_MODE_REPEAT
                   : m == kAddressMirroredRepeat ? VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT
                                                 : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;  // 3 (refused by the packets): as the reference
        };
        auto si = vk<VkSamplerCreateInfo>(VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO);
        si.magFilter = si.minFilter = (state & kSamplerBilinear) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        // v0.16: between the levels, and up to the last level of the slot's texture (as the reference).
        si.mipmapMode = (state & kSamplerMipLinear) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        si.addressModeU = mode(samplerAddressU(state));
        si.addressModeV = mode(samplerAddressV(state));
        si.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        si.mipLodBias = 0.0F;
        si.minLod = 0.0F;
        si.maxLod = static_cast<float>(samplerLevels(state) - 1);
        si.unnormalizedCoordinates = VK_FALSE;
        check(CreateSampler(device, &si, nullptr, &s), "vkCreateSampler");
        return s;
    }
    VkDescriptorPool descriptorPool = VK_NULL_HANDLE;
    // Compute shaders (v0.11): 4 buffers = R32ui storage views of surfaces (set 0), 16 words of push constants.
    VkDescriptorSetLayout bufferLayout = VK_NULL_HANDLE;
    VkPipelineLayout computeLayout = VK_NULL_HANDLE;
    bool storageIndexing = false;  // shaderStorageImageArrayDynamicIndexing enabled
    struct ComputePipeline {
        uint64_t key = 0;
        VkPipeline pipeline = VK_NULL_HANDLE;
    };
    std::array<std::vector<ComputePipeline>, kMaxPrograms> computes;  // per group size
    std::array<RdnaProgram, kMaxPrograms> computePrograms;
    // Graphics pipeline (v0.12): set 0 = textures of the pixel shader, set 1 = buffers of the vertex shader,
    // 24 words of push constants (vertex and pixel stages); one pipeline per (vertex, pixel) pair.
    VkDescriptorSetLayout vertexBufferLayout = VK_NULL_HANDLE;
    VkPipelineLayout graphicsLayout = VK_NULL_HANDLE;
    bool statistics = false;  // pipelineStatisticsQuery enabled (v0.13)
    std::array<RdnaProgram, kMaxPrograms> graphicsPrograms;
    std::map<uint64_t, VkPipeline> graphicsPipelines;
    // 3D draws (v0.13): render pass with a D32_SFLOAT depth attachment (a shadow image of each depth surface,
    // synchronized through the arena around the draws) and clipping statistics of the RDNA 2 draws.
    VkRenderPass depthPass = VK_NULL_HANDLE;
    bool depthFormat = false;  // D32_SFLOAT usable as a depth attachment
    bool quadFragment = false;  // v0.17: subgroup quad operations in fragment shaders (Vulkan 1.1)
    VkQueryPool statsPool = VK_NULL_HANDLE;
    static constexpr uint32_t kQueries = 256;  // per batch
    uint32_t queriesUsed = 0;
    uint64_t clipInvocations = 0, clipPrimitives = 0;
    void dropCompute(unsigned id) {
        if (computes[id].empty()) return;
        flush();  // the pipelines may still be used by the batch
        for (const ComputePipeline& c : computes[id]) DestroyPipeline(device, c.pipeline, nullptr);
        computes[id].clear();
    }
    VkShaderModule programVertex = VK_NULL_HANDLE;
    std::array<VkPipeline, kMaxPrograms> programs{};
    std::array<uint64_t, kMaxPrograms> programHash{};
    double translateSeconds = 0;
    bool float64 = false;  // shaderFloat64 enabled
    // Translates (PVS or RDNA 2) and installs the pipeline of program `id`, unless already there.
    void install(unsigned id, uint64_t hash, const std::function<std::vector<uint32_t>()>& translate);
    struct Dummy {  // 1x1 transparent black image bound to empty texture slots
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkImageView storageView = VK_NULL_HANDLE;  // R32ui, bound to empty buffer slots (v0.11)
    } dummy;

    struct Surface {
        uint32_t width = 0, height = 0;
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkImageView storageView = VK_NULL_HANDLE;  // R32ui view: the surface as a buffer of words (v0.11)
        VkFramebuffer framebuffer = VK_NULL_HANDLE;
        // As a depth surface (v0.13): its D32_SFLOAT shadow image; as a target: one framebuffer per depth surface.
        VkImage depthImage = VK_NULL_HANDLE;
        VkDeviceMemory depthMemory = VK_NULL_HANDLE;
        VkImageView depthView = VK_NULL_HANDLE;
        std::array<VkFramebuffer, kMaxSurfaces> withDepth{};
    };
    std::array<Surface, kMaxSurfaces> surfaces{};
    // v0.16: the mipmapped textures, one image of `levels` levels per (surface, levels), refilled from the levels
    // stacked in the surface at every draw that samples it (docs/gpu-rdna.md section 15).
    struct MipImage {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
    };
    std::map<std::pair<unsigned, uint32_t>, MipImage> mipImages;
    void dropMipImages(unsigned id) {
        for (auto it = mipImages.begin(); it != mipImages.end();) {
            if (it->first.first != id) {
                ++it;
                continue;
            }
            DestroyImageView(device, it->second.view, nullptr);
            DestroyImage(device, it->second.image, nullptr);
            FreeMemory(device, it->second.memory, nullptr);
            it = mipImages.erase(it);
        }
    }
    // The view of the levels of surface id (created at first use), copied from the surface now.
    VkImageView mipView(unsigned id, uint32_t levels) {
        const Surface& s = surfaces[id];
        const uint32_t w0 = s.width, h0 = mipBaseHeight(s.height, levels);
        MipImage& m = mipImages[{id, levels}];
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1};
        if (!m.image) {
            auto ii = vk<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
            ii.imageType = VK_IMAGE_TYPE_2D;
            ii.format = kFormat;
            ii.extent = {w0, h0, 1};
            ii.mipLevels = levels;
            ii.arrayLayers = 1;
            ii.samples = VK_SAMPLE_COUNT_1_BIT;
            ii.tiling = VK_IMAGE_TILING_OPTIMAL;
            ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            check(CreateImage(device, &ii, nullptr, &m.image), "vkCreateImage (niveaux)");
            VkMemoryRequirements req{};
            GetImageMemoryRequirements(device, m.image, &req);
            auto mai = vk<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
            mai.allocationSize = req.size;
            mai.memoryTypeIndex = memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            check(AllocateMemory(device, &mai, nullptr, &m.memory), "vkAllocateMemory (niveaux)");
            check(BindImageMemory(device, m.image, m.memory, 0), "vkBindImageMemory (niveaux)");
            auto vi = vk<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
            vi.image = m.image;
            vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vi.format = kFormat;
            vi.subresourceRange = range;
            check(CreateImageView(device, &vi, nullptr, &m.view), "vkCreateImageView (niveaux)");
            barrier();
            auto ib = vk<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
            ib.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            ib.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            ib.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            ib.image = m.image;
            ib.subresourceRange = range;
            CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &ib);
        }
        barrier();
        std::vector<VkImageCopy> copies(levels);
        for (uint32_t l = 0; l < levels; ++l) {
            VkImageCopy& c = copies[l];
            c.srcSubresource = layers();
            c.srcOffset = {0, static_cast<int32_t>(mipLevelY(h0, l)), 0};
            c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, 1};
            c.extent = {mipLevelSize(w0, l), mipLevelSize(h0, l), 1};
        }
        CmdCopyImage(cmd, s.image, VK_IMAGE_LAYOUT_GENERAL, m.image, VK_IMAGE_LAYOUT_GENERAL, levels, copies.data());
        return m.view;
    }

    // Host-visible buffer for vertices, uploads and downloads of one batch.
    VkBuffer arena = VK_NULL_HANDLE;
    VkDeviceMemory arenaMemory = VK_NULL_HANDLE;
    uint8_t* arenaData = nullptr;
    VkDeviceSize arenaSize = 0, arenaUsed = 0;

    ~Impl() {
        if (device) {
            DeviceWaitIdle(device);
            for (Surface& s : surfaces) destroySurface(s);
            for (unsigned id = 0; id < kMaxSurfaces; ++id) dropMipImages(id);
            destroyArena();
            if (statsPool) DestroyQueryPool(device, statsPool, nullptr);
            if (depthPass) DestroyRenderPass(device, depthPass, nullptr);
            for (const auto& [key, f] : targetFramebuffers) DestroyFramebuffer(device, f, nullptr);
            for (const auto& [key, pass] : targetPasses) DestroyRenderPass(device, pass, nullptr);
            for (VkPipeline p : programs) {
                if (p) DestroyPipeline(device, p, nullptr);
            }
            for (auto& list : computes) {
                for (const ComputePipeline& c : list) DestroyPipeline(device, c.pipeline, nullptr);
            }
            if (computeLayout) DestroyPipelineLayout(device, computeLayout, nullptr);
            for (const auto& [key, pipe] : graphicsPipelines) DestroyPipeline(device, pipe, nullptr);
            if (graphicsLayout) DestroyPipelineLayout(device, graphicsLayout, nullptr);
            if (vertexBufferLayout) DestroyDescriptorSetLayout(device, vertexBufferLayout, nullptr);
            if (bufferLayout) DestroyDescriptorSetLayout(device, bufferLayout, nullptr);
            if (dummy.storageView) DestroyImageView(device, dummy.storageView, nullptr);
            if (programVertex) DestroyShaderModule(device, programVertex, nullptr);
            if (descriptorPool) DestroyDescriptorPool(device, descriptorPool, nullptr);
            if (programLayout) DestroyPipelineLayout(device, programLayout, nullptr);
            if (textureLayout) DestroyDescriptorSetLayout(device, textureLayout, nullptr);
            for (VkSampler smp : samplers) {
                if (smp) DestroySampler(device, smp, nullptr);
            }
            if (dummy.view) DestroyImageView(device, dummy.view, nullptr);
            if (dummy.image) DestroyImage(device, dummy.image, nullptr);
            if (dummy.memory) FreeMemory(device, dummy.memory, nullptr);
            for (VkPipeline p : pipelines) {
                if (p) DestroyPipeline(device, p, nullptr);
            }
            if (layout) DestroyPipelineLayout(device, layout, nullptr);
            if (renderPass) DestroyRenderPass(device, renderPass, nullptr);
            if (fence) DestroyFence(device, fence, nullptr);
            if (pool) DestroyCommandPool(device, pool, nullptr);
            DestroyDevice(device, nullptr);
        }
        if (instance && destroyInstance) destroyInstance(instance, nullptr);
    }

    void destroySurface(Surface& s) {
        if (s.framebuffer) DestroyFramebuffer(device, s.framebuffer, nullptr);
        for (VkFramebuffer f : s.withDepth) {
            if (f) DestroyFramebuffer(device, f, nullptr);
        }
        if (s.depthView) DestroyImageView(device, s.depthView, nullptr);
        if (s.depthImage) DestroyImage(device, s.depthImage, nullptr);
        if (s.depthMemory) FreeMemory(device, s.depthMemory, nullptr);
        if (s.view) DestroyImageView(device, s.view, nullptr);
        if (s.storageView) DestroyImageView(device, s.storageView, nullptr);
        if (s.image) DestroyImage(device, s.image, nullptr);
        if (s.memory) FreeMemory(device, s.memory, nullptr);
        s = Surface{};
    }
    void destroyArena() {
        if (arena) DestroyBuffer(device, arena, nullptr);
        if (arenaMemory) FreeMemory(device, arenaMemory, nullptr);
        arena = VK_NULL_HANDLE;
        arenaMemory = VK_NULL_HANDLE;
        arenaData = nullptr;
        arenaSize = arenaUsed = 0;
    }

    uint32_t memoryType(uint32_t bits, VkMemoryPropertyFlags want) const {
        for (uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
            if ((bits & (1U << i)) && (memory.memoryTypes[i].propertyFlags & want) == want) return i;
        }
        throw std::runtime_error("aucun type de memoire Vulkan adapte");
    }

    // --- initialisation ---------------------------------------------------------------------------
    std::string init() {
        if (!lib.handle) return "chargeur Vulkan introuvable (libvulkan / vulkan-1.dll)";
        getInstanceProcAddr = lib.entry();
        if (!getInstanceProcAddr) return "vkGetInstanceProcAddr introuvable";
        auto createInstance =
            reinterpret_cast<PFN_vkCreateInstance>(getInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance"));
        if (!createInstance) return "vkCreateInstance introuvable";
        auto app = vk<VkApplicationInfo>(VK_STRUCTURE_TYPE_APPLICATION_INFO);
        app.pApplicationName = "PS5 Virtual - commandes graphiques";
        // v0.17: Vulkan 1.1 when the loader has it (SPIR-V 1.3 and the subgroup quad operations), else 1.0.
        uint32_t loaderVersion = VK_API_VERSION_1_0;
        if (auto ev = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(getInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceVersion"))) {
            if (ev(&loaderVersion) != VK_SUCCESS) loaderVersion = VK_API_VERSION_1_0;
        }
        app.apiVersion = loaderVersion >= VK_API_VERSION_1_1 ? VK_API_VERSION_1_1 : VK_API_VERSION_1_0;
        auto ici = vk<VkInstanceCreateInfo>(VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
        ici.pApplicationInfo = &app;
        if (createInstance(&ici, nullptr, &instance) != VK_SUCCESS) return "creation de l'instance Vulkan impossible";
        auto load = [this](const char* n) { return getInstanceProcAddr(instance, n); };
        destroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(load("vkDestroyInstance"));
        auto enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(load("vkEnumeratePhysicalDevices"));
        auto properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(load("vkGetPhysicalDeviceProperties"));
        auto queues = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
            load("vkGetPhysicalDeviceQueueFamilyProperties"));
        getMemoryProperties =
            reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(load("vkGetPhysicalDeviceMemoryProperties"));
        auto createDevice = reinterpret_cast<PFN_vkCreateDevice>(load("vkCreateDevice"));
        auto features = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures>(load("vkGetPhysicalDeviceFeatures"));
        auto getDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(load("vkGetDeviceProcAddr"));
        auto formatProperties =
            reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties>(load("vkGetPhysicalDeviceFormatProperties"));
        if (!destroyInstance || !enumerate || !properties || !queues || !getMemoryProperties || !createDevice ||
            !getDeviceProcAddr) {
            return "fonctions d'instance Vulkan manquantes";
        }
        uint32_t count = 0;
        enumerate(instance, &count, nullptr);
        std::vector<VkPhysicalDevice> devices(count);
        enumerate(instance, &count, devices.data());
        if (devices.empty()) return "aucun peripherique Vulkan";
        // Hardware GPUs first (discrete, integrated, virtual), then CPU implementations.
        auto rank = [](VkPhysicalDeviceType t) {
            switch (t) {
                case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return 0;
                case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return 1;
                case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return 2;
                case VK_PHYSICAL_DEVICE_TYPE_CPU: return 3;
                default: return 4;
            }
        };
        int best = -1, bestRank = 99;
        const char* forced = std::getenv("PS5V_GPU_DEVICE");
        for (std::size_t i = 0; i < devices.size(); ++i) {
            VkPhysicalDeviceProperties p{};
            properties(devices[i], &p);
            // Needed for exact coordinates: viewport of 4096 at -2048, 1/16 pixel precision.
            if (p.limits.maxViewportDimensions[0] < 4096 || p.limits.maxViewportDimensions[1] < 4096 ||
                p.limits.viewportBoundsRange[0] > -2048.0F || p.limits.subPixelPrecisionBits < 4 ||
                p.limits.maxImageDimension2D < kMaxDimension) {
                continue;
            }
            uint32_t qn = 0;
            queues(devices[i], &qn, nullptr);
            std::vector<VkQueueFamilyProperties> qf(qn);
            queues(devices[i], &qn, qf.data());
            int family = -1;
            for (uint32_t q = 0; q < qn; ++q) {
                if (qf[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                    family = static_cast<int>(q);
                    break;
                }
            }
            if (family < 0) continue;
            const int r = forced ? (std::atoi(forced) == static_cast<int>(i) ? -1 : 50) : rank(p.deviceType);
            if (r < bestRank) {
                bestRank = r;
                best = static_cast<int>(i);
                queueFamily = static_cast<uint32_t>(family);
                name = std::format("{} (peripherique {}, pilote {})", p.deviceName, i,
                                   std::format("{}.{}.{}", VK_API_VERSION_MAJOR(p.driverVersion),
                                               VK_API_VERSION_MINOR(p.driverVersion), VK_API_VERSION_PATCH(p.driverVersion)));
            }
        }
        if (best < 0) return "aucun peripherique Vulkan graphique avec les limites requises";
        physical = devices[static_cast<std::size_t>(best)];
        getMemoryProperties(physical, &memory);
        // v0.17: quad operations of the subgroups in the fragment stage, on a Vulkan 1.1 instance and device.
        VkPhysicalDeviceProperties chosen{};
        properties(physical, &chosen);
        auto properties2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(load("vkGetPhysicalDeviceProperties2"));
        if (app.apiVersion >= VK_API_VERSION_1_1 && chosen.apiVersion >= VK_API_VERSION_1_1 && properties2 && !std::getenv("PS5V_GPU_NO_QUAD")) {
            auto subgroup = vk<VkPhysicalDeviceSubgroupProperties>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES);
            auto p2 = vk<VkPhysicalDeviceProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2);
            p2.pNext = &subgroup;
            properties2(physical, &p2);
            quadFragment = (subgroup.supportedStages & VK_SHADER_STAGE_FRAGMENT_BIT) &&
                           (subgroup.supportedOperations & VK_SUBGROUP_FEATURE_BASIC_BIT) &&
                           (subgroup.supportedOperations & VK_SUBGROUP_FEATURE_QUAD_BIT);
        }
        const float priority = 1.0F;
        auto qci = vk<VkDeviceQueueCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);
        qci.queueFamilyIndex = queueFamily;
        qci.queueCount = 1;
        qci.pQueuePriorities = &priority;
        auto dci = vk<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        // Doubles, when available: exact fused multiply-add of the RDNA 2 translation (v0.10).
        VkPhysicalDeviceFeatures available{}, enabled{};
        if (features) features(physical, &available);
        if (available.shaderFloat64 && !std::getenv("PS5V_GPU_NO_FLOAT64")) {
            enabled.shaderFloat64 = VK_TRUE;
            float64 = true;
        }
        // Compute shaders (v0.11): the buffer slot of an access comes from a register.
        if (available.shaderStorageImageArrayDynamicIndexing) {
            enabled.shaderStorageImageArrayDynamicIndexing = VK_TRUE;
            storageIndexing = true;
        }
        // 3D draws (v0.13): clipping statistics, and the depth format of the depth surfaces.
        if (available.pipelineStatisticsQuery) {
            enabled.pipelineStatisticsQuery = VK_TRUE;
            statistics = true;
        }
        if (formatProperties) {
            VkFormatProperties fp{};
            formatProperties(physical, VK_FORMAT_D32_SFLOAT, &fp);
            depthFormat = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0;
        }
        dci.pEnabledFeatures = &enabled;
        if (createDevice(physical, &dci, nullptr, &device) != VK_SUCCESS) return "creation du peripherique Vulkan impossible";
#define PS5V_LOAD(fn)                                                                               \
    fn = reinterpret_cast<PFN_vk##fn>(getDeviceProcAddr(device, "vk" #fn));                        \
    if (!fn) return "fonction Vulkan vk" #fn " introuvable";
        PS5V_VK_DEVICE_FUNCTIONS(PS5V_LOAD)
#undef PS5V_LOAD
        try {
            createObjects();
        } catch (const std::exception& e) {
            return e.what();
        }
        return {};
    }

    VkShaderModule shader(const uint32_t* code, std::size_t bytes) {
        auto ci = vk<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
        ci.codeSize = bytes;
        ci.pCode = code;
        VkShaderModule m = VK_NULL_HANDLE;
        check(CreateShaderModule(device, &ci, nullptr, &m), "vkCreateShaderModule");
        return m;
    }

    void createObjects() {
        GetDeviceQueue(device, queueFamily, 0, &queue);
        auto pci = vk<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
        pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pci.queueFamilyIndex = queueFamily;
        check(CreateCommandPool(device, &pci, nullptr, &pool), "vkCreateCommandPool");
        auto ai = vk<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
        ai.commandPool = pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        check(AllocateCommandBuffers(device, &ai, &cmd), "vkAllocateCommandBuffers");
        auto fci = vk<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
        check(CreateFence(device, &fci, nullptr, &fence), "vkCreateFence");

        // One colour attachment kept in GENERAL layout (also used by copies and clears); colour + depth (v0.13).
        renderPass = makePass(1, false);
        depthPass = makePass(1, true);
        if (statistics) {
            auto qpi = vk<VkQueryPoolCreateInfo>(VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO);
            qpi.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS;
            qpi.queryCount = kQueries;
            qpi.pipelineStatistics = VK_QUERY_PIPELINE_STATISTIC_CLIPPING_INVOCATIONS_BIT |
                                     VK_QUERY_PIPELINE_STATISTIC_CLIPPING_PRIMITIVES_BIT;
            check(CreateQueryPool(device, &qpi, nullptr, &statsPool), "vkCreateQueryPool");
        }

        auto pli = vk<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
        check(CreatePipelineLayout(device, &pli, nullptr, &layout), "vkCreatePipelineLayout");

        const VkShaderModule vs = shader(kTriangleVertSpv, sizeof(kTriangleVertSpv));
        const std::array<VkShaderModule, 2> fs = {shader(kTriangleFlatFragSpv, sizeof(kTriangleFlatFragSpv)),
                                                  shader(kTriangleSmoothFragSpv, sizeof(kTriangleSmoothFragSpv))};
        VkVertexInputBindingDescription binding{0, 12, VK_VERTEX_INPUT_RATE_VERTEX};
        const std::array<VkVertexInputAttributeDescription, 2> attrs = {
            VkVertexInputAttributeDescription{0, 0, VK_FORMAT_R32G32_SFLOAT, 0},
            VkVertexInputAttributeDescription{1, 0, VK_FORMAT_R8G8B8A8_UNORM, 8}};
        for (std::size_t i = 0; i < 2; ++i) pipelines[i] = createPipeline(vs, fs[i], binding, attrs, layout);
        DestroyShaderModule(device, vs, nullptr);
        for (VkShaderModule m : fs) DestroyShaderModule(device, m, nullptr);

        // Pixel shaders: 4 sampled images (set 0), 16 words of push constants; v0.15: 4 samplers (bindings 4 to 7,
        // written by the draws of the RDNA 2 graphics pipeline).
        std::array<VkDescriptorSetLayoutBinding, 2 * kTextureSlots> bindings{};
        for (uint32_t k = 0; k < kTextureSlots; ++k) {
            bindings[k] = {k, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
            bindings[kTextureSlots + k] = {kTextureSlots + k, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        }
        auto dli = vk<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
        dli.bindingCount = static_cast<uint32_t>(bindings.size());
        dli.pBindings = bindings.data();
        check(CreateDescriptorSetLayout(device, &dli, nullptr, &textureLayout), "vkCreateDescriptorSetLayout");
        const VkPushConstantRange range{VK_SHADER_STAGE_FRAGMENT_BIT, 0, 64};
        auto ppl = vk<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
        ppl.setLayoutCount = 1;
        ppl.pSetLayouts = &textureLayout;
        ppl.pushConstantRangeCount = 1;
        ppl.pPushConstantRanges = &range;
        check(CreatePipelineLayout(device, &ppl, nullptr, &programLayout), "vkCreatePipelineLayout (shaders)");
        // Compute shaders (v0.11): 4 storage images in one binding, 16 words of push constants.
        const VkDescriptorSetLayoutBinding buffers{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kRdnaBufferSlots,
                                                   VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        auto bli = vk<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
        bli.bindingCount = 1;
        bli.pBindings = &buffers;
        check(CreateDescriptorSetLayout(device, &bli, nullptr, &bufferLayout), "vkCreateDescriptorSetLayout (calcul)");
        const VkPushConstantRange computeRange{VK_SHADER_STAGE_COMPUTE_BIT, 0, 64};
        auto cpl = vk<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
        cpl.setLayoutCount = 1;
        cpl.pSetLayouts = &bufferLayout;
        cpl.pushConstantRangeCount = 1;
        cpl.pPushConstantRanges = &computeRange;
        check(CreatePipelineLayout(device, &cpl, nullptr, &computeLayout), "vkCreatePipelineLayout (calcul)");
        // Vertex shaders: 4 buffers (binding 0) and the index buffer (binding 1, v0.13).
        const std::array<VkDescriptorSetLayoutBinding, 2> vertexBuffers = {
            VkDescriptorSetLayoutBinding{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kRdnaBufferSlots, VK_SHADER_STAGE_VERTEX_BIT, nullptr},
            VkDescriptorSetLayoutBinding{1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr}};
        bli.bindingCount = static_cast<uint32_t>(vertexBuffers.size());
        bli.pBindings = vertexBuffers.data();
        check(CreateDescriptorSetLayout(device, &bli, nullptr, &vertexBufferLayout), "vkCreateDescriptorSetLayout (sommets)");
        const std::array<VkDescriptorSetLayout, 2> graphicsSets = {textureLayout, vertexBufferLayout};
        const VkPushConstantRange graphicsRange{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 112};
        auto gpl = vk<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
        gpl.setLayoutCount = static_cast<uint32_t>(graphicsSets.size());
        gpl.pSetLayouts = graphicsSets.data();
        gpl.pushConstantRangeCount = 1;
        gpl.pPushConstantRanges = &graphicsRange;
        check(CreatePipelineLayout(device, &gpl, nullptr, &graphicsLayout), "vkCreatePipelineLayout (pipeline graphique)");
        const std::array<VkDescriptorPoolSize, 3> poolSizes = {
            VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, kDescriptorSets * kTextureSlots},
            VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_SAMPLER, kDescriptorSets * kTextureSlots},
            VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kDescriptorSets * (kRdnaBufferSlots + 1)}};
        auto dpi = vk<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
        dpi.maxSets = kDescriptorSets;
        dpi.poolSizeCount = static_cast<uint32_t>(poolSizes.size());
        dpi.pPoolSizes = poolSizes.data();
        check(CreateDescriptorPool(device, &dpi, nullptr, &descriptorPool), "vkCreateDescriptorPool");
        programVertex = shader(kProgramVertSpv, sizeof(kProgramVertSpv));
        growArena(4 << 20);
        createDummy();
    }

    static constexpr uint32_t kDescriptorSets = 256;  // per batch (the pool is reset by flush)

    // Render pass of colour targets `mask` (bit k: attachment of location k; the others VK_ATTACHMENT_UNUSED up
    // to the highest) and an optional D32_SFLOAT depth attachment (last), all kept in GENERAL layout, loaded and
    // stored. Mask 1 without depth: renderPass; with depth: depthPass (v0.13); others for DRAW_RDNA_MRT (v0.14).
    VkRenderPass makePass(uint32_t mask, bool depth) {
        VkAttachmentDescription att{};
        att.format = kFormat;
        att.samples = VK_SAMPLE_COUNT_1_BIT;
        att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        att.initialLayout = VK_IMAGE_LAYOUT_GENERAL;
        att.finalLayout = VK_IMAGE_LAYOUT_GENERAL;
        std::vector<VkAttachmentDescription> atts;
        std::vector<VkAttachmentReference> refs;
        for (uint32_t k = 0; k < 32 && (mask >> k) != 0; ++k) {
            if ((mask >> k) & 1) {
                refs.push_back({static_cast<uint32_t>(atts.size()), VK_IMAGE_LAYOUT_GENERAL});
                atts.push_back(att);
            } else {
                refs.push_back({VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_GENERAL});
            }
        }
        VkSubpassDescription sub{};
        sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sub.colorAttachmentCount = static_cast<uint32_t>(refs.size());
        sub.pColorAttachments = refs.data();
        VkAttachmentReference depthRef{static_cast<uint32_t>(atts.size()), VK_IMAGE_LAYOUT_GENERAL};
        if (depth) {
            VkAttachmentDescription d = att;
            d.format = VK_FORMAT_D32_SFLOAT;
            atts.push_back(d);
            sub.pDepthStencilAttachment = &depthRef;
        }
        std::array<VkSubpassDependency, 2> deps{};
        deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
        deps[0].dstSubpass = 0;
        deps[0].srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        deps[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        deps[1].srcSubpass = 0;
        deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
        deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        deps[1].dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        deps[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
                                VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        if (depth) {
            constexpr VkPipelineStageFlags kTests =
                VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
            constexpr VkAccessFlags kDepthAccess =
                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            deps[0].srcStageMask |= kTests;
            deps[0].dstStageMask |= kTests;
            deps[0].srcAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            deps[0].dstAccessMask |= kDepthAccess;
            deps[1].srcStageMask |= kTests;
            deps[1].dstStageMask |= kTests;
            deps[1].srcAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            deps[1].dstAccessMask |= kDepthAccess;
        }
        auto rpi = vk<VkRenderPassCreateInfo>(VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO);
        rpi.attachmentCount = static_cast<uint32_t>(atts.size());
        rpi.pAttachments = atts.data();
        rpi.subpassCount = 1;
        rpi.pSubpasses = &sub;
        rpi.dependencyCount = static_cast<uint32_t>(deps.size());
        rpi.pDependencies = deps.data();
        VkRenderPass pass = VK_NULL_HANDLE;
        check(CreateRenderPass(device, &rpi, nullptr, &pass), "vkCreateRenderPass");
        return pass;
    }
    std::map<uint32_t, VkRenderPass> targetPasses;  // DRAW_RDNA_MRT: key = mask | depth << 8 (v0.14)
    std::map<std::array<uint32_t, kRdnaMaxTargets + 1>, VkFramebuffer> targetFramebuffers;  // targets, depth surface
    VkRenderPass passFor(uint32_t mask, bool depth) {
        if (mask == 1) return depth ? depthPass : renderPass;
        const uint32_t key = mask | (depth ? 1U << 8 : 0U);
        if (auto it = targetPasses.find(key); it != targetPasses.end()) return it->second;
        return targetPasses[key] = makePass(mask, depth);
    }
    void dropFramebuffersOf(uint32_t id) {  // a surface is recreated: framebuffers using it go
        for (auto it = targetFramebuffers.begin(); it != targetFramebuffers.end();) {
            if (std::find(it->first.begin(), it->first.end(), id) != it->first.end()) {
                DestroyFramebuffer(device, it->second, nullptr);
                it = targetFramebuffers.erase(it);
            } else {
                ++it;
            }
        }
    }

    // Depth state and blending: only for the 3D draws (v0.13); a depth state selects the colour + depth render pass.
    struct DrawState {
        bool depth = false, depthTest = false, depthWrite = false, blend = false;
        uint8_t compare = 0;
        uint8_t cull = 0;            // VkCullModeFlags (v0.14)
        bool clockwise = false;      // VkFrontFace (v0.14)
        uint8_t targets = 1;         // colour targets bound (bit k: location k, v0.14)
    };
    VkPipeline createPipeline(VkShaderModule vs, VkShaderModule fs, const VkVertexInputBindingDescription& binding,
                              std::span<const VkVertexInputAttributeDescription> attrs, VkPipelineLayout pipelineLayout,
                              const DrawState* drawState = nullptr) {
        const DrawState state = drawState ? *drawState : DrawState{};
        auto vi = vk<VkPipelineVertexInputStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
        vi.vertexBindingDescriptionCount = attrs.empty() ? 0 : 1;  // none: vertices read by the vertex shader
        vi.pVertexBindingDescriptions = attrs.empty() ? nullptr : &binding;
        vi.vertexAttributeDescriptionCount = static_cast<uint32_t>(attrs.size());
        vi.pVertexAttributeDescriptions = attrs.data();
        auto ia = vk<VkPipelineInputAssemblyStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        auto vp = vk<VkPipelineViewportStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
        vp.viewportCount = 1;
        vp.scissorCount = 1;
        auto rs = vk<VkPipelineRasterizationStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = state.cull;
        rs.frontFace = state.clockwise ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
        rs.lineWidth = 1.0F;
        auto ms = vk<VkPipelineMultisampleStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState blend{};
        blend.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT |
                               VK_COLOR_COMPONENT_A_BIT;
        if (state.blend) {  // colour: source alpha, one minus source alpha; alpha: one, one minus source alpha
            blend.blendEnable = VK_TRUE;
            blend.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
            blend.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            blend.colorBlendOp = VK_BLEND_OP_ADD;
            blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
            blend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            blend.alphaBlendOp = VK_BLEND_OP_ADD;
        }
        auto dss = vk<VkPipelineDepthStencilStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO);
        dss.depthTestEnable = state.depthTest ? VK_TRUE : VK_FALSE;
        dss.depthWriteEnable = state.depthWrite ? VK_TRUE : VK_FALSE;
        dss.depthCompareOp = static_cast<VkCompareOp>(state.compare);
        // One blend state per colour attachment up to the highest target (the same for all of them).
        const std::vector<VkPipelineColorBlendAttachmentState> blends(static_cast<std::size_t>(std::bit_width(unsigned{state.targets})), blend);
        auto cb = vk<VkPipelineColorBlendStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
        cb.attachmentCount = static_cast<uint32_t>(blends.size());
        cb.pAttachments = blends.data();
        const std::array<VkDynamicState, 2> dyn = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        auto ds = vk<VkPipelineDynamicStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO);
        ds.dynamicStateCount = static_cast<uint32_t>(dyn.size());
        ds.pDynamicStates = dyn.data();
        std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
        stages[0] = vk<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = vs;
        stages[0].pName = "main";
        stages[1] = vk<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = fs;
        stages[1].pName = "main";
        auto gp = vk<VkGraphicsPipelineCreateInfo>(VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
        gp.stageCount = static_cast<uint32_t>(stages.size());
        gp.pStages = stages.data();
        gp.pVertexInputState = &vi;
        gp.pInputAssemblyState = &ia;
        gp.pViewportState = &vp;
        gp.pRasterizationState = &rs;
        gp.pMultisampleState = &ms;
        gp.pColorBlendState = &cb;
        gp.pDynamicState = &ds;
        gp.pDepthStencilState = state.depth ? &dss : nullptr;
        gp.layout = pipelineLayout;
        gp.renderPass = passFor(state.targets, state.depth);
        VkPipeline pipeline = VK_NULL_HANDLE;
        check(CreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gp, nullptr, &pipeline), "vkCreateGraphicsPipelines");
        return pipeline;
    }

    void createDummy() {
        auto ii = vk<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = kFormat;
        ii.extent = {1, 1, 1};
        ii.mipLevels = 1;
        ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
        ii.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        check(CreateImage(device, &ii, nullptr, &dummy.image), "vkCreateImage (vide)");
        VkMemoryRequirements req{};
        GetImageMemoryRequirements(device, dummy.image, &req);
        auto mai = vk<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        check(AllocateMemory(device, &mai, nullptr, &dummy.memory), "vkAllocateMemory (vide)");
        check(BindImageMemory(device, dummy.image, dummy.memory, 0), "vkBindImageMemory (vide)");
        auto vi = vk<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
        vi.image = dummy.image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = kFormat;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        check(CreateImageView(device, &vi, nullptr, &dummy.view), "vkCreateImageView (vide)");
        vi.format = VK_FORMAT_R32_UINT;
        check(CreateImageView(device, &vi, nullptr, &dummy.storageView), "vkCreateImageView (vide, R32ui)");
        vi.format = kFormat;
        barrier();
        auto ib = vk<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
        ib.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        ib.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        ib.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ib.image = dummy.image;
        ib.subresourceRange = vi.subresourceRange;
        CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &ib);
        const VkClearColorValue zero{};
        CmdClearColorImage(cmd, dummy.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &vi.subresourceRange);
        flush();
    }

    void growArena(VkDeviceSize need) {
        destroyArena();
        VkDeviceSize size = 4 << 20;
        while (size < need) size *= 2;
        auto bi = vk<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
        bi.size = size;
        bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
        check(CreateBuffer(device, &bi, nullptr, &arena), "vkCreateBuffer");
        VkMemoryRequirements req{};
        GetBufferMemoryRequirements(device, arena, &req);
        auto mai = vk<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
        mai.allocationSize = req.size;
        mai.memoryTypeIndex =
            memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        check(AllocateMemory(device, &mai, nullptr, &arenaMemory), "vkAllocateMemory (tampon)");
        check(BindBufferMemory(device, arena, arenaMemory, 0), "vkBindBufferMemory");
        void* p = nullptr;
        check(MapMemory(device, arenaMemory, 0, size, 0, &p), "vkMapMemory");
        arenaData = static_cast<uint8_t*>(p);
        arenaSize = size;
        arenaUsed = 0;
    }

    // Space in the arena for this batch (the batch is executed first when it is full).
    VkDeviceSize reserve(VkDeviceSize bytes) {
        const VkDeviceSize aligned = (bytes + 15) & ~VkDeviceSize{15};
        if (arenaUsed + aligned > arenaSize) {
            flush();
            if (aligned > arenaSize) growArena(aligned);
        }
        const VkDeviceSize at = arenaUsed;
        arenaUsed += aligned;
        return at;
    }

    // --- recording --------------------------------------------------------------------------------
    void begin() {
        if (recording) return;
        auto bi = vk<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(BeginCommandBuffer(cmd, &bi), "vkBeginCommandBuffer");
        recording = true;
    }
    // Every command sees the effects of the previous ones (simple and safe; not tuned).
    void barrier() {
        begin();
        auto mb = vk<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
        mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0,
                           nullptr, 0, nullptr);
    }
    void flush() {
        if (!recording) return;
        auto mb = vk<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
        mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0,
                           nullptr);
        check(EndCommandBuffer(cmd), "vkEndCommandBuffer");
        recording = false;
        auto si = vk<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        check(QueueSubmit(queue, 1, &si, fence), "vkQueueSubmit");
        check(WaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX), "vkWaitForFences");
        check(ResetFences(device, 1, &fence), "vkResetFences");
        check(ResetCommandBuffer(cmd, 0), "vkResetCommandBuffer");
        check(ResetDescriptorPool(device, descriptorPool, 0), "vkResetDescriptorPool");
        arenaUsed = 0;
        if (queriesUsed) {  // clipping statistics of the batch's RDNA 2 draws (v0.13)
            std::vector<uint64_t> results(2 * std::size_t{queriesUsed});
            check(GetQueryPoolResults(device, statsPool, 0, queriesUsed, results.size() * 8, results.data(), 16,
                                      VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT),
                  "vkGetQueryPoolResults");
            for (uint32_t q = 0; q < queriesUsed; ++q) {
                clipInvocations += results[2 * q];
                clipPrimitives += results[2 * q + 1];
            }
            queriesUsed = 0;
        }
    }

    // Depth surface (v0.13): its D32_SFLOAT shadow image, created on first use, in GENERAL layout.
    void ensureDepth(Surface& s) {
        if (s.depthImage) return;
        if (!depthFormat) throw std::runtime_error("Vulkan : format de profondeur D32_SFLOAT indisponible");
        auto ii = vk<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = VK_FORMAT_D32_SFLOAT;
        ii.extent = {s.width, s.height, 1};
        ii.mipLevels = 1;
        ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        check(CreateImage(device, &ii, nullptr, &s.depthImage), "vkCreateImage (profondeur)");
        VkMemoryRequirements req{};
        GetImageMemoryRequirements(device, s.depthImage, &req);
        auto mai = vk<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        check(AllocateMemory(device, &mai, nullptr, &s.depthMemory), "vkAllocateMemory (profondeur)");
        check(BindImageMemory(device, s.depthImage, s.depthMemory, 0), "vkBindImageMemory (profondeur)");
        auto vi = vk<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
        vi.image = s.depthImage;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = VK_FORMAT_D32_SFLOAT;
        vi.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
        check(CreateImageView(device, &vi, nullptr, &s.depthView), "vkCreateImageView (profondeur)");
        barrier();
        auto ib = vk<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
        ib.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        ib.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        ib.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ib.image = s.depthImage;
        ib.subresourceRange = vi.subresourceRange;
        CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &ib);
    }
    // Copies the depth surface's bytes (one float32 per pixel) into its shadow image, or back.
    void syncDepth(Surface& s, bool toShadow) {
        const VkDeviceSize at = reserve(VkDeviceSize{s.width} * s.height * 4);
        VkBufferImageCopy r{};
        r.bufferOffset = at;
        r.imageSubresource = layers();
        r.imageExtent = {s.width, s.height, 1};
        VkBufferImageCopy d = r;
        d.imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        barrier();
        if (toShadow) {
            CmdCopyImageToBuffer(cmd, s.image, VK_IMAGE_LAYOUT_GENERAL, arena, 1, &r);
            barrier();
            CmdCopyBufferToImage(cmd, arena, s.depthImage, VK_IMAGE_LAYOUT_GENERAL, 1, &d);
        } else {
            CmdCopyImageToBuffer(cmd, s.depthImage, VK_IMAGE_LAYOUT_GENERAL, arena, 1, &d);
            barrier();
            CmdCopyBufferToImage(cmd, arena, s.image, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
        }
    }

    void beginPass(const Surface& s) {
        auto rb = vk<VkRenderPassBeginInfo>(VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO);
        rb.renderPass = renderPass;
        rb.framebuffer = s.framebuffer;
        rb.renderArea = {{0, 0}, {s.width, s.height}};
        CmdBeginRenderPass(cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
    }

    static VkImageSubresourceLayers layers() { return {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}; }
};

VulkanGpu::VulkanGpu() : impl_(std::make_unique<Impl>()) {}
VulkanGpu::~VulkanGpu() = default;

Result<std::unique_ptr<VulkanGpu>> VulkanGpu::create() {
    std::unique_ptr<VulkanGpu> g(new VulkanGpu());
    if (std::string why = g->impl_->init(); !why.empty()) return Result<std::unique_ptr<VulkanGpu>>::fail(why);
    return Result<std::unique_ptr<VulkanGpu>>::ok(std::move(g));
}

std::string VulkanGpu::deviceName() const { return impl_->name; }

void VulkanGpu::createSurface(unsigned id, uint32_t width, uint32_t height) {
    Impl& v = *impl_;
    v.flush();  // the previous image (if any) may still be in use by the batch
    Impl::Surface& s = v.surfaces[id];
    for (Impl::Surface& t : v.surfaces) {  // framebuffers using it as depth surface (v0.13)
        if (t.withDepth[id]) v.DestroyFramebuffer(v.device, t.withDepth[id], nullptr);
        t.withDepth[id] = VK_NULL_HANDLE;
    }
    v.dropFramebuffersOf(id);  // and as one of several targets (v0.14)
    v.dropMipImages(id);       // its levels (v0.16)
    v.destroySurface(s);
    s.width = width;
    s.height = height;
    auto ii = vk<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = kFormat;
    ii.extent = {width, height, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
               VK_IMAGE_USAGE_SAMPLED_BIT |  // also a texture of the pixel shaders (v0.9)
               VK_IMAGE_USAGE_STORAGE_BIT;   // and a buffer of the compute shaders, through an R32ui view (v0.11)
    ii.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    check(v.CreateImage(v.device, &ii, nullptr, &s.image), "vkCreateImage");
    VkMemoryRequirements req{};
    v.GetImageMemoryRequirements(v.device, s.image, &req);
    auto mai = vk<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = v.memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    check(v.AllocateMemory(v.device, &mai, nullptr, &s.memory), "vkAllocateMemory (surface)");
    check(v.BindImageMemory(v.device, s.image, s.memory, 0), "vkBindImageMemory");
    auto vi = vk<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
    vi.image = s.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = kFormat;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    check(v.CreateImageView(v.device, &vi, nullptr, &s.view), "vkCreateImageView");
    vi.format = VK_FORMAT_R32_UINT;
    check(v.CreateImageView(v.device, &vi, nullptr, &s.storageView), "vkCreateImageView (R32ui)");
    vi.format = kFormat;
    auto fi = vk<VkFramebufferCreateInfo>(VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO);
    fi.renderPass = v.renderPass;
    fi.attachmentCount = 1;
    fi.pAttachments = &s.view;
    fi.width = width;
    fi.height = height;
    fi.layers = 1;
    check(v.CreateFramebuffer(v.device, &fi, nullptr, &s.framebuffer), "vkCreateFramebuffer");
    // GENERAL layout for its whole life, filled with 0 like the reference.
    v.barrier();
    auto ib = vk<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
    ib.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    ib.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    ib.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.image = s.image;
    ib.subresourceRange = vi.subresourceRange;
    v.CmdPipelineBarrier(v.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr,
                         1, &ib);
    const VkClearColorValue zero{};
    v.CmdClearColorImage(v.cmd, s.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &vi.subresourceRange);
}

void VulkanGpu::clear(unsigned id, const Rect& r, uint32_t rgba) {
    Impl& v = *impl_;
    const Impl::Surface& s = v.surfaces[id];
    v.barrier();
    v.beginPass(s);
    VkClearAttachment ca{};
    ca.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ca.colorAttachment = 0;
    for (int k = 0; k < 4; ++k) ca.clearValue.color.float32[k] = static_cast<float>((rgba >> (8 * k)) & 0xFF) / 255.0F;
    VkClearRect cr{};
    cr.rect = {{static_cast<int32_t>(r.x), static_cast<int32_t>(r.y)}, {r.w, r.h}};
    cr.layerCount = 1;
    v.CmdClearAttachments(v.cmd, 1, &ca, 1, &cr);
    v.CmdEndRenderPass(v.cmd);
}

void VulkanGpu::copy(unsigned src, const Rect& r, unsigned dst, uint32_t dx, uint32_t dy) {
    Impl& v = *impl_;
    v.barrier();
    VkImageCopy c{};
    c.srcSubresource = Impl::layers();
    c.srcOffset = {static_cast<int32_t>(r.x), static_cast<int32_t>(r.y), 0};
    c.dstSubresource = Impl::layers();
    c.dstOffset = {static_cast<int32_t>(dx), static_cast<int32_t>(dy), 0};
    c.extent = {r.w, r.h, 1};
    v.CmdCopyImage(v.cmd, v.surfaces[src].image, VK_IMAGE_LAYOUT_GENERAL, v.surfaces[dst].image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
}

void VulkanGpu::upload(unsigned id, const Rect& r, std::span<const uint8_t> pixels) {
    Impl& v = *impl_;
    const VkDeviceSize at = v.reserve(pixels.size());
    std::memcpy(v.arenaData + at, pixels.data(), pixels.size());
    v.barrier();
    VkBufferImageCopy c{};
    c.bufferOffset = at;
    c.imageSubresource = Impl::layers();
    c.imageOffset = {static_cast<int32_t>(r.x), static_cast<int32_t>(r.y), 0};
    c.imageExtent = {r.w, r.h, 1};
    v.CmdCopyBufferToImage(v.cmd, v.arena, v.surfaces[id].image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
}

void VulkanGpu::download(unsigned id, const Rect& r, std::span<uint8_t> out) {
    Impl& v = *impl_;
    const VkDeviceSize at = v.reserve(out.size());
    v.barrier();
    VkBufferImageCopy c{};
    c.bufferOffset = at;
    c.imageSubresource = Impl::layers();
    c.imageOffset = {static_cast<int32_t>(r.x), static_cast<int32_t>(r.y), 0};
    c.imageExtent = {r.w, r.h, 1};
    v.CmdCopyImageToBuffer(v.cmd, v.surfaces[id].image, VK_IMAGE_LAYOUT_GENERAL, v.arena, 1, &c);
    const uint8_t* data = v.arenaData;  // flush() keeps the mapping; only the batch offset is reset
    v.flush();
    std::memcpy(out.data(), data + at, out.size());
}

void VulkanGpu::draw(unsigned id, std::span<const Vertex> vertices, Shading shading) {
    Impl& v = *impl_;
    struct HostVertex {
        float x, y;
        uint32_t rgba;
    };
    static_assert(sizeof(HostVertex) == 12);
    const VkDeviceSize bytes = vertices.size() * sizeof(HostVertex);
    const VkDeviceSize at = v.reserve(bytes);
    auto* out = reinterpret_cast<HostVertex*>(v.arenaData + at);
    for (std::size_t i = 0; i < vertices.size(); ++i) {
        // 28.4 fixed point -> float: exact (at most 16 significant bits).
        out[i] = {static_cast<float>(vertices[i].x) / 16.0F, static_cast<float>(vertices[i].y) / 16.0F, vertices[i].rgba};
    }
    const Impl::Surface& s = v.surfaces[id];
    v.barrier();
    v.beginPass(s);
    v.CmdBindPipeline(v.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, v.pipelines[shading == Shading::Smooth ? 1 : 0]);
    const VkViewport viewport{-2048.0F, -2048.0F, 4096.0F, 4096.0F, 0.0F, 1.0F};
    v.CmdSetViewport(v.cmd, 0, 1, &viewport);
    const VkRect2D scissor{{0, 0}, {s.width, s.height}};
    v.CmdSetScissor(v.cmd, 0, 1, &scissor);
    v.CmdBindVertexBuffers(v.cmd, 0, 1, &v.arena, &at);
    v.CmdDraw(v.cmd, static_cast<uint32_t>(vertices.size()), 1, 0, 0);
    v.CmdEndRenderPass(v.cmd);
}

void VulkanGpu::loadProgram(unsigned id, const ShaderProgram& program) {
    impl_->dropCompute(id);
    impl_->install(id, program.hash, [&] { return translateToSpirv(program); });
}

void VulkanGpu::loadRdnaProgram(unsigned id, const RdnaProgram& program) {
    impl_->dropCompute(id);
    if (program.compute) {  // translated at the first dispatch, for its group size (v0.11)
        impl_->computePrograms[id] = program;
        return;
    }
    if (program.vertex || program.pixelExport) {  // translated at the first draw, with its partner (v0.12)
        impl_->graphicsPrograms[id] = program;
        return;
    }
    impl_->install(id, program.hash ^ 0x5244'4E41'5244'4E41ULL ^ (impl_->float64 ? 1U : 0U),
                   [&] { return translateRdnaToSpirv(program, impl_->float64); });
}

void VulkanGpu::Impl::install(unsigned id, uint64_t hash, const std::function<std::vector<uint32_t>()>& translate) {
    Impl& v = *this;
    if (v.programs[id] && v.programHash[id] == hash) return;  // same code: keep the pipeline
    v.flush();  // the previous pipeline may still be used by the batch
    if (v.programs[id]) v.DestroyPipeline(v.device, v.programs[id], nullptr);
    v.programs[id] = VK_NULL_HANDLE;
    const auto t0 = std::chrono::steady_clock::now();
    const std::vector<uint32_t> spirv = translate();
    const VkShaderModule fs = v.shader(spirv.data(), spirv.size() * 4);
    const VkVertexInputBindingDescription binding{0, 16, VK_VERTEX_INPUT_RATE_VERTEX};
    const std::array<VkVertexInputAttributeDescription, 3> attrs = {
        VkVertexInputAttributeDescription{0, 0, VK_FORMAT_R32G32_SFLOAT, 0},
        VkVertexInputAttributeDescription{1, 0, VK_FORMAT_R32_UINT, 8},
        VkVertexInputAttributeDescription{2, 0, VK_FORMAT_R32_UINT, 12}};
    try {
        v.programs[id] = v.createPipeline(v.programVertex, fs, binding, attrs, v.programLayout);
    } catch (...) {
        v.DestroyShaderModule(v.device, fs, nullptr);
        throw;
    }
    v.DestroyShaderModule(v.device, fs, nullptr);
    v.programHash[id] = hash;
    v.translateSeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

void VulkanGpu::drawProgram(const ProgramDraw& d, std::span<const Vertex> vertices) {
    Impl& v = *impl_;
    struct HostVertex {
        float x, y;
        uint32_t rgba, triangle;
    };
    static_assert(sizeof(HostVertex) == 16);
    const VkDeviceSize at = v.reserve(vertices.size() * sizeof(HostVertex));
    auto* out = reinterpret_cast<HostVertex*>(v.arenaData + at);
    for (std::size_t i = 0; i < vertices.size(); ++i) {
        out[i] = {static_cast<float>(vertices[i].x) / 16.0F, static_cast<float>(vertices[i].y) / 16.0F, vertices[i].rgba,
                  static_cast<uint32_t>(i / 3)};
    }
    // Textures of this draw.
    auto dai = vk<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
    dai.descriptorPool = v.descriptorPool;
    dai.descriptorSetCount = 1;
    dai.pSetLayouts = &v.textureLayout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (v.AllocateDescriptorSets(v.device, &dai, &set) != VK_SUCCESS) {
        v.flush();  // pool exhausted by this batch: execute it, the pool is then reset
        check(v.AllocateDescriptorSets(v.device, &dai, &set), "vkAllocateDescriptorSets");
    }
    std::array<VkDescriptorImageInfo, kTextureSlots> images{};
    std::array<uint32_t, 16> push{};
    for (std::size_t k = 0; k < 8; ++k) push[k] = d.constants[k];
    for (unsigned k = 0; k < kTextureSlots; ++k) {
        const bool bound = d.textures[k] != kNoTexture;
        const Impl::Surface* t = bound ? &v.surfaces[d.textures[k]] : nullptr;
        images[k] = {VK_NULL_HANDLE, bound ? t->view : v.dummy.view, VK_IMAGE_LAYOUT_GENERAL};
        push[8 + 2 * k] = bound ? t->width : 0;
        push[9 + 2 * k] = bound ? t->height : 0;
    }
    auto write = vk<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
    write.dstSet = set;
    write.dstBinding = 0;
    write.descriptorCount = kTextureSlots;
    write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    write.pImageInfo = images.data();
    v.UpdateDescriptorSets(v.device, 1, &write, 0, nullptr);

    const Impl::Surface& s = v.surfaces[d.surface];
    v.barrier();
    v.beginPass(s);
    v.CmdBindPipeline(v.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, v.programs[d.program]);
    v.CmdBindDescriptorSets(v.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, v.programLayout, 0, 1, &set, 0, nullptr);
    v.CmdPushConstants(v.cmd, v.programLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), push.data());
    const VkViewport viewport{-2048.0F, -2048.0F, 4096.0F, 4096.0F, 0.0F, 1.0F};
    v.CmdSetViewport(v.cmd, 0, 1, &viewport);
    const VkRect2D scissor{{0, 0}, {s.width, s.height}};
    v.CmdSetScissor(v.cmd, 0, 1, &scissor);
    v.CmdBindVertexBuffers(v.cmd, 0, 1, &v.arena, &at);
    v.CmdDraw(v.cmd, static_cast<uint32_t>(vertices.size()), 1, 0, 0);
    v.CmdEndRenderPass(v.cmd);
}

// Compute dispatch (v0.11): the program translated for this group size (pipelines kept per size), the
// buffers as R32ui storage views of the surfaces.
void VulkanGpu::dispatchRdna(const RdnaDispatch& d) {
    Impl& v = *impl_;
    const RdnaProgram& p = v.computePrograms[d.program];
    if (!v.storageIndexing) {
        throw std::runtime_error("Vulkan : indexation dynamique des images de stockage indisponible (shaders de calcul)");
    }
    const uint64_t key = p.hash ^ (uint64_t{d.size[0]} << 40) ^ (uint64_t{d.size[1]} << 20) ^ d.size[2] ^ (v.float64 ? 1ULL << 63 : 0);
    VkPipeline pipeline = VK_NULL_HANDLE;
    for (const Impl::ComputePipeline& c : v.computes[d.program]) {
        if (c.key == key) pipeline = c.pipeline;
    }
    if (!pipeline) {
        const auto t0 = std::chrono::steady_clock::now();
        const std::vector<uint32_t> spirv = translateRdnaComputeToSpirv(p, d.size, v.float64);
        if (spirv.empty()) throw std::runtime_error("programme de calcul RDNA 2 non traduisible pour ce groupe");
        const VkShaderModule cs = v.shader(spirv.data(), spirv.size() * 4);
        auto ci = vk<VkComputePipelineCreateInfo>(VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO);
        ci.stage = vk<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = cs;
        ci.stage.pName = "main";
        ci.layout = v.computeLayout;
        const VkResult r = v.CreateComputePipelines(v.device, VK_NULL_HANDLE, 1, &ci, nullptr, &pipeline);
        v.DestroyShaderModule(v.device, cs, nullptr);
        check(r, "vkCreateComputePipelines");
        v.computes[d.program].push_back({key, pipeline});
        v.translateSeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    }
    auto dai = vk<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
    dai.descriptorPool = v.descriptorPool;
    dai.descriptorSetCount = 1;
    dai.pSetLayouts = &v.bufferLayout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (v.AllocateDescriptorSets(v.device, &dai, &set) != VK_SUCCESS) {
        v.flush();  // pool exhausted by this batch: execute it, the pool is then reset
        check(v.AllocateDescriptorSets(v.device, &dai, &set), "vkAllocateDescriptorSets (calcul)");
    }
    std::array<VkDescriptorImageInfo, kRdnaBufferSlots> images{};
    std::array<uint32_t, 16> push{};
    for (unsigned k = 0; k < kRdnaBufferSlots; ++k) {
        const bool bound = d.buffers[k] != kNoBuffer;
        const Impl::Surface* t = bound ? &v.surfaces[d.buffers[k]] : nullptr;
        images[k] = {VK_NULL_HANDLE, bound ? t->storageView : v.dummy.storageView, VK_IMAGE_LAYOUT_GENERAL};
        push[k] = bound ? t->width : 1;
        push[4 + k] = bound ? t->width * t->height * 4 : 0;
    }
    auto write = vk<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
    write.dstSet = set;
    write.dstBinding = 0;
    write.descriptorCount = kRdnaBufferSlots;
    write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    write.pImageInfo = images.data();
    v.UpdateDescriptorSets(v.device, 1, &write, 0, nullptr);
    v.barrier();
    v.CmdBindPipeline(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    v.CmdBindDescriptorSets(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, v.computeLayout, 0, 1, &set, 0, nullptr);
    v.CmdPushConstants(v.cmd, v.computeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), push.data());
    v.CmdDispatch(v.cmd, d.groups[0], d.groups[1], d.groups[2]);
}

// Graphics pipeline (v0.12): the vertex and pixel shaders translated together (pipeline kept per pair and draw
// state), no vertex buffer (the vertex shader reads its buffers and, v0.13, its indices), viewport = the surface.
// 3D draws (v0.13): depth surface copied into its D32_SFLOAT shadow image before the draw and back after it.
void VulkanGpu::drawRdnaPipeline(const RdnaDraw& d) {
    Impl& v = *impl_;
    const RdnaProgram& vs = v.graphicsPrograms[d.vertexProgram];
    const RdnaProgram& ps = v.graphicsPrograms[d.pixelProgram];
    if (!v.storageIndexing) throw std::runtime_error("Vulkan : indexation dynamique des images de stockage indisponible");
    if (ps.quadExchange && !v.quadFragment) {
        throw std::runtime_error("Vulkan : shader de pixels avec echanges entre les voies d'un quad, sans operations de quad des "
                                 "sous-groupes en fragment (Vulkan 1.1)");
    }
    Impl::DrawState state;
    state.depth = d.depth != kNoBuffer;
    state.depthTest = d.depthTest;
    state.depthWrite = d.depthWrite;
    state.compare = d.depthCompare;
    state.blend = d.blend;
    state.cull = static_cast<uint8_t>((d.cullFront ? VK_CULL_MODE_FRONT_BIT : 0) | (d.cullBack ? VK_CULL_MODE_BACK_BIT : 0));
    state.clockwise = d.frontClockwise;
    state.targets = static_cast<uint8_t>(d.targetMask());
    const uint64_t stateBits = (state.depth ? 1U : 0U) | (state.depthTest ? 2U : 0U) | (state.depthWrite ? 4U : 0U) |
                               (state.blend ? 8U : 0U) | (uint64_t{state.compare} << 4) | (uint64_t{state.cull} << 8) |
                               (state.clockwise ? 1ULL << 10 : 0ULL) | (uint64_t{state.targets} << 11);
    const uint64_t key = ((vs.hash * 0x9E3779B97F4A7C15ULL) ^ ps.hash ^ (v.float64 ? 1ULL : 0ULL)) * 0x100000001B3ULL ^ stateBits;
    VkPipeline pipeline = VK_NULL_HANDLE;
    if (auto it = v.graphicsPipelines.find(key); it != v.graphicsPipelines.end()) {
        pipeline = it->second;
    } else {
        const auto t0 = std::chrono::steady_clock::now();
        const std::vector<uint32_t> vsCode = translateRdnaGraphicsToSpirv(vs, v.float64);
        const std::vector<uint32_t> psCode = translateRdnaGraphicsToSpirv(ps, v.float64);
        if (vsCode.empty() || psCode.empty()) throw std::runtime_error("pipeline graphique RDNA 2 non traduisible");
        const VkShaderModule vm = v.shader(vsCode.data(), vsCode.size() * 4);
        VkShaderModule fm = VK_NULL_HANDLE;
        try {
            fm = v.shader(psCode.data(), psCode.size() * 4);
            pipeline = v.createPipeline(vm, fm, VkVertexInputBindingDescription{}, {}, v.graphicsLayout, &state);
        } catch (...) {
            v.DestroyShaderModule(v.device, vm, nullptr);
            if (fm) v.DestroyShaderModule(v.device, fm, nullptr);
            throw;
        }
        v.DestroyShaderModule(v.device, vm, nullptr);
        v.DestroyShaderModule(v.device, fm, nullptr);
        v.graphicsPipelines[key] = pipeline;
        v.translateSeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    }
    Impl::Surface& s = v.surfaces[d.surface];
    VkFramebuffer framebuffer = s.framebuffer;
    if (state.depth) v.ensureDepth(v.surfaces[d.depth]);
    if (state.targets != 1) {  // several targets (v0.14): framebuffer per (targets, depth surface)
        std::array<uint32_t, kRdnaMaxTargets + 1> fbKey{};
        std::vector<VkImageView> views;
        for (unsigned k = 0; k < kRdnaMaxTargets; ++k) {
            fbKey[k] = d.target(k);
            if (fbKey[k] != kNoBuffer) views.push_back(v.surfaces[fbKey[k]].view);
        }
        fbKey[kRdnaMaxTargets] = d.depth;
        if (state.depth) views.push_back(v.surfaces[d.depth].depthView);
        auto it = v.targetFramebuffers.find(fbKey);
        if (it == v.targetFramebuffers.end()) {
            auto fi = vk<VkFramebufferCreateInfo>(VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO);
            fi.renderPass = v.passFor(state.targets, state.depth);
            fi.attachmentCount = static_cast<uint32_t>(views.size());
            fi.pAttachments = views.data();
            fi.width = s.width;
            fi.height = s.height;
            fi.layers = 1;
            VkFramebuffer f = VK_NULL_HANDLE;
            check(v.CreateFramebuffer(v.device, &fi, nullptr, &f), "vkCreateFramebuffer (cibles)");
            it = v.targetFramebuffers.emplace(fbKey, f).first;
        }
        framebuffer = it->second;
        if (state.depth) v.syncDepth(v.surfaces[d.depth], true);
    } else if (state.depth) {
        Impl::Surface& ds = v.surfaces[d.depth];
        if (!s.withDepth[d.depth]) {
            const std::array<VkImageView, 2> views = {s.view, ds.depthView};
            auto fi = vk<VkFramebufferCreateInfo>(VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO);
            fi.renderPass = v.depthPass;
            fi.attachmentCount = static_cast<uint32_t>(views.size());
            fi.pAttachments = views.data();
            fi.width = s.width;
            fi.height = s.height;
            fi.layers = 1;
            check(v.CreateFramebuffer(v.device, &fi, nullptr, &s.withDepth[d.depth]), "vkCreateFramebuffer (profondeur)");
        }
        framebuffer = s.withDepth[d.depth];
        v.syncDepth(ds, true);  // before the descriptor sets: a full arena executes the batch (and resets the pool)
    }
    if (v.statistics && v.queriesUsed == Impl::kQueries) v.flush();
    std::array<VkDescriptorSetLayout, 2> layouts = {v.textureLayout, v.vertexBufferLayout};
    auto dai = vk<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
    dai.descriptorPool = v.descriptorPool;
    dai.descriptorSetCount = 2;
    dai.pSetLayouts = layouts.data();
    std::array<VkDescriptorSet, 2> sets{};
    if (v.AllocateDescriptorSets(v.device, &dai, sets.data()) != VK_SUCCESS) {
        v.flush();  // pool exhausted by this batch: execute it, the pool is then reset
        check(v.AllocateDescriptorSets(v.device, &dai, sets.data()), "vkAllocateDescriptorSets (pipeline graphique)");
    }
    std::array<VkDescriptorImageInfo, kTextureSlots> textures{}, samplers{};
    std::array<VkDescriptorImageInfo, kRdnaBufferSlots> buffers{};
    std::array<uint32_t, 28> push{};
    for (unsigned k = 0; k < 8; ++k) push[k] = d.constants[k];
    for (unsigned k = 0; k < kTextureSlots; ++k) {
        const bool bound = d.textures[k] != kNoTexture;
        const Impl::Surface* t = bound ? &v.surfaces[d.textures[k]] : nullptr;
        // v0.16: several levels: an image with its levels (the size given is level 0's).
        const uint32_t levels = bound ? samplerLevels(d.samplers[k]) : 1;
        textures[k] = {VK_NULL_HANDLE, !bound ? v.dummy.view : levels > 1 ? v.mipView(d.textures[k], levels) : t->view, VK_IMAGE_LAYOUT_GENERAL};
        // The sampler of slot k whether or not a texture is bound there: a shader can read the sampler of
        // another slot than its texture's (s[8j+4:8j+7], docs/gpu-rdna.md section 13), as the reference does.
        samplers[k] = {v.sampler(d.samplers[k] & ((1U << kSamplerBits) - 1)), VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
        push[8 + 2 * k] = bound ? t->width : 0;
        push[9 + 2 * k] = bound ? (levels > 1 ? mipBaseHeight(t->height, levels) : t->height) : 0;
    }
    for (unsigned k = 0; k < kRdnaBufferSlots; ++k) {
        const bool bound = d.buffers[k] != kNoBuffer;
        const Impl::Surface* t = bound ? &v.surfaces[d.buffers[k]] : nullptr;
        buffers[k] = {VK_NULL_HANDLE, bound ? t->storageView : v.dummy.storageView, VK_IMAGE_LAYOUT_GENERAL};
        push[16 + k] = bound ? t->width : 1;
        push[20 + k] = bound ? t->width * t->height * 4 : 0;
    }
    const bool indexed = d.indices != kNoBuffer;
    const Impl::Surface* is = indexed ? &v.surfaces[d.indices] : nullptr;
    const VkDescriptorImageInfo indices{VK_NULL_HANDLE, indexed ? is->storageView : v.dummy.storageView, VK_IMAGE_LAYOUT_GENERAL};
    push[24] = indexed ? (d.index32 ? 4 : 2) : 0;
    push[25] = indexed ? d.indexOffset : 0;
    push[26] = indexed ? is->width : 1;
    std::array<VkWriteDescriptorSet, 4> writes{};
    writes[0] = vk<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
    writes[0].dstSet = sets[0];
    writes[0].descriptorCount = kTextureSlots;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    writes[0].pImageInfo = textures.data();
    writes[3] = writes[0];
    writes[3].dstBinding = kTextureSlots;
    writes[3].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    writes[3].pImageInfo = samplers.data();
    writes[1] = vk<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
    writes[1].dstSet = sets[1];
    writes[1].descriptorCount = kRdnaBufferSlots;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[1].pImageInfo = buffers.data();
    writes[2] = writes[1];
    writes[2].dstBinding = 1;
    writes[2].descriptorCount = 1;
    writes[2].pImageInfo = &indices;
    v.UpdateDescriptorSets(v.device, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
    v.barrier();
    if (v.statistics && v.queriesUsed == 0) v.CmdResetQueryPool(v.cmd, v.statsPool, 0, Impl::kQueries);
    auto rb = vk<VkRenderPassBeginInfo>(VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO);
    rb.renderPass = v.passFor(state.targets, state.depth);
    rb.framebuffer = framebuffer;
    rb.renderArea = {{0, 0}, {s.width, s.height}};
    v.CmdBeginRenderPass(v.cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
    if (v.statistics) v.CmdBeginQuery(v.cmd, v.statsPool, v.queriesUsed, 0);
    v.CmdBindPipeline(v.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    v.CmdBindDescriptorSets(v.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, v.graphicsLayout, 0, 2, sets.data(), 0, nullptr);
    v.CmdPushConstants(v.cmd, v.graphicsLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), push.data());
    const VkViewport viewport{0.0F, 0.0F, static_cast<float>(s.width), static_cast<float>(s.height), 0.0F, 1.0F};
    v.CmdSetViewport(v.cmd, 0, 1, &viewport);
    const VkRect2D scissor{{0, 0}, {s.width, s.height}};
    v.CmdSetScissor(v.cmd, 0, 1, &scissor);
    v.CmdDraw(v.cmd, d.count, 1, 0, 0);
    if (v.statistics) v.CmdEndQuery(v.cmd, v.statsPool, v.queriesUsed++);
    v.CmdEndRenderPass(v.cmd);
    if (state.depth && state.depthWrite) v.syncDepth(v.surfaces[d.depth], false);
}

double VulkanGpu::translationSeconds() const { return impl_->translateSeconds; }
bool VulkanGpu::exactFma() const { return impl_->float64; }
bool VulkanGpu::quadOperations() const { return impl_->quadFragment; }
bool VulkanGpu::clippingStatistics(uint64_t& invocations, uint64_t& primitives) const {
    impl_->flush();
    invocations = impl_->clipInvocations;
    primitives = impl_->clipPrimitives;
    return impl_->statistics;
}

void VulkanGpu::finish() { impl_->flush(); }

std::vector<uint8_t> VulkanGpu::image(unsigned id) {
    const Impl::Surface& s = impl_->surfaces[id];
    std::vector<uint8_t> out(std::size_t{s.width} * s.height * 4);
    download(id, Rect{0, 0, s.width, s.height}, out);
    return out;
}

#endif  // PS5V_HAS_VULKAN

}  // namespace ps5v::gpu
