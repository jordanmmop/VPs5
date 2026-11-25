#include "graphics/VulkanProbe.h"

#include <format>

#if PS5V_HAS_VULKAN
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#if defined(_WIN32)
#include <windows.h>
#else
#include <dlfcn.h>
#endif
#endif

namespace ps5v::gfx {

#if PS5V_HAS_VULKAN
namespace {

std::string versionString(uint32_t v) {
    return std::format("{}.{}.{}", VK_API_VERSION_MAJOR(v), VK_API_VERSION_MINOR(v), VK_API_VERSION_PATCH(v));
}

std::string deviceTypeName(VkPhysicalDeviceType t) {
    switch (t) {
        case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return "GPU dedie";
        case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return "GPU integre";
        case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return "GPU virtuel";
        case VK_PHYSICAL_DEVICE_TYPE_CPU: return "CPU (rendu logiciel)";
        default: return "autre";
    }
}

class Library {
public:
    Library() {
#if defined(_WIN32)
        handle_ = LoadLibraryA("vulkan-1.dll");
#else
        handle_ = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!handle_) handle_ = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
#endif
    }
    ~Library() {
#if defined(_WIN32)
        if (handle_) FreeLibrary(static_cast<HMODULE>(handle_));
#else
        if (handle_) dlclose(handle_);
#endif
    }
    Library(const Library&) = delete;
    Library& operator=(const Library&) = delete;
    [[nodiscard]] bool loaded() const { return handle_ != nullptr; }
    [[nodiscard]] PFN_vkGetInstanceProcAddr getInstanceProcAddr() const {
#if defined(_WIN32)
        return reinterpret_cast<PFN_vkGetInstanceProcAddr>(
            reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(handle_), "vkGetInstanceProcAddr")));
#else
        return reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(handle_, "vkGetInstanceProcAddr"));
#endif
    }

private:
#if defined(_WIN32)
    void* handle_ = nullptr;
#else
    void* handle_ = nullptr;
#endif
};

}  // namespace
#endif

VulkanProbeResult probeVulkan() {
    VulkanProbeResult r;
#if !PS5V_HAS_VULKAN
    r.error = "PS5 Virtual a ete compile sans prise en charge de Vulkan (PS5V_WITH_VULKAN=OFF).";
    return r;
#else
    r.compiledWithVulkan = true;
    Library lib;
    if (!lib.loaded()) {
        r.error = "chargeur Vulkan introuvable (installez ou mettez a jour le pilote graphique)";
        return r;
    }
    r.loaderFound = true;
    const PFN_vkGetInstanceProcAddr gipa = lib.getInstanceProcAddr();
    if (!gipa) {
        r.error = "vkGetInstanceProcAddr introuvable dans le chargeur Vulkan";
        return r;
    }
    auto enumVersion = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(gipa(nullptr, "vkEnumerateInstanceVersion"));
    uint32_t instanceVersion = VK_API_VERSION_1_0;
    if (enumVersion) enumVersion(&instanceVersion);
    r.instanceVersion = versionString(instanceVersion);

    auto createInstance = reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance"));
    if (!createInstance) {
        r.error = "vkCreateInstance introuvable";
        return r;
    }
    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "PS5 Virtual (sonde)";
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &app;
    VkInstance instance = VK_NULL_HANDLE;
    const VkResult res = createInstance(&ci, nullptr, &instance);
    if (res != VK_SUCCESS) {
        r.error = std::format("vkCreateInstance a echoue (VkResult {})", static_cast<int>(res));
        return r;
    }
    r.instanceCreated = true;

    auto destroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(gipa(instance, "vkDestroyInstance"));
    auto enumDevices = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(gipa(instance, "vkEnumeratePhysicalDevices"));
    auto getProps = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(gipa(instance, "vkGetPhysicalDeviceProperties"));
    auto getMemProps = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
        gipa(instance, "vkGetPhysicalDeviceMemoryProperties"));
    auto getQueueProps = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
        gipa(instance, "vkGetPhysicalDeviceQueueFamilyProperties"));

    if (enumDevices && getProps && getMemProps && getQueueProps) {
        uint32_t count = 0;
        enumDevices(instance, &count, nullptr);
        std::vector<VkPhysicalDevice> devices(count);
        if (count) enumDevices(instance, &count, devices.data());
        for (VkPhysicalDevice d : devices) {
            VkPhysicalDeviceProperties p{};
            getProps(d, &p);
            VkPhysicalDeviceMemoryProperties mp{};
            getMemProps(d, &mp);
            uint32_t qCount = 0;
            getQueueProps(d, &qCount, nullptr);
            std::vector<VkQueueFamilyProperties> queues(qCount);
            if (qCount) getQueueProps(d, &qCount, queues.data());

            VulkanDeviceInfo info;
            info.name = p.deviceName;
            info.type = deviceTypeName(p.deviceType);
            info.rank = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU     ? 3
                        : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2
                        : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU    ? 1
                                                                                  : 0;
            info.vendorId = p.vendorID;
            info.deviceId = p.deviceID;
            info.apiVersion = versionString(p.apiVersion);
            info.driverVersion = std::format("0x{:X}", p.driverVersion);
            for (uint32_t h = 0; h < mp.memoryHeapCount; ++h) {
                if (mp.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) info.deviceLocalMemory += mp.memoryHeaps[h].size;
            }
            for (const auto& q : queues) {
                if ((q.queueFlags & VK_QUEUE_GRAPHICS_BIT) && q.timestampValidBits > 0 &&
                    p.limits.timestampPeriod > 0.0f) {
                    info.supportsTimestamps = true;
                }
            }
            r.devices.push_back(std::move(info));
        }
    } else {
        r.error = "fonctions d'enumeration des peripheriques Vulkan introuvables";
    }
    if (destroyInstance) destroyInstance(instance, nullptr);
    if (r.devices.empty() && r.error.empty()) r.error = "aucun peripherique Vulkan detecte";
    return r;
#endif
}

}  // namespace ps5v::gfx
