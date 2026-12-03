#pragma once

#include <optional>
#include <span>
#include <radray/gpu/swap_chain.h>
#include <radray/gpu_impl/backend/vulkan_impl.h>

namespace radray::gpu::vulkan {

struct PresentationFeaturesVulkan {
    VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT Maintenance{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT, nullptr, VK_FALSE};
    VkPhysicalDevicePresentIdFeaturesKHR Id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR, nullptr, VK_FALSE};
    VkPhysicalDevicePresentWaitFeaturesKHR Wait{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR, nullptr, VK_FALSE};
    VkPhysicalDevicePresentId2FeaturesKHR Id2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR, nullptr, VK_FALSE};
    VkPhysicalDevicePresentWait2FeaturesKHR Wait2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_2_FEATURES_KHR, nullptr, VK_FALSE};

    void Enable(VkPhysicalDevice physical, std::span<VkExtensionProperties> available, std::span<const string> instanceExtensions,
                unordered_set<string>& extensions,
                VkPhysicalDeviceFeatures2& enabled) noexcept;
};

class VulkanBinarySemaphoreVulkan final : public VulkanBinarySemaphore {
public:
    explicit VulkanBinarySemaphoreVulkan(unique_ptr<LegacySemaphoreVulkan> native) noexcept;
    bool IsValid() const noexcept override;
    void Destroy() noexcept override;
    void SetDebugName(std::string_view name) noexcept override;
    unique_ptr<LegacySemaphoreVulkan> Native;
};

class SwapChainExtensionVulkan final : public SwapChainExtension {
public:
    explicit SwapChainExtensionVulkan(DeviceVulkan* device) noexcept;
    SwapChainSurfaceSupport QuerySurfaceSupport(CommandQueue* queue, const NativeSurfaceHandle& surface) const noexcept override;
    SwapChainCreateResult CreateSwapChain(const SwapChainDescriptor& desc) noexcept override;

private:
    DeviceVulkan* _device;
};

class SwapChainVulkan final : public SwapChain {
public:
    SwapChainVulkan(DeviceVulkan* device, unique_ptr<SurfaceVulkan> surface, const SwapChainDescriptor& desc) noexcept;
    ~SwapChainVulkan() noexcept override;
    bool IsValid() const noexcept override;
    void Destroy() noexcept override;
    void SetDebugName(std::string_view name) noexcept override;
    uint32_t GetBackBufferCount() const noexcept override;
    SwapChainDescriptor GetDesc() const noexcept override;
    std::optional<DisplayDescriptor> GetDisplayDesc() const noexcept override;
    bool SetHdrMetadata(const HdrMetadataDescriptor& metadata) noexcept override;
    Nullable<unique_ptr<TextureView>> CreateBackBufferView(const TextureViewDescriptor& desc) noexcept override;
    SwapChainPresentResult WaitForPresent(uint64_t presentId, uint64_t timeoutMs) noexcept override;
    SwapChainAcquireResult AcquireNext(Nullable<VulkanBinarySemaphore*> semaphore, uint64_t timeoutMs) noexcept override;
    SwapChainPresentResult Present(Nullable<VulkanBinarySemaphore*> semaphore, uint64_t presentId) noexcept override;
    VkResult Initialize() noexcept;

private:
    VkResult CreateImages(VkFormat format, TextureFormat logicalFormat, VkImageUsageFlags usage) noexcept;
    VkResult AcquirePresentFence(VkFence& fence) noexcept;
    DeviceVulkan* _device;
    unique_ptr<SurfaceVulkan> _surface;
    SwapChainDescriptor _desc;
    VkSwapchainKHR _chain{VK_NULL_HANDLE};
    vector<unique_ptr<ImageVulkan>> _images;
    vector<VkFence> _pendingFences;
    vector<VkFence> _freeFences;
    VkFence _lostFence{VK_NULL_HANDLE};
    bool _hadQueuedPresent{false};
    uint64_t _lastSuccessfulPresentId{0};
    std::optional<uint32_t> _acquired;
    bool _usesWait2{false};
    VkResult _terminal{VK_SUCCESS};
};

std::optional<TextureFormat> SelectSwapChainFormat(SwapChainFormat format, std::span<const VkSurfaceFormatKHR> supported) noexcept;

std::optional<uint32_t> FindPresentFamilyVulkan(const InstanceVulkan& instance, uint32_t physicalDeviceIndex,
                                                const NativeSurfaceHandle& surface, std::optional<QueueType> type,
                                                std::optional<uint32_t> requiredFamily) noexcept;

}  // namespace radray::gpu::vulkan
