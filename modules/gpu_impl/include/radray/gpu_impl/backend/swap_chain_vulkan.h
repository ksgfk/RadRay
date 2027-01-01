#pragma once

#ifdef RADRAY_ENABLE_VULKAN

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include <radray/nullable.h>
#include <radray/types.h>
#include <radray/gpu/types.h>
#include <radray/gpu/vulkan_extension.h>
#include <radray/gpu/swap_chain.h>
#include <radray/gpu_impl/backend/vulkan_impl.h>
#include <vulkan/vulkan.h>

namespace radray::gpu::vulkan {

SwapChainResultCode GetPresentStatus(VkResult result) noexcept;
uint64_t GetFiniteTimeoutNs(uint64_t ms) noexcept;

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
    static Nullable<VulkanBinarySemaphoreVulkan*> From(VulkanBinarySemaphore& semaphore) noexcept;
    explicit VulkanBinarySemaphoreVulkan(unique_ptr<LegacySemaphoreVulkan> native) noexcept;
    bool IsValid() const noexcept override;
    void Destroy() noexcept override;
    void SetDebugName(std::string_view name) noexcept override;
    unique_ptr<LegacySemaphoreVulkan> Native;
};

class SwapChainExtensionVulkan final : public SwapChainExtension {
public:
    explicit SwapChainExtensionVulkan(DeviceVulkan* device) noexcept;
    SwapChainSurfaceSupport QuerySurfaceSupport(CommandQueue* queue, const NativeSurfaceHandle& handle) const noexcept override;
    SwapChainCreateResult CreateSwapChain(const SwapChainDescriptor& desc) noexcept override;

private:
    DeviceVulkan* _device;
};

struct SwapChainImageCountRangeVulkan {
    uint32_t Min{}, Max{};
};

struct SwapChainConfigVulkan {
    uint32_t Width{}, Height{};
    TextureFormat Format{};
    VkColorSpaceKHR ColorSpace{};
    VkImageUsageFlags Usage{};
    VkSurfaceTransformFlagBitsKHR Transform{};
    VkCompositeAlphaFlagBitsKHR Alpha{};
    VkPresentScalingFlagsEXT Scaling{};
    VkPresentGravityFlagsEXT GravityX{}, GravityY{};
    bool Id2{}, Wait2{}, LowLatency{};
    friend bool operator==(const SwapChainConfigVulkan&, const SwapChainConfigVulkan&) noexcept = default;
};

class SwapChainVulkan final : public SwapChain {
public:
    SwapChainVulkan(DeviceVulkan* device, shared_ptr<SurfaceVulkan> surface, const SwapChainDescriptor& desc) noexcept;
    ~SwapChainVulkan() noexcept override;
    bool IsValid() const noexcept override;
    void Destroy() noexcept override;
    void SetDebugName(std::string_view name) noexcept override;
    uint32_t GetBackBufferCount() const noexcept override;
    Nullable<Texture*> GetCurrentBackBuffer() const noexcept override;
    SwapChainAcquireResult Acquire(const SwapChainAcquireDescriptor& desc) noexcept override;
    SwapChainPresentResult Present(const SwapChainPresentDescriptor& desc) noexcept override;
    VkResult Initialize() noexcept;
    static std::optional<bool> QueryHdrSupport(DeviceVulkan& device, const NativeSurfaceHandle& handle,
                                               Nullable<const SwapChainVulkan*> active) noexcept;

    VkResult Resolve(const SwapChainDescriptor& desc, SwapChainConfigVulkan& config, VkPresentModeKHR& mode, SwapChainImageCountRangeVulkan& counts,
                     Nullable<vector<VkPresentModeKHR>*> compatible) const noexcept;
    void ApplyHdrMetadata(const HdrMetadataDescriptor& metadata) noexcept;
    bool SetLatencySleepMode(const LatencySleepMode& mode) noexcept;
    void SetLatencyMarker(uint64_t frameId, LatencyMarker marker) noexcept;
    size_t GetLatencyTimings(std::span<LatencyTimingSample> out) noexcept;
    VkResult CreateImages(VkFormat format, TextureFormat logicalFormat, VkImageUsageFlags usage) noexcept;
    SwapChainPresentResult PresentNative(Nullable<VulkanBinarySemaphoreVulkan*> waitSemaphore, uint64_t presentId, VkFence fence) noexcept;
    bool HasAcquiredImage() const noexcept;
    bool IsRetired() const noexcept;
    bool ReleaseAcquiredImage() noexcept;
    DeviceVulkan* Device;
    SwapChainDescriptor Desc;
    VkSwapchainKHR Chain{VK_NULL_HANDLE};
    SwapChainConfigVulkan Config{};
    uint32_t MinImageCount{};
    VkPresentModeKHR Mode{};
    vector<VkPresentModeKHR> Modes;

private:
    friend class SwapChainExtensionVulkan;
    void Retire() noexcept;
    void ClearAcquiredImage() noexcept;
    shared_ptr<SurfaceVulkan> _surface;
    vector<unique_ptr<ImageVulkan>> _images;
    std::optional<uint32_t> _acquired;
    bool _retired{};
};

std::optional<TextureFormat> SelectSwapChainFormat(SwapChainFormat format, std::span<const VkSurfaceFormatKHR> supported) noexcept;

std::optional<uint32_t> FindPresentFamilyVulkan(const InstanceVulkan& instance, uint32_t physicalIndex,
                                                const NativeSurfaceHandle& handle, std::optional<QueueType> type,
                                                std::optional<uint32_t> requiredFamily) noexcept;

}  // namespace radray::gpu::vulkan

#endif
