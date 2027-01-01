#pragma once

#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>
#include <type_traits>

#include <radray/enum_flags.h>
#include <radray/nullable.h>
#include <radray/types.h>
#include <radray/gpu/types.h>

namespace radray::gpu {

class VulkanBinarySemaphore;

enum class LatencyMarker : uint8_t {
    SimulationStart,
    SimulationEnd,
    RenderSubmitStart,
    RenderSubmitEnd,
    PresentStart,
    PresentEnd,
    InputSample,
    TriggerFlash
};

struct LatencySleepMode {
    bool Enabled{}, Boost{};
    // Independent of Enabled. Zero leaves the frame rate limit to the host or driver settings.
    uint32_t MinimumIntervalUs{};
    friend bool operator==(const LatencySleepMode&, const LatencySleepMode&) noexcept = default;
};

struct LatencyTimingSample {
    uint64_t FrameId{}, InputSampleTimeUs{}, SimulationStartTimeUs{}, SimulationEndTimeUs{};
    uint64_t RenderSubmitStartTimeUs{}, RenderSubmitEndTimeUs{}, PresentStartTimeUs{}, PresentEndTimeUs{};
    uint64_t DriverStartTimeUs{}, DriverEndTimeUs{}, OsRenderQueueStartTimeUs{}, OsRenderQueueEndTimeUs{};
    uint64_t GpuRenderStartTimeUs{}, GpuRenderEndTimeUs{};
};

enum class NativeSurfaceType : int32_t {
    Unknown,
    Win32,   // Display = nullptr,          Handle = HWND
    Metal,   // Display = NSWindow/UIWindow(可选), Handle = CAMetalLayer* (覆盖 macOS / iOS)
    Xcb,     // Display = xcb_connection_t*, Handle = uintptr_t(xcb_window_t)
    Xlib,    // Display = ::Display*,        Handle = uintptr_t(::Window)
    Wayland  // Display = wl_display*,       Handle = wl_surface*
};

enum class SwapChainFormat : uint8_t {
    BT709_G22_8BIT,       // SDR 8-bit 非线性存储与非线性视图（UNORM，由末级 Pass 完成编码）
    BT709_G22_8BIT_SRGB,  // SDR 8-bit 硬件 sRGB 视图自动编码（SRGB RTV）
    BT709_G22_10BIT,      // SDR 10-bit (R10G10B10A2_UNORM + BT.709 G2.2)
    BT709_G10_16BIT,      // HDR 线性扩展 sRGB / scRGB (RGBA16_FLOAT + BT.709 G1.0)
    BT2020_G2084_10BIT    // HDR10 PQ (R10G10B10A2_UNORM + BT.2020 ST.2084)
};

enum class SwapChainFlag : uint32_t {
    None = 0x0,
    Vsync = 0x1,
    AllowTearing = 0x2,
    Waitable = 0x4
};

enum class SwapChainScaling : uint8_t {
    Stretch,
    OneToOne
};

enum class SwapChainGravity : uint8_t {
    Min,
    Centered,
    Max
};

enum class SwapChainStatus : int32_t {
    Error,
    Success,
    RetryLater,
    RequireRecreate,
    Suboptimal,
    SurfaceLost,
    DeviceLost,
    Unsupported,
    InvalidArgument
};

enum class SwapChainResultCode : int32_t {
    Ok,
    Suboptimal,
    NotReady,
    OutOfDate,
    SurfaceLost,
    DeviceLost,
    Unsupported,
    InvalidArgument,
    Error
};

}  // namespace radray::gpu

namespace radray {
template <>
struct is_flags<gpu::SwapChainFlag> : std::true_type {};
}  // namespace radray

namespace radray::gpu {

using SwapChainFlags = EnumFlags<SwapChainFlag>;

struct NativeSurfaceHandle {
    NativeSurfaceType Type{NativeSurfaceType::Unknown};
    Nullable<const void*> Display{nullptr};
    const void* Handle{nullptr};

    bool IsValid() const noexcept;
    friend bool operator==(const NativeSurfaceHandle&, const NativeSurfaceHandle&) noexcept = default;
};

struct ChromaticityCoord {
    float X{0.0f};
    float Y{0.0f};
    friend bool operator==(const ChromaticityCoord&, const ChromaticityCoord&) noexcept = default;
};

struct HdrMetadataDescriptor;

struct DisplayDescriptor {
    ChromaticityCoord RedPrimary{};
    ChromaticityCoord GreenPrimary{};
    ChromaticityCoord BluePrimary{};
    ChromaticityCoord WhitePoint{};
    float MinLuminance{0.0f};
    float MaxLuminance{0.0f};
    float MaxFullFrameLuminance{0.0f};
    float SdrWhiteLevelNits{0.0f};
    bool HdrSupported{false};

    // 缺失的亮度保留为零。无效原色整组回退至 Rec.2020 / D65。
    void Sanitize() noexcept;
    HdrMetadataDescriptor MakeHdr10Metadata(float paperWhiteNits, float peakNits) const noexcept;
};

struct HdrMetadataDescriptor {
    ChromaticityCoord RedPrimary{};
    ChromaticityCoord GreenPrimary{};
    ChromaticityCoord BluePrimary{};
    ChromaticityCoord WhitePoint{};
    float MaxMasteringLuminance{0.0f};
    float MinMasteringLuminance{0.0f};
    float MaxContentLightLevel{0.0f};
    float MaxFrameAverageLightLevel{0.0f};

    bool IsValid() const noexcept;
    friend bool operator==(const HdrMetadataDescriptor&, const HdrMetadataDescriptor&) noexcept = default;
};

class SwapChain;

struct D3D12SwapChainDescriptor {
    bool AllowTearing{false};
    bool FrameLatencyWaitable{false};
    uint32_t MaxFrameLatency{2};
    SwapChainScaling Scaling{SwapChainScaling::Stretch};
};

struct VulkanSwapChainDescriptor {
    SwapChainScaling Scaling{SwapChainScaling::Stretch};
    SwapChainGravity GravityX{SwapChainGravity::Centered};
    SwapChainGravity GravityY{SwapChainGravity::Centered};
    Nullable<SwapChain*> OldSwapChain{nullptr};
    bool AllowTearing{};
    // The host must present to only this window for the lifetime of the device.
    bool EnableLowLatency{};
};

struct SwapChainDescriptor {
    CommandQueue* PresentQueue{nullptr};
    // 借用原生窗口/层与显示连接，须存活至 SwapChain 销毁之后。
    NativeSurfaceHandle Surface{};
    uint32_t Width{0};
    uint32_t Height{0};
    uint32_t BackBufferCount{3};
    SwapChainFormat Format{SwapChainFormat::BT709_G22_8BIT};
    bool Vsync{true};
    std::optional<HdrMetadataDescriptor> HdrMetadata{};
    std::optional<D3D12SwapChainDescriptor> D3D12{};
    std::optional<VulkanSwapChainDescriptor> Vulkan{};
};

struct SwapChainAcquireDescriptor {
    uint64_t TimeoutMs{0};
    Nullable<VulkanBinarySemaphore*> VulkanAcquireSemaphore{nullptr};
    // 指定时以纳秒为单位覆盖 TimeoutMs，零表示轮询。
    std::optional<uint64_t> TimeoutNs{};
};

struct D3D12PresentOptions {
    bool TestOnly{false};
    bool AllowTearing{false};
    bool DoNotWait{false};
};

struct VulkanPresentOptions {
    Nullable<VulkanBinarySemaphore*> WaitSemaphore{nullptr};
    uint64_t PresentId{0};
};

struct SwapChainPresentDescriptor {
    std::optional<D3D12PresentOptions> D3D12{};
    std::optional<VulkanPresentOptions> Vulkan{};
};

struct SwapChainSurfaceSupport {
    SwapChainResultCode Status{SwapChainResultCode::Error};
    int64_t NativeStatusCode{0};
    bool CanPresent{false};
};

struct SwapChainAcquireResult {
    SwapChainResultCode Status{SwapChainResultCode::Error};
    int64_t NativeStatusCode{0};
    Nullable<Texture*> BackBuffer{nullptr};
    uint32_t BackBufferIndex{std::numeric_limits<uint32_t>::max()};
};

struct SwapChainPresentResult {
    SwapChainResultCode Status{SwapChainResultCode::Error};
    int64_t NativeStatusCode{0};
};

// Back buffers are borrowed. Finish native presentation and rendering before releasing the chain.
// Supply only the options for this backend. D3D12 Acquire reports the current buffer.
// Vulkan requires a live acquisition semaphore from the same device. Present or release
// the acquired image before reacquiring. Nonzero Vulkan present IDs must increase on
// the chain. A retired chain cannot acquire new images.
class SwapChain : public GpuObject, public IDebugName {
public:
    ~SwapChain() noexcept override = default;

    virtual uint32_t GetBackBufferCount() const noexcept = 0;
    // Returns the backend's current back buffer when available, or null otherwise.
    virtual Nullable<Texture*> GetCurrentBackBuffer() const noexcept = 0;
    virtual SwapChainAcquireResult Acquire(const SwapChainAcquireDescriptor& desc = {}) noexcept = 0;
    virtual SwapChainPresentResult Present(const SwapChainPresentDescriptor& desc = {}) noexcept = 0;
};

struct SwapChainCreateResult {
    SwapChainResultCode Status{SwapChainResultCode::Error};
    int64_t NativeStatusCode{0};
    Nullable<unique_ptr<SwapChain>> Value{nullptr};
};

/// 调用方持有建成的交换链，须在设备销毁前释放。
class SwapChainExtension : public DeviceExtension {
public:
    static constexpr std::string_view ExtensionName() noexcept { return "radray.gpu.swap_chain"; }

    virtual SwapChainSurfaceSupport QuerySurfaceSupport(CommandQueue* queue, const NativeSurfaceHandle& surface) const noexcept = 0;

    virtual SwapChainCreateResult CreateSwapChain(const SwapChainDescriptor& desc) noexcept = 0;

protected:
    ~SwapChainExtension() noexcept override = default;
};

std::string_view format_as(LatencyMarker value) noexcept;
std::string_view format_as(NativeSurfaceType value) noexcept;
std::string_view format_as(SwapChainFormat value) noexcept;
std::string_view format_as(SwapChainFlag value) noexcept;
std::string_view format_as(SwapChainScaling value) noexcept;
std::string_view format_as(SwapChainGravity value) noexcept;
std::string_view format_as(SwapChainResultCode value) noexcept;
std::string_view format_as(SwapChainStatus value) noexcept;

}  // namespace radray::gpu
