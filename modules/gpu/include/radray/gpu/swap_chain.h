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

}  // namespace radray::gpu

namespace radray {
template <>
struct is_flags<gpu::SwapChainFlag> : std::true_type {};
}  // namespace radray

namespace radray::gpu {

using SwapChainFlags = EnumFlags<SwapChainFlag>;

struct NativeSurfaceHandle {
    NativeSurfaceType Type{NativeSurfaceType::Unknown};
    const void* Display{nullptr};
    const void* Handle{nullptr};

    bool IsValid() const noexcept;
    friend bool operator==(const NativeSurfaceHandle&, const NativeSurfaceHandle&) noexcept = default;
};

struct ChromaticityCoord {
    float X{0.0f};
    float Y{0.0f};
    friend bool operator==(const ChromaticityCoord&, const ChromaticityCoord&) noexcept = default;
};

struct DisplayDescriptor {
    ChromaticityCoord RedPrimary{};
    ChromaticityCoord GreenPrimary{};
    ChromaticityCoord BluePrimary{};
    ChromaticityCoord WhitePoint{};
    float MinLuminance{0.0f};
    float MaxLuminance{0.0f};
    float MaxFullFrameLuminance{0.0f};
    float SdrWhiteLevelNits{80.0f};
    bool HdrSupported{false};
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
};

struct SwapChainDescriptor {
    CommandQueue* PresentQueue{nullptr};
    // 借用原生窗口/层与显示连接，须存活至 SwapChain 销毁之后。
    NativeSurfaceHandle Surface{};
    uint32_t Width{0};
    uint32_t Height{0};
    uint32_t BackBufferCount{3};
    uint32_t QueuedFrameCount{2};
    SwapChainFormat Format{SwapChainFormat::BT709_G22_8BIT};
    SwapChainFlags Flags{SwapChainFlag::Vsync | SwapChainFlag::Waitable};
    SwapChainScaling Scaling{SwapChainScaling::Stretch};
    SwapChainGravity GravityX{SwapChainGravity::Centered};
    SwapChainGravity GravityY{SwapChainGravity::Centered};
    // 启用时，该链后备缓冲的视图只能经 SwapChain::CreateBackBufferView 创建。
    bool RestrictViewCreationToSwapChain{false};
};

struct SwapChainSurfaceSupport {
    SwapChainStatus Status{SwapChainStatus::Error};
    int64_t NativeStatusCode{0};
    bool CanPresent{false};
};

struct SwapChainAcquireResult {
    SwapChainStatus Status{SwapChainStatus::Error};
    int64_t NativeStatusCode{0};
    Nullable<Texture*> BackBuffer{nullptr};
    uint32_t BackBufferIndex{std::numeric_limits<uint32_t>::max()};
};

struct SwapChainPresentResult {
    SwapChainStatus Status{SwapChainStatus::Error};
    int64_t NativeStatusCode{0};
};

/// 创建后配置不可变。同一原生表面同一时刻最多绑定一条存活的 SwapChain。
/// 每条 SwapChain 同一时刻至多允许一个尚未 Present 的有效 AcquireNext（Success 或 Suboptimal）。
/// 销毁前须完成访问后备缓冲的队列工作、重置相关 CommandAllocator 并释放借用纹理的视图。
/// 健康的非 Vulkan 设备上，Success/Suboptimal 的 Present 向 PresentQueue 入队。销毁前须等待该队列，
/// 或观测到末次 Present 之后的 GPU 围栏信号完成（可经其他队列的 WaitFences 传递）。
/// 健康 Vulkan 设备上，交给 Present 的 releaseSemaphore 须存活到所属 SwapChain 销毁完成。
class SwapChain : public GpuObject, public IDebugName {
public:
    ~SwapChain() noexcept override = default;
    GpuObjectTags GetTag() const noexcept final;

    virtual uint32_t GetBackBufferCount() const noexcept = 0;
    /// 返回实际生效的尺寸、缓冲数与标志（例如不支持 Waitable/AllowTearing 时反映实际生效位）。
    virtual SwapChainDescriptor GetDesc() const noexcept = 0;
    virtual std::optional<DisplayDescriptor> GetDisplayDesc() const noexcept = 0;
    virtual bool SetHdrMetadata(const HdrMetadataDescriptor& metadata) noexcept = 0;

    /// 为本链当前取得的后备缓冲创建视图。返回的 owner 由调用方在销毁链前释放。
    virtual Nullable<unique_ptr<TextureView>> CreateBackBufferView(const TextureViewDescriptor& desc) noexcept = 0;

    /// Vulkan 的 presentId == 0 直接成功，非零 ID 须属于本链成功入队的 Present。
    /// D3D12 每帧获取或复用延迟令牌。该等待仅用于帧节流，关联信号量的寿命见类契约。
    /// 未开启或当前表面/驱动不支持 Waitable 时返回 Unsupported。
    virtual SwapChainPresentResult WaitForPresent(
        uint64_t presentId,
        uint64_t timeoutMs = std::numeric_limits<uint64_t>::max()) noexcept = 0;

    /// Vulkan 必须传入未发信且无未完成等待的 acquireSemaphore；非 Vulkan 后端必须传 nullptr。
    /// 仅当返回 Success 或 Suboptimal 时 BackBuffer 非空且 acquireSemaphore 入队发信；消费前不得再次调用 AcquireNext。
    virtual SwapChainAcquireResult AcquireNext(
        Nullable<VulkanBinarySemaphore*> acquireSemaphore = nullptr,
        uint64_t timeoutMs = std::numeric_limits<uint64_t>::max()) noexcept = 0;

    /// 每次调用消费一个有效的 RHI Acquire。D3D12 返回 RetryLater 后，下次先重新 AcquireNext。
    /// Vulkan 传入按 BackBufferIndex 绑定且已提交发信的 releaseSemaphore，其他后端传 nullptr。
    /// 开启 Waitable 且 presentId > 0 时，presentId 须在同一 SwapChain 内严格单调递增。
    virtual SwapChainPresentResult Present(
        Nullable<VulkanBinarySemaphore*> releaseSemaphore = nullptr,
        uint64_t presentId = 0) noexcept = 0;
};

struct SwapChainCreateResult {
    SwapChainStatus Status{SwapChainStatus::Error};
    int64_t NativeStatusCode{0};
    Nullable<unique_ptr<SwapChain>> Value{nullptr};
};

/// 调用方持有建成的交换链，须在设备销毁前释放。
class SwapChainExtension : public DeviceExtension {
public:
    static constexpr std::string_view ExtensionName() noexcept { return "radray.gpu.swap_chain"; }
    virtual SwapChainSurfaceSupport QuerySurfaceSupport(
        CommandQueue* queue,
        const NativeSurfaceHandle& surface) const noexcept = 0;
    virtual SwapChainCreateResult CreateSwapChain(const SwapChainDescriptor& desc) noexcept = 0;

protected:
    ~SwapChainExtension() noexcept override = default;
};

std::string_view format_as(NativeSurfaceType value) noexcept;
std::string_view format_as(SwapChainFormat value) noexcept;
std::string_view format_as(SwapChainFlag value) noexcept;
std::string_view format_as(SwapChainScaling value) noexcept;
std::string_view format_as(SwapChainGravity value) noexcept;
std::string_view format_as(SwapChainStatus value) noexcept;

}  // namespace radray::gpu
