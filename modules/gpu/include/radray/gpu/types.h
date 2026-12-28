#pragma once

#include <radray/inline_vector.h>

#include <cstddef>
#include <concepts>
#include <type_traits>
#include <array>
#include <cstdint>
#include <limits>
#include <variant>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include <radray/types.h>
#include <radray/nullable.h>
#include <radray/enum_flags.h>
#include <radray/logger.h>
#include <radray/viewport.h>

namespace radray::gpu {

// Enumerations

enum class ShaderStage : uint32_t {
    UNKNOWN = 0x0,
    Vertex = 0x1,
    Pixel = Vertex << 1,
    Compute = Pixel << 1,
    Graphics = Vertex | Pixel,
};

enum class TextureAspect : uint32_t {
    Auto = 0,
    Color = 1,
    Depth = 2,
    Stencil = 4,
};

enum class ShaderBlobCategory : int32_t {
    DXIL,
    SPIRV,
};

enum class AddressMode : int32_t {
    ClampToEdge,
    Repeat,
    Mirror,
    ClampToBorder,
    MirrorClampToEdge
};

enum class SamplerBorderColor : uint32_t {
    FloatTransparentBlack,
    IntTransparentBlack,
    FloatOpaqueBlack,
    IntOpaqueBlack,
    FloatOpaqueWhite,
    IntOpaqueWhite
};

enum class SamplerReductionMode : uint32_t {
    WeightedAverage,
    Min,
    Max
};

enum class FilterMode : int32_t {
    Nearest,
    Linear
};

enum class CompareFunction : int32_t {
    Never,
    Less,
    Equal,
    LessEqual,
    Greater,
    NotEqual,
    GreaterEqual,
    Always
};

enum class VertexStepMode : int32_t {
    Vertex,
    Instance
};

enum class VertexFormat : int32_t {
    UNKNOWN,

    UINT8X2,
    UINT8X4,
    SINT8X2,
    SINT8X4,
    UNORM8X2,
    UNORM8X4,
    SNORM8X2,
    SNORM8X4,
    UINT16X2,
    UINT16X4,
    SINT16X2,
    SINT16X4,
    UNORM16X2,
    UNORM16X4,
    SNORM16X2,
    SNORM16X4,
    FLOAT16X2,
    FLOAT16X4,
    UINT32,
    UINT32X2,
    UINT32X3,
    UINT32X4,
    SINT32,
    SINT32X2,
    SINT32X3,
    SINT32X4,
    FLOAT32,
    FLOAT32X2,
    FLOAT32X3,
    FLOAT32X4,
};

enum class GpuBackend : int32_t {
    D3D12,
    Vulkan,

    MAX_COUNT
};

enum class TextureFormat : int32_t {
    UNKNOWN,

    R8_SINT,
    R8_UINT,
    R8_SNORM,
    R8_UNORM,

    R16_SINT,
    R16_UINT,
    R16_SNORM,
    R16_UNORM,
    R16_FLOAT,

    RG8_SINT,
    RG8_UINT,
    RG8_SNORM,
    RG8_UNORM,

    R32_SINT,
    R32_UINT,
    R32_FLOAT,

    RG16_SINT,
    RG16_UINT,
    RG16_SNORM,
    RG16_UNORM,
    RG16_FLOAT,

    RGBA8_SINT,
    RGBA8_UINT,
    RGBA8_SNORM,
    RGBA8_UNORM,
    RGBA8_UNORM_SRGB,
    BGRA8_UNORM,
    BGRA8_UNORM_SRGB,

    RGB10A2_UINT,
    RGB10A2_UNORM,
    RG11B10_FLOAT,

    RG32_SINT,
    RG32_UINT,
    RG32_FLOAT,

    RGBA16_SINT,
    RGBA16_UINT,
    RGBA16_SNORM,
    RGBA16_UNORM,
    RGBA16_FLOAT,

    RGBA32_SINT,
    RGBA32_UINT,
    RGBA32_FLOAT,

    D16_UNORM,
    D32_FLOAT,
    D24_UNORM_S8_UINT,
    D32_FLOAT_S8_UINT,

    BC1_UNORM,
    BC1_UNORM_SRGB,
    BC2_UNORM,
    BC2_UNORM_SRGB,
    BC3_UNORM,
    BC3_UNORM_SRGB,
    BC4_UNORM,
    BC4_SNORM,
    BC5_UNORM,
    BC5_SNORM,
    BC6H_UFLOAT,
    BC6H_SFLOAT,
    BC7_UNORM,
    BC7_UNORM_SRGB,
};

enum class TextureDimension : int32_t {
    UNKNOWN,
    Dim1D,
    Dim2D,
    Dim3D,
    Dim1DArray,
    Dim2DArray,
    Cube,
    CubeArray
};

enum class QueueType : uint32_t {
    Direct,
    Compute,
    Copy,

    MAX_COUNT
};

enum class PipelineStage : uint32_t {
    NONE = 0,
    TopOfPipe = 1u << 0,
    DrawIndirect = 1u << 1,
    VertexInput = 1u << 2,
    VertexShader = 1u << 3,
    PixelShader = 1u << 4,
    DepthStencil = 1u << 5,
    ColorAttachment = 1u << 6,
    ComputeShader = 1u << 7,
    Copy = 1u << 8,
    BottomOfPipe = 1u << 9,
    AllGraphics = 1u << 10,
    AllCommands = 1u << 11,
    Host = 1u << 12,
};

enum class SampleCount : uint32_t {
    X1 = 1,
    X2 = 2,
    X4 = 4,
    X8 = 8,
    X16 = 16,
};

enum class PrimitiveTopology : int32_t {
    PointList,
    LineList,
    LineStrip,
    TriangleList,
    TriangleStrip
};

enum class IndexFormat : int32_t {
    UINT16,
    UINT32
};

enum class FrontFace : int32_t {
    CCW,
    CW
};

enum class CullMode : int32_t {
    Front,
    Back,
    None
};

enum class PolygonMode : int32_t {
    Fill,
    Line,
    Point
};

enum class LineRasterizationMode : int32_t {
    Default,
    RectangularNarrow
};

enum class StencilOperation : int32_t {
    Keep,
    Zero,
    Replace,
    Invert,
    IncrementClamp,
    DecrementClamp,
    IncrementWrap,
    DecrementWrap
};

enum class BlendFactor : int32_t {
    Zero,
    One,
    Src,
    OneMinusSrc,
    SrcAlpha,
    OneMinusSrcAlpha,
    Dst,
    OneMinusDst,
    DstAlpha,
    OneMinusDstAlpha,
    SrcAlphaSaturated,
    Constant,
    OneMinusConstant,
    Src1,
    OneMinusSrc1,
    Src1Alpha,
    OneMinusSrc1Alpha
};

enum class BlendOperation : int32_t {
    Add,
    Subtract,
    ReverseSubtract,
    Min,
    Max
};

enum class ColorWrite : uint32_t {
    Red = 0x1,
    Green = 0x2,
    Blue = 0x4,
    Alpha = 0x8,
    Color = Red | Green | Blue,
    All = Red | Green | Blue | Alpha
};

enum struct BufferUse : uint32_t {
    UNKNOWN = 0x0,
    Common = 0x1,
    MapRead = Common << 1,
    MapWrite = MapRead << 1,
    CopySource = MapWrite << 1,
    CopyDestination = CopySource << 1,
    Index = CopyDestination << 1,
    Vertex = Index << 1,
    CBuffer = Vertex << 1,
    Resource = CBuffer << 1,
    UnorderedAccess = Resource << 1,
    Indirect = UnorderedAccess << 1
};

enum class TextureUse : uint32_t {
    UNKNOWN = 0x0,
    CopySource = 0x1,
    CopyDestination = CopySource << 1,
    Resource = CopyDestination << 1,
    RenderTarget = Resource << 1,
    DepthStencilRead = RenderTarget << 1,
    DepthStencilWrite = DepthStencilRead << 1,
    UnorderedAccess = DepthStencilWrite << 1,
    PixelLocal = UnorderedAccess << 1
};

// A layout describes physical placement. Access and synchronization scope are independent.
enum class TextureLayout : uint32_t {
    Undefined,
    Common,
    Present,
    CopySource,
    CopyDest,
    ShaderRead,
    RenderTarget,
    DepthStencilRead,
    DepthStencilWrite,
    UnorderedAccess,
    ResolveSource,
    ResolveDest,
    DepthReadStencilWrite,
    DepthWriteStencilRead,
    AttachmentResolveDest,
    PixelLocalRead
};

enum class AccessFlag : uint32_t {
    None = 0,
    IndirectRead = 1u << 0,
    IndexRead = 1u << 1,
    VertexRead = 1u << 2,
    ConstantRead = 1u << 3,
    ShaderRead = 1u << 4,
    ShaderWrite = 1u << 5,
    PixelLocalRead = 1u << 6,
    ColorRead = 1u << 7,
    ColorWrite = 1u << 8,
    DepthStencilRead = 1u << 9,
    DepthStencilWrite = 1u << 10,
    CopyRead = 1u << 11,
    CopyWrite = 1u << 12,
    HostRead = 1u << 13,
    HostWrite = 1u << 14,
    MemoryRead = 1u << 15,
    MemoryWrite = 1u << 16,
    StorageRead = 1u << 17
};

enum class ResolveMode : uint32_t {
    None = 0,
    SampleZero = 1,
    Average = 2,
    Min = 4,
    Max = 8,
};

enum class TextureViewUsage : uint32_t {
    UNKNOWN,
    Resource,
    RenderTarget,
    DepthRead,
    DepthWrite,
    UnorderedAccess,
    DepthReadStencilWrite,
    DepthWriteStencilRead,
    PixelLocal,
};

enum class ResourceHint : uint32_t {
    None = 0x0,
    Dedicated = 0x1,
    External = Dedicated << 1,
    Memoryless = External << 1,
};

enum class LoadAction : int32_t {
    DontCare,
    Load,
    Clear
};

enum class StoreAction : int32_t {
    Store,
    Discard
};

enum class MemoryType : int32_t {
    DeviceLocal,
    DeviceUpload,
    HostUpload,
    HostReadBack,
};

enum class MemoryArchitecture : uint8_t {
    DiscreteNarrowBar,
    DiscreteResizableBar,
    IntegratedUMA,
    CacheCoherentUMA,
};

enum class FenceStatus : uint8_t {
    Completed,
    NotReady,
    Timeout,
    DeviceLost
};

enum class QueryType : int32_t {
    Timestamp
};

enum class QueryPipelineStage : int32_t {
    Top,
    Bottom,
    Graphics,
    Compute
};

enum class TimestampClockCalibrationStatus : uint32_t {
    Success,
    Unsupported,
    InvalidQueue,
    ApiFailure,
    InvalidSample
};

enum class TimestampCpuClockDomain : uint32_t {
    Unknown,
    QueryPerformanceCounter,
    ClockMonotonic  // POSIX CLOCK_MONOTONIC in nanoseconds.
};

enum class PhysicalDeviceType : int32_t {
    Other,
    IntegratedGpu,
    DiscreteGpu,
    VirtualGpu,
    Cpu,
};

enum class BindingKind : uint32_t {
    CBuffer,
    StructuredBuffer,
    RWStructuredBuffer,
    RawBuffer,
    RWRawBuffer,
    TypedBuffer,
    RWTypedBuffer,
    Texture,
    RWTexture,
    Sampler
};

enum class BindingRegisterClass : uint32_t {
    CBV,
    SRV,
    UAV,
    Sampler
};

enum class D3D12BufferPlacement : uint32_t {
    Table = 0,
    RootDescriptor = 1
};

enum class VulkanBufferDescriptorPlacement : uint32_t {
    Regular = 0,
    Dynamic = 1
};

enum class BindingFlag : uint32_t {
    None = 0,
    PartiallyBound = 1u << 0,
    VariableCount = 1u << 1,
};

enum class GpuObjectTag : uint32_t {
    UNKNOWN = 0x0,
    Device = 0x1,
    CmdQueue = Device << 1,
    CmdBuffer = CmdQueue << 1,
    CmdEncoder = CmdBuffer << 1,
    CmdAllocator = CmdEncoder << 1,
    GraphicsCmdEncoder = CmdEncoder | (CmdAllocator << 1),
    ComputeCmdEncoder = CmdEncoder | (CmdAllocator << 2),
    Fence = CmdAllocator << 3,
    Shader = Fence << 1,
    BindingGroupLayout = Shader << 1,
    PipelineLayout = BindingGroupLayout << 1,
    ShaderParameterSet = PipelineLayout << 1,
    PipelineState = ShaderParameterSet << 1,
    GraphicsPipelineState = PipelineState | (PipelineState << 1),
    ComputePipelineState = PipelineState | (PipelineState << 2),
    Resource = PipelineState << 3,
    Buffer = Resource | (Resource << 1),
    Texture = Resource | (Resource << 2),
    ResourceView = Resource << 3,
    TextureView = ResourceView | (ResourceView << 1),
    Sampler = ResourceView << 2,
    QueryPool = Sampler << 1,
    PipelineCache = QueryPool << 1
};

enum class CapabilityValueKind : uint32_t {
    None = 0,
    Bool = 1,
    Uint64 = 2,
    Int64 = 3,
    Float64 = 4
};

}  // namespace radray::gpu

namespace radray {

template <>
struct is_flags<gpu::ColorWrite> : public std::true_type {};
template <>
struct is_compound_enum_flags<gpu::ColorWrite> : public std::true_type {};

template <>
struct is_flags<gpu::ResourceHint> : public std::true_type {};

template <>
struct is_flags<gpu::GpuObjectTag> : public std::true_type {};
template <>
struct is_compound_enum_flags<gpu::GpuObjectTag> : public std::true_type {};

template <>
struct is_flags<gpu::BufferUse> : public std::true_type {};
template <>
struct is_flags<gpu::TextureUse> : public std::true_type {};
template <>
struct is_flags<gpu::SampleCount> : public std::true_type {};
template <>
struct is_flags<gpu::ResolveMode> : public std::true_type {};

template <>
struct is_flags<gpu::TextureAspect> : public std::true_type {};
template <>
struct is_flags<gpu::AccessFlag> : public std::true_type {};
template <>
struct is_flags<gpu::PipelineStage> : public std::true_type {};
template <>
struct is_flags<gpu::ShaderStage> : public std::true_type {};
template <>
struct is_compound_enum_flags<gpu::ShaderStage> : public std::true_type {};
template <>
struct is_flags<gpu::BindingFlag> : public std::true_type {};

namespace gpu {

using ColorWrites = EnumFlags<gpu::ColorWrite>;
using ResourceHints = EnumFlags<gpu::ResourceHint>;
using GpuObjectTags = EnumFlags<gpu::GpuObjectTag>;
using BufferUses = EnumFlags<gpu::BufferUse>;
using TextureUses = EnumFlags<gpu::TextureUse>;
using SampleCountMask = EnumFlags<gpu::SampleCount>;
using ResolveModes = EnumFlags<ResolveMode>;
using AccessFlags = EnumFlags<AccessFlag>;
using PipelineStages = EnumFlags<PipelineStage>;
using ShaderStages = EnumFlags<ShaderStage>;
using TextureAspects = EnumFlags<TextureAspect>;
using BindingFlags = EnumFlags<BindingFlag>;

}  // namespace gpu

}  // namespace radray

namespace radray::gpu {

class Device;
class CommandQueue;
class CommandBuffer;
class CommandAllocator;
class GraphicsCommandEncoder;
class ComputeCommandEncoder;
class Fence;
class Resource;
class Buffer;
class Texture;
class TextureView;
class Shader;
class PipelineLayout;
class BindingGroupLayout;
class ShaderParameterSet;
class GraphicsPipelineState;
class PipelineCache;
class ComputePipelineState;
class Sampler;
class QueryPool;

// Structures

struct TextureFormatBlockInfo {
    uint32_t BlockWidth, BlockHeight, BytesPerBlock;

    constexpr uint32_t Columns(uint32_t width) const noexcept;
    constexpr uint32_t Rows(uint32_t height) const noexcept;
};

struct ColorClearValue {
    std::array<float, 4> Value{};
};

struct DepthStencilClearValue {
    float Depth;
    uint8_t Stencil;
};

using ClearValue = std::variant<ColorClearValue, DepthStencilClearValue>;

using GpuLogCallback = void (*)(LogLevel level, std::string_view message, void* userData);

/// The RHI wrapper diagnoses invalid descriptors, object ownership, lifetime and command order.
/// Enabled by default in debug builds. Driver diagnostics are configured independently.
/// With the wrapper disabled these are caller preconditions in every build configuration.
/// Use live objects from the same public device throughout a call, including borrowed resources.
struct GpuValidationOptions {
#if defined(RADRAY_IS_DEBUG)
    bool IsEnabled{true};
#else
    bool IsEnabled{false};
#endif
    GpuLogCallback LogCallback{nullptr};
    void* LogUserData{nullptr};
};

struct QueryPoolDescriptor {
    QueryType Type{QueryType::Timestamp};
    uint32_t Count{0};
    std::string_view DebugName{};
};

struct QueryTimestampDescriptor {
    QueryPool* Pool{nullptr};
    QueryPipelineStage Stage{QueryPipelineStage::Bottom};
    uint32_t Index{0};
};

struct QueryResolveDescriptor {
    QueryPool* Pool{nullptr};
    uint32_t FirstIndex{0};
    uint32_t Count{0};
    Buffer* Destination{nullptr};
    uint64_t DestinationOffset{0};
};

struct TextureRegion2D {
    uint32_t MipLevel{0}, ArrayLayer{0};
    uint32_t X{0}, Y{0}, Width{0}, Height{0};
    uint32_t Z{0}, Depth{1};
};

struct BufferTextureCopyRegion {
    uint64_t SourceOffset{0};
    uint32_t RowPitch{0};
    TextureRegion2D Destination{};
    uint32_t RowsPerImage{0};  // Block rows between slices; zero packs the copied block rows tightly.
};

struct BufferToTextureCopyDescriptor {
    Buffer* Source{nullptr};
    Texture* Destination{nullptr};
    BufferTextureCopyRegion Region{};
};

struct TextureBufferCopyRegion {
    TextureRegion2D Source{};
    uint64_t DestinationOffset{0};
    uint32_t RowPitch{0};
    uint32_t RowsPerImage{0};  // Block rows between slices. Zero packs the copied rows tightly.
};

struct TextureToBufferCopyDescriptor {
    Texture* Source{nullptr};
    Buffer* Destination{nullptr};
    TextureBufferCopyRegion Region{};
};

struct TextureCopyDescriptor {
    Texture* Destination{nullptr};
    uint32_t DestinationMipLevel{0};
    uint32_t DestinationArrayLayer{0};
    uint32_t DestinationX{0};
    uint32_t DestinationY{0};
    uint32_t DestinationZ{0};
    Texture* Source{nullptr};
    uint32_t SourceMipLevel{0};
    uint32_t SourceArrayLayer{0};
    uint32_t SourceX{0};
    uint32_t SourceY{0};
    uint32_t SourceZ{0};
    uint32_t Width{0};
    uint32_t Height{0};
    uint32_t Depth{1};
    uint32_t ArrayLayerCount{1};
};

struct TextureResolveDescriptor {
    Texture* Destination{nullptr};
    uint32_t DestinationMipLevel{0};
    uint32_t DestinationArrayLayer{0};
    Texture* Source{nullptr};
    uint32_t SourceMipLevel{0};
    uint32_t SourceArrayLayer{0};
    uint32_t ArrayLayerCount{1};
};

struct TimestampQueryResult {
    uint64_t Tick{0};
    bool Valid{false};
};

struct TimestampQueryCalibration {
    uint64_t FrequencyHz{0};
    double TickPeriodNs{0.0};
};

struct TimestampClockCalibrationResult {
    TimestampClockCalibrationStatus Status{TimestampClockCalibrationStatus::Unsupported};
    TimestampCpuClockDomain CpuDomain{TimestampCpuClockDomain::Unknown};
    uint64_t GpuTick{0}, GpuFrequencyHz{0};
    uint64_t CpuTick{0}, CpuFrequencyHz{0};
    uint64_t CpuCallBeginTick{0}, CpuCallEndTick{0};
    int64_t NativeError{0};
    /// Maximum deviation of this clock pair in nanoseconds, if reported by the backend.
    std::optional<uint64_t> MaxDeviationNs{};
};

struct FenceWaitDescriptor {
    Fence* Target{nullptr};
    uint64_t Value{0};
    PipelineStages DstStages{PipelineStage::AllCommands};
};

struct FenceSignalDescriptor {
    Fence* Target{nullptr};
    uint64_t Value{0};
};

struct CommandQueueSubmitDescriptor {
    std::span<CommandBuffer* const> CmdBuffers{};
    std::span<const FenceWaitDescriptor> WaitFences{};
    std::span<const FenceSignalDescriptor> SignalFences{};
    std::optional<uint64_t> LatencyFrameId{};
};

struct BufferRange {
    uint64_t Offset{0};
    uint64_t Size{0};

    static constexpr uint64_t All() noexcept;

    static constexpr BufferRange AllRange() noexcept;

    friend bool operator==(const BufferRange&, const BufferRange&) noexcept = default;
};

struct BufferSyncState {
    PipelineStages Stages{};
    AccessFlags Access{};

    constexpr bool IsDefined() const noexcept { return bool(Stages) || bool(Access); }
    friend constexpr bool operator==(const BufferSyncState&, const BufferSyncState&) noexcept = default;

    static constexpr BufferSyncState Undefined() noexcept { return {}; }
    static constexpr BufferSyncState Common() noexcept { return {PipelineStage::AllCommands, AccessFlag::MemoryRead | AccessFlag::MemoryWrite}; }
    static constexpr BufferSyncState HostRead() noexcept { return {PipelineStage::Host, AccessFlag::HostRead}; }
    static constexpr BufferSyncState HostWrite() noexcept { return {PipelineStage::Host, AccessFlag::HostWrite}; }
    static constexpr BufferSyncState CopySource() noexcept { return {PipelineStage::Copy, AccessFlag::CopyRead}; }
    static constexpr BufferSyncState CopyDest() noexcept { return {PipelineStage::Copy, AccessFlag::CopyWrite}; }
    static constexpr BufferSyncState Vertex() noexcept { return {PipelineStage::VertexInput, AccessFlag::VertexRead}; }
    static constexpr BufferSyncState Index() noexcept { return {PipelineStage::VertexInput, AccessFlag::IndexRead}; }
    static constexpr BufferSyncState Indirect() noexcept { return {PipelineStage::DrawIndirect, AccessFlag::IndirectRead}; }
    static constexpr BufferSyncState CBuffer(PipelineStages stages = PipelineStage::AllCommands) noexcept { return {stages, AccessFlag::ConstantRead}; }
    static constexpr BufferSyncState ShaderRead(PipelineStages stages = PipelineStage::AllCommands) noexcept { return {stages, AccessFlag::ShaderRead}; }
    static constexpr BufferSyncState StorageRead(PipelineStages stages = PipelineStage::AllCommands) noexcept { return {stages, AccessFlag::StorageRead}; }
    static constexpr BufferSyncState StorageWrite(PipelineStages stages = PipelineStage::AllCommands) noexcept { return {stages, AccessFlag::ShaderWrite}; }
    static constexpr BufferSyncState StorageReadWrite(PipelineStages stages = PipelineStage::AllCommands) noexcept { return {stages, AccessFlag::StorageRead | AccessFlag::ShaderWrite}; }
};

struct BarrierBufferDescriptor {
    Buffer* Target{nullptr};
    // Legacy D3D12 transitions cover the entire buffer. Vulkan uses the byte range.
    BufferRange Range{BufferRange::AllRange()};
    BufferSyncState Before{}, After{};
    // Chain the Vulkan source scope to a submit-level fence/semaphore wait targeting After.Stages.
    // Set only on the first barrier for this range after that wait, never on an ownership acquire.
    bool AfterQueueWait{false};
};

struct SubresourceRange {
    uint32_t BaseArrayLayer{0};
    uint32_t ArrayLayerCount{0};
    uint32_t BaseMipLevel{0};
    uint32_t MipLevelCount{0};
    TextureAspects Aspects{TextureAspect::Auto};

    static constexpr auto All = std::numeric_limits<uint32_t>::max();

    static constexpr SubresourceRange AllSub() noexcept;

    friend bool operator==(const SubresourceRange&, const SubresourceRange&) noexcept = default;
};

struct TextureSyncState {
    PipelineStages Stages{};
    AccessFlags Access{};
    TextureLayout Layout{TextureLayout::Undefined};

    constexpr bool IsDefined() const noexcept { return Layout != TextureLayout::Undefined; }
    friend constexpr bool operator==(const TextureSyncState&, const TextureSyncState&) noexcept = default;

    static constexpr TextureSyncState Undefined() noexcept { return {}; }
    static constexpr TextureSyncState Common() noexcept { return {PipelineStage::AllCommands, AccessFlag::MemoryRead | AccessFlag::MemoryWrite, TextureLayout::Common}; }
    static constexpr TextureSyncState Present() noexcept { return {PipelineStage::BottomOfPipe, {}, TextureLayout::Present}; }
    static constexpr TextureSyncState CopySource() noexcept { return {PipelineStage::Copy, AccessFlag::CopyRead, TextureLayout::CopySource}; }
    static constexpr TextureSyncState CopyDest() noexcept { return {PipelineStage::Copy, AccessFlag::CopyWrite, TextureLayout::CopyDest}; }
    static constexpr TextureSyncState ResolveSource() noexcept { return {PipelineStage::Copy, AccessFlag::CopyRead, TextureLayout::ResolveSource}; }
    static constexpr TextureSyncState ResolveDest() noexcept { return {PipelineStage::Copy, AccessFlag::CopyWrite, TextureLayout::ResolveDest}; }
    static constexpr TextureSyncState AttachmentResolveDest() noexcept { return {PipelineStage::ColorAttachment | PipelineStage::DepthStencil, AccessFlag::ColorWrite | AccessFlag::DepthStencilWrite, TextureLayout::AttachmentResolveDest}; }
    static constexpr TextureSyncState RenderTarget() noexcept { return {PipelineStage::ColorAttachment, AccessFlag::ColorRead | AccessFlag::ColorWrite, TextureLayout::RenderTarget}; }
    static constexpr TextureSyncState PixelLocalRead() noexcept { return {PipelineStage::PixelShader, AccessFlag::PixelLocalRead, TextureLayout::PixelLocalRead}; }
    static constexpr TextureSyncState DepthStencilWrite() noexcept { return {PipelineStage::DepthStencil, AccessFlag::DepthStencilRead | AccessFlag::DepthStencilWrite, TextureLayout::DepthStencilWrite}; }
    static constexpr TextureSyncState DepthStencilRead(PipelineStages sampledStages = {}) noexcept {
        return {PipelineStage::DepthStencil | sampledStages, AccessFlag::DepthStencilRead | (sampledStages ? AccessFlag::ShaderRead : AccessFlag::None), TextureLayout::DepthStencilRead};
    }
    static constexpr TextureSyncState DepthReadStencilWrite(PipelineStages sampledStages = {}) noexcept {
        return {PipelineStage::DepthStencil | sampledStages, AccessFlag::DepthStencilRead | AccessFlag::DepthStencilWrite | (sampledStages ? AccessFlag::ShaderRead : AccessFlag::None), TextureLayout::DepthReadStencilWrite};
    }
    static constexpr TextureSyncState DepthWriteStencilRead(PipelineStages sampledStages = {}) noexcept {
        return {PipelineStage::DepthStencil | sampledStages, AccessFlag::DepthStencilRead | AccessFlag::DepthStencilWrite | (sampledStages ? AccessFlag::ShaderRead : AccessFlag::None), TextureLayout::DepthWriteStencilRead};
    }
    static constexpr TextureSyncState ShaderRead(PipelineStages stages = PipelineStage::AllCommands) noexcept { return {stages, AccessFlag::ShaderRead, TextureLayout::ShaderRead}; }
    static constexpr TextureSyncState StorageRead(PipelineStages stages = PipelineStage::AllCommands) noexcept { return {stages, AccessFlag::StorageRead, TextureLayout::UnorderedAccess}; }
    static constexpr TextureSyncState StorageWrite(PipelineStages stages = PipelineStage::AllCommands) noexcept { return {stages, AccessFlag::ShaderWrite, TextureLayout::UnorderedAccess}; }
    static constexpr TextureSyncState StorageReadWrite(PipelineStages stages = PipelineStage::AllCommands) noexcept { return {stages, AccessFlag::StorageRead | AccessFlag::ShaderWrite, TextureLayout::UnorderedAccess}; }
};

struct BarrierTextureDescriptor {
    Texture* Target{nullptr};
    SubresourceRange Range{SubresourceRange::AllSub()};
    TextureSyncState Before{}, After{};
    // Discard never changes the tracked physical Before.Layout.
    bool DiscardContent{false};
    // Chain the Vulkan source scope to a submit-level fence/semaphore wait targeting After.Stages.
    // Set only on the first barrier for this range after that wait, never on an ownership acquire.
    bool AfterQueueWait{false};
};

using ResourceBarrierDescriptor = std::variant<BarrierBufferDescriptor, BarrierTextureDescriptor>;

struct RenderPassColorAttachment {
    TextureView* View;
    LoadAction Load{LoadAction::DontCare};
    StoreAction Store{StoreAction::Store};
    ColorClearValue Clear{};
    Nullable<TextureView*> ResolveTarget{nullptr};
};

struct DepthStencilResolveDescriptor {
    TextureView* Target;
    ResolveMode DepthMode{ResolveMode::None};
    ResolveMode StencilMode{ResolveMode::None};
};

struct RenderPassDepthStencilAttachment {
    TextureView* View;
    LoadAction DepthLoad{LoadAction::DontCare};
    StoreAction DepthStore{StoreAction::Store};
    LoadAction StencilLoad{LoadAction::DontCare};
    StoreAction StencilStore{StoreAction::Store};
    DepthStencilClearValue Clear{};
    std::optional<DepthStencilResolveDescriptor> Resolve{};
};

/// Views and operations borrowed during BeginRenderPass; their owners survive the command epoch.
struct RenderPassBeginDescriptor {
    std::span<const RenderPassColorAttachment> Colors{};
    std::optional<RenderPassDepthStencilAttachment> DepthStencil{};
    uint32_t Width{0}, Height{0}, Layers{1};
    std::optional<Rect> RenderArea{};
    std::string_view Name{};
    bool AllowUavWrites{false};
};

/// Rasterization attachment compatibility; execution-time resolves are excluded.
struct AttachmentSignature {
    InlineVector<TextureFormat, 8> Colors;
    std::optional<TextureFormat> DepthStencil;
    uint32_t Samples{1};
    friend bool operator==(const AttachmentSignature&, const AttachmentSignature&) noexcept = default;
};

struct TextureDescriptor {
    TextureDimension Dim{TextureDimension::UNKNOWN};
    uint32_t Width{0};
    uint32_t Height{0};
    uint32_t DepthOrArraySize{0};
    uint32_t MipLevels{0};
    uint32_t SampleCount{0};
    TextureFormat Format{TextureFormat::UNKNOWN};
    MemoryType Memory{MemoryType::DeviceLocal};
    TextureUses Usage{TextureUse::UNKNOWN};
    ResourceHints Hints{ResourceHint::None};
};

struct TextureViewDescriptor {
    Texture* Target{nullptr};
    TextureDimension Dim{TextureDimension::UNKNOWN};
    TextureFormat Format{TextureFormat::UNKNOWN};
    SubresourceRange Range{};
    TextureViewUsage Usage{TextureViewUsage::UNKNOWN};
    TextureLayout PixelLocalLayout{TextureLayout::Undefined};
};

struct BufferDescriptor {
    uint64_t Size{0};
    MemoryType Memory{MemoryType::DeviceLocal};
    BufferUses Usage{BufferUse::UNKNOWN};
    ResourceHints Hints{};
};

struct SamplerDescriptor {
    AddressMode AddressS{};
    AddressMode AddressT{};
    AddressMode AddressR{};
    FilterMode MinFilter{};
    FilterMode MagFilter{};
    FilterMode MipmapFilter{};
    float LodMin{0.0f};
    float LodMax{0.0f};
    std::optional<CompareFunction> Compare{};
    uint32_t AnisotropyClamp{0};
    float MipLodBias{0};
    SamplerBorderColor BorderColor{SamplerBorderColor::FloatTransparentBlack};
    SamplerReductionMode Reduction{SamplerReductionMode::WeightedAverage};
    bool UnnormalizedCoordinates{false};

    friend bool operator==(const SamplerDescriptor& lhs, const SamplerDescriptor& rhs) noexcept = default;
    friend bool operator!=(const SamplerDescriptor& lhs, const SamplerDescriptor& rhs) noexcept = default;
};

struct ShaderDescriptor {
    std::span<const byte> Source{};
    ShaderBlobCategory Category{};
    ShaderStages Stages{ShaderStage::UNKNOWN};
};

struct VertexAttribute {
    uint32_t BufferBinding{0};
    uint32_t Offset{0};
    std::string_view Semantic{};
    uint32_t SemanticIndex{0};
    VertexFormat Format{VertexFormat::UNKNOWN};
    uint32_t Location{0};

    friend bool operator==(const VertexAttribute&, const VertexAttribute&) noexcept = default;
};

struct VertexBufferLayout {
    uint32_t Binding{0};
    uint32_t ArrayStride{0};
    VertexStepMode StepMode{};

    friend bool operator==(const VertexBufferLayout&, const VertexBufferLayout&) noexcept = default;
};

struct VertexInputState {
    std::span<const VertexBufferLayout> Buffers{};
    std::span<const VertexAttribute> Attributes{};
};

struct ShaderBufferBinding {
    Buffer* Target{nullptr};
    BufferRange Range{BufferRange::AllRange()};
    uint32_t StructureByteStride{0};

    friend bool operator==(const ShaderBufferBinding&, const ShaderBufferBinding&) noexcept = default;
};

struct ShaderTexelBufferBinding {
    Buffer* Target{nullptr};
    BufferRange Range{BufferRange::AllRange()};
    TextureFormat Format{TextureFormat::UNKNOWN};

    friend bool operator==(const ShaderTexelBufferBinding&, const ShaderTexelBufferBinding&) noexcept = default;
};

using ShaderParameterValue = std::variant<ShaderBufferBinding, ShaderTexelBufferBinding, TextureView*, Sampler*>;

struct D3D12BindingDescriptor {
    BindingRegisterClass RegisterType{BindingRegisterClass::CBV};
    uint32_t Register{0};
    uint32_t Space{0};
    D3D12BufferPlacement Placement{D3D12BufferPlacement::Table};

    friend bool operator==(const D3D12BindingDescriptor&, const D3D12BindingDescriptor&) noexcept = default;
};

struct VulkanBindingDescriptor {
    enum class InputAttachmentType : uint32_t {
        Float = 1,
        Sint = 2,
        Uint = 3
    };

    uint32_t Set{0};
    uint32_t Binding{0};
    VulkanBufferDescriptorPlacement Placement{VulkanBufferDescriptorPlacement::Regular};
    std::optional<uint32_t> InputAttachmentIndex{};
    InputAttachmentType InputType{InputAttachmentType::Float};
    bool MultisampledInput{};

    friend bool operator==(const VulkanBindingDescriptor&, const VulkanBindingDescriptor&) noexcept = default;
};

/// Numeric ID is group-local. Only the active backend mapping is consumed.
struct BindingDescriptor {
    uint32_t BindingId{0};
    BindingKind Kind{BindingKind::CBuffer};
    uint32_t Count{1};
    ShaderStages Stages{ShaderStage::UNKNOWN};
    std::optional<D3D12BindingDescriptor> D3D12{};
    std::optional<VulkanBindingDescriptor> Vulkan{};
    std::optional<SamplerDescriptor> ImmutableSampler{};
    BindingFlags Flags{BindingFlag::None};

    friend bool operator==(const BindingDescriptor&, const BindingDescriptor&) noexcept = default;
};

/// Input spans are borrowed only until creation returns.
struct BindingGroupLayoutDescriptor {
    std::span<const BindingDescriptor> Bindings;
};

/// Layout is borrowed; GroupSlot is independent of the native Vulkan set.
struct PipelineLayoutGroupDescriptor {
    uint32_t GroupSlot{0};
    BindingGroupLayout* Layout{nullptr};
};

struct PushConstantDescriptor {
    struct D3D12Location {
        uint32_t Register{0};
        uint32_t Space{0};
        friend bool operator==(const D3D12Location&, const D3D12Location&) noexcept = default;
    };
    struct VulkanLocation {
        uint32_t Offset{0};
        friend bool operator==(const VulkanLocation&, const VulkanLocation&) noexcept = default;
    };

    uint32_t PushId{0};
    uint32_t Size{0};
    ShaderStages Stages{ShaderStage::UNKNOWN};
    std::optional<D3D12Location> D3D12{};
    std::optional<VulkanLocation> Vulkan{};
    friend bool operator==(const PushConstantDescriptor&, const PushConstantDescriptor&) noexcept = default;
};

struct PipelineLayoutDescriptor {
    std::span<const PipelineLayoutGroupDescriptor> Groups;
    std::span<const PushConstantDescriptor> PushConstants{};
};

/// The group owner must outlive its parameter sets and all recorded GPU use.
struct ShaderParameterSetDescriptor {
    BindingGroupLayout* Layout{nullptr};
    uint32_t VariableDescriptorCount{0};
};

// Group-local IDs; each dynamic binding requires exactly one offset, including zero.
/// Each dynamic binding is supplied exactly once, including zero offsets.
struct ShaderParameterDynamicOffset {
    uint32_t BindingId{0};
    uint32_t ArrayIndex{0};
    uint32_t Offset{0};
    friend bool operator==(const ShaderParameterDynamicOffset&, const ShaderParameterDynamicOffset&) noexcept = default;
};

struct PrimitiveState {
    PrimitiveTopology Topology{};
    FrontFace FaceClockwise{};
    CullMode Cull{};
    PolygonMode Poly{};
    LineRasterizationMode LineRasterization{LineRasterizationMode::Default};
    std::optional<IndexFormat> StripIndexFormat{};
    bool UnclippedDepth{false};
    bool Conservative{false};

    constexpr static PrimitiveState Default() noexcept;

    friend bool operator==(const PrimitiveState&, const PrimitiveState&) = default;
};

struct StencilFaceState {
    CompareFunction Compare{};
    StencilOperation FailOp{};
    StencilOperation DepthFailOp{};
    StencilOperation PassOp{};

    friend bool operator==(const StencilFaceState&, const StencilFaceState&) = default;
};

struct StencilState {
    StencilFaceState Front{};
    StencilFaceState Back{};
    uint32_t ReadMask{0};
    uint32_t WriteMask{0};

    constexpr static uint32_t DefaultMask = 0xFF;

    constexpr static StencilState Default() noexcept;

    friend bool operator==(const StencilState&, const StencilState&) = default;
};

struct DepthBiasState {
    int32_t Constant{0};
    float SlopScale{0.0f};
    float Clamp{0.0f};

    friend bool operator==(const DepthBiasState&, const DepthBiasState&) = default;
};

struct DepthStencilState {
    TextureFormat Format{TextureFormat::UNKNOWN};
    CompareFunction DepthCompare{};
    DepthBiasState DepthBias{};
    std::optional<StencilState> Stencil{};
    bool DepthTestEnable{false};
    bool DepthWriteEnable{false};

    constexpr static DepthStencilState Default() noexcept;

    friend bool operator==(const DepthStencilState&, const DepthStencilState&) = default;
};

struct MultiSampleState {
    uint32_t Count{0};
    uint64_t Mask{0};
    bool AlphaToCoverageEnable{false};

    constexpr static MultiSampleState Default() noexcept;

    friend bool operator==(const MultiSampleState&, const MultiSampleState&) = default;
};

struct BlendComponent {
    BlendFactor Src{};
    BlendFactor Dst{};
    BlendOperation Op{};

    friend bool operator==(const BlendComponent&, const BlendComponent&) = default;
};

struct BlendState {
    BlendComponent Color{};
    BlendComponent Alpha{};

    constexpr static BlendState Default() noexcept;

    friend bool operator==(const BlendState&, const BlendState&) = default;
};

struct ColorTargetState {
    TextureFormat Format{TextureFormat::UNKNOWN};
    std::optional<BlendState> Blend{};
    ColorWrites WriteMask{};

    constexpr static ColorTargetState Default(TextureFormat format) noexcept;

    friend bool operator==(const ColorTargetState&, const ColorTargetState&) = default;
};

struct ShaderEntry {
    Shader* Target{nullptr};
    std::string_view EntryPoint{};
};

struct GraphicsPipelineStateDescriptor {
    gpu::PipelineLayout* PipelineLayout{nullptr};
    std::optional<ShaderEntry> VS{};
    std::optional<ShaderEntry> PS{};
    VertexInputState VertexInput{};
    PrimitiveState Primitive{};
    std::optional<DepthStencilState> DepthStencil{};
    MultiSampleState MultiSample{};
    std::span<const ColorTargetState> ColorTargets{};
    Nullable<PipelineCache*> Cache{nullptr};
};

struct ComputePipelineStateDescriptor {
    gpu::PipelineLayout* PipelineLayout{nullptr};
    ShaderEntry CS{};
    Nullable<PipelineCache*> Cache{nullptr};
};

struct VertexBufferView {
    Buffer* Target{nullptr};
    uint64_t Offset{0};
    uint64_t Size{0};
};

struct VertexBufferBinding {
    uint32_t Binding{0};
    VertexBufferView View{};
};

struct IndexBufferView {
    Buffer* Target{nullptr};
    uint32_t Offset{0};
    uint32_t Stride{0};
};

struct DrawIndirectArguments {
    uint32_t VertexCount{0};
    uint32_t InstanceCount{0};
    uint32_t FirstVertex{0};
    uint32_t FirstInstance{0};
};

struct DrawIndexedIndirectArguments {
    uint32_t IndexCount{0};
    uint32_t InstanceCount{0};
    uint32_t FirstIndex{0};
    int32_t VertexOffset{0};
    uint32_t FirstInstance{0};
};

struct DispatchIndirectArguments {
    uint32_t GroupCountX{0};
    uint32_t GroupCountY{0};
    uint32_t GroupCountZ{0};
};

static_assert(sizeof(DrawIndirectArguments) == 16);
static_assert(sizeof(DrawIndexedIndirectArguments) == 20);
static_assert(sizeof(DispatchIndirectArguments) == 12);

struct DeviceDetail {
    string GpuName{};
    string DriverVersion{};
    uint32_t VendorId{};
    bool IsSoftware{};
};

struct QueueCapabilities {
    uint32_t CreatedCount{0};
    bool Dedicated{false};
    PipelineStages SupportedQueueStages{};
};

struct CapabilityValue {
    CapabilityValueKind Kind{CapabilityValueKind::None};
    uint32_t Reserved{0};
    union Payload {
        bool Bool;
        uint64_t Uint64;
        int64_t Int64;
        double Float64;
    } Data{.Uint64 = 0};

    constexpr CapabilityValue() noexcept = default;

    static constexpr CapabilityValue FromBool(bool v) noexcept {
        CapabilityValue out{};
        out.Kind = CapabilityValueKind::Bool;
        out.Data.Bool = v;
        return out;
    }
    static constexpr CapabilityValue FromUint64(uint64_t v) noexcept {
        CapabilityValue out{};
        out.Kind = CapabilityValueKind::Uint64;
        out.Data.Uint64 = v;
        return out;
    }
    static constexpr CapabilityValue FromInt64(int64_t v) noexcept {
        CapabilityValue out{};
        out.Kind = CapabilityValueKind::Int64;
        out.Data.Int64 = v;
        return out;
    }
    static constexpr CapabilityValue FromFloat64(double v) noexcept {
        CapabilityValue out{};
        out.Kind = CapabilityValueKind::Float64;
        out.Data.Float64 = v;
        return out;
    }

    template <typename T>
    static constexpr CapabilityValue From(T value) noexcept {
        using Base = std::remove_cv_t<T>;
        if constexpr (std::same_as<Base, bool>) {
            return FromBool(value);
        } else if constexpr (is_enum_flags_specialization<Base>::value) {
            using Raw = decltype(std::declval<Base>().value());
            if constexpr (std::unsigned_integral<Raw>) {
                return FromUint64(static_cast<uint64_t>(value.value()));
            } else {
                return FromInt64(static_cast<int64_t>(value.value()));
            }
        } else if constexpr (std::unsigned_integral<Base>) {
            return FromUint64(static_cast<uint64_t>(value));
        } else if constexpr (std::signed_integral<Base>) {
            return FromInt64(static_cast<int64_t>(value));
        } else if constexpr (std::floating_point<Base>) {
            return FromFloat64(static_cast<double>(value));
        } else {
            static_assert(sizeof(T) == 0, "Unsupported capability value type");
        }
    }

    constexpr explicit operator bool() const noexcept { return Kind != CapabilityValueKind::None; }

    template <typename T>
    [[nodiscard]] constexpr std::optional<std::remove_cv_t<T>> TryAs() const noexcept {
        using Base = std::remove_cv_t<T>;
        if constexpr (std::same_as<Base, bool>) {
            if (Kind == CapabilityValueKind::Bool) return Data.Bool;
        } else if constexpr (is_enum_flags_specialization<Base>::value) {
            using Raw = decltype(std::declval<Base>().value());
            if constexpr (std::unsigned_integral<Raw>) {
                if (Kind == CapabilityValueKind::Uint64 && Data.Uint64 <= static_cast<uint64_t>(std::numeric_limits<Raw>::max())) {
                    return Base{static_cast<Raw>(Data.Uint64)};
                }
            } else {
                if (Kind == CapabilityValueKind::Int64 &&
                    Data.Int64 >= static_cast<int64_t>(std::numeric_limits<Raw>::min()) &&
                    Data.Int64 <= static_cast<int64_t>(std::numeric_limits<Raw>::max())) {
                    return Base{static_cast<Raw>(Data.Int64)};
                }
            }
        } else if constexpr (std::unsigned_integral<Base>) {
            if (Kind == CapabilityValueKind::Uint64 && Data.Uint64 <= static_cast<uint64_t>(std::numeric_limits<Base>::max())) {
                return static_cast<Base>(Data.Uint64);
            }
        } else if constexpr (std::signed_integral<Base>) {
            if (Kind == CapabilityValueKind::Int64 &&
                Data.Int64 >= static_cast<int64_t>(std::numeric_limits<Base>::min()) &&
                Data.Int64 <= static_cast<int64_t>(std::numeric_limits<Base>::max())) {
                return static_cast<Base>(Data.Int64);
            }
        } else if constexpr (std::floating_point<Base>) {
            if (Kind == CapabilityValueKind::Float64) return static_cast<Base>(Data.Float64);
        } else {
            static_assert(sizeof(T) == 0, "Unsupported capability value type");
        }
        return std::nullopt;
    }

    template <typename T>
    [[nodiscard]] constexpr std::remove_cv_t<T> ValueOr(std::type_identity_t<std::remove_cv_t<T>> fallback = {}) const noexcept {
        if (const auto v = TryAs<T>()) return *v;
        return fallback;
    }
};

static_assert(sizeof(CapabilityValue) == 16);
static_assert(std::is_standard_layout_v<CapabilityValue>);
static_assert(std::is_trivially_copyable_v<CapabilityValue>);

/// 编译期单字段描述符（仅携带字段字符串名与未支持时的安全回退值，不构成任何运行期聚合结构体）
template <typename T>
struct CapabilityKey {
    std::string_view Name{};
    T DefaultValue{};
};

struct DeviceMemoryInfo {
    MemoryArchitecture Architecture{MemoryArchitecture::DiscreteNarrowBar};
    uint64_t DeviceLocalBytes{0};
    uint64_t HostVisibleDeviceLocalBytes{0};
    uint64_t HostSharedBytes{0};
};

struct MemorySegmentBudget {
    uint64_t BudgetBytes{0};
    uint64_t UsageBytes{0};
};

struct GpuMemoryBudget {
    MemorySegmentBudget DeviceLocal;
    MemorySegmentBudget DeviceUpload;
    MemorySegmentBudget HostShared;
};

struct BufferMemoryProperties {
    bool IsDeviceLocal{false};
    bool IsHostVisible{false};
    bool IsHostCoherent{false};
    bool IsHostCached{false};
};

struct GpuDeviceCapabilities {
    DeviceDetail Detail;
    DeviceMemoryInfo Memory{};
    array<QueueCapabilities, static_cast<size_t>(QueueType::MAX_COUNT)> Queues{};
    // Allows a completed frame slot to reuse descriptor contents for identical bindings.
    // Validation devices always require fresh writes for resource tracking.
    bool CanRetainParameterBindings{false};
};

struct TextureSupportQuery {
    TextureDimension Dimension{TextureDimension::UNKNOWN};
    TextureFormat Format{TextureFormat::UNKNOWN};
    TextureUses Usage{TextureUse::UNKNOWN};

    friend bool operator==(const TextureSupportQuery&, const TextureSupportQuery&) noexcept = default;
};

struct TextureSupport {
    uint64_t MaxResourceSize{0};
    uint32_t MaxWidth{0}, MaxHeight{0}, MaxDepth{0};
    uint32_t MaxArrayLayers{0}, MaxMipLevels{0};
    SampleCountMask SampleCounts{};
    bool Supported{false};
    bool LinearFiltering{false};
    bool MinMaxFiltering{false};
    bool Blending{false};
};

struct AttachmentResolveSupport {
    ResolveModes DepthModes{}, StencilModes{};
    bool ColorAverage{false};
    bool IndependentResolve{false}, IndependentResolveNone{false};
};

// Classes

class GpuObject {
public:
    GpuObject() noexcept = default;
    virtual ~GpuObject() noexcept = default;
    GpuObject(const GpuObject&) = delete;
    GpuObject(GpuObject&&) = delete;
    GpuObject& operator=(const GpuObject&) = delete;
    GpuObject& operator=(GpuObject&&) = delete;

    virtual GpuObjectTags GetTag() const noexcept;

    virtual bool IsValid() const noexcept = 0;

    virtual void Destroy() noexcept = 0;
};

class PipelineCache : public GpuObject {
public:
    GpuObjectTags GetTag() const noexcept final;

    // Device/driver-specific bytes. An empty result is valid when persistence is unavailable.
    virtual vector<byte> GetData() const noexcept = 0;
};

class IDebugName {
public:
    virtual ~IDebugName() noexcept = default;

    virtual void SetDebugName(std::string_view name) noexcept = 0;
};

class IBindableGpuResource {
public:
    virtual ~IBindableGpuResource() noexcept = default;

    // A nonzero identity is stable for the object's lifetime and changes on address reuse.
    // Zero forbids reusing its descriptor contents across frames.
    virtual uint64_t GetBindingIdentity() const noexcept = 0;
};

class DeviceExtension {
public:
    DeviceExtension(const DeviceExtension&) = delete;
    DeviceExtension& operator=(const DeviceExtension&) = delete;

protected:
    DeviceExtension() noexcept = default;
    virtual ~DeviceExtension() noexcept = default;
};

class Device : public enable_shared_from_this<Device>, public GpuObject {
public:
    virtual ~Device() noexcept = default;

    GpuObjectTags GetTag() const noexcept final;

    virtual bool IsDeviceLost() const noexcept = 0;

    virtual GpuBackend GetBackend() noexcept = 0;

    virtual Nullable<DeviceExtension*> QueryExtension(std::string_view name) noexcept = 0;

    template <std::derived_from<DeviceExtension> T>
    [[nodiscard]] Nullable<T*> GetExtension() noexcept {
        return dynamic_cast<T*>(QueryExtension(T::ExtensionName()).Get());
    }

    /// 唯一虚查询入口：未识别或不支持的字段返回 CapabilityValue{} (Kind == None)
    virtual CapabilityValue QueryCapability(std::string_view name) const noexcept = 0;

    /// 通过强类型字段 Key 获取（自动推导返回类型 T 并使用该字段专属安全默认值）
    template <typename T>
    [[nodiscard]] T GetCapability(CapabilityKey<T> key) const noexcept {
        return QueryCapability(key.Name).template ValueOr<T>(key.DefaultValue);
    }

    template <typename T>
    [[nodiscard]] std::optional<std::remove_cv_t<T>> TryGetCapability(CapabilityKey<T> key) const noexcept {
        return QueryCapability(key.Name).template TryAs<T>();
    }

    /// 纯裸字符串直接获取（无需包含 capabilities.h，适合动态查询或跨模块解耦调用）
    template <typename T>
    [[nodiscard]] std::optional<std::remove_cv_t<T>> TryGetCapability(std::string_view name) const noexcept {
        return QueryCapability(name).template TryAs<T>();
    }

    template <typename T>
    [[nodiscard]] std::remove_cv_t<T> GetCapabilityOr(std::string_view name, std::type_identity_t<std::remove_cv_t<T>> fallback = {}) const noexcept {
        return QueryCapability(name).template ValueOr<T>(fallback);
    }

    virtual const GpuDeviceCapabilities& GetCapabilities() const noexcept = 0;

    virtual GpuMemoryBudget QueryMemoryBudget() const noexcept = 0;

    virtual TextureSupport QueryTextureSupport(const TextureSupportQuery& query) const noexcept = 0;

    virtual AttachmentResolveSupport QueryAttachmentResolveSupport(TextureFormat format, uint32_t samples) const noexcept = 0;

    virtual Nullable<CommandQueue*> GetCommandQueue(QueueType type, uint32_t slot = 0) noexcept = 0;

    virtual Nullable<unique_ptr<CommandAllocator>> CreateCommandAllocator(CommandQueue* queue) noexcept = 0;

    virtual Nullable<unique_ptr<CommandBuffer>> CreateCommandBuffer(CommandAllocator* allocator) noexcept = 0;

    virtual Nullable<unique_ptr<Fence>> CreateFence() noexcept = 0;

    virtual Nullable<unique_ptr<QueryPool>> CreateQueryPool(const QueryPoolDescriptor& desc) noexcept = 0;

    virtual Nullable<unique_ptr<Buffer>> CreateBuffer(const BufferDescriptor& desc) noexcept = 0;

    virtual Nullable<unique_ptr<Texture>> CreateTexture(const TextureDescriptor& desc) noexcept = 0;

    virtual Nullable<unique_ptr<TextureView>> CreateTextureView(const TextureViewDescriptor& desc) noexcept = 0;

    virtual Nullable<unique_ptr<Shader>> CreateShader(const ShaderDescriptor& desc) noexcept = 0;

    virtual Nullable<unique_ptr<BindingGroupLayout>> CreateBindingGroupLayout(const BindingGroupLayoutDescriptor& desc) noexcept = 0;

    virtual Nullable<unique_ptr<PipelineLayout>> CreatePipelineLayout(const PipelineLayoutDescriptor& desc) noexcept = 0;

    virtual Nullable<unique_ptr<ShaderParameterSet>> CreateShaderParameterSet(const ShaderParameterSetDescriptor& desc) noexcept = 0;

    virtual Nullable<unique_ptr<PipelineCache>> CreatePipelineCache(std::span<const byte> = {}) noexcept;

    virtual Nullable<unique_ptr<GraphicsPipelineState>> CreateGraphicsPipelineState(const GraphicsPipelineStateDescriptor& desc) noexcept = 0;

    virtual Nullable<unique_ptr<ComputePipelineState>> CreateComputePipelineState(const ComputePipelineStateDescriptor& desc) noexcept = 0;

    virtual Nullable<unique_ptr<Sampler>> CreateSampler(const SamplerDescriptor& desc) noexcept = 0;

    virtual Nullable<Sampler*> GetOrCreateSampler(const SamplerDescriptor& desc) noexcept = 0;
};

class CommandQueue : public GpuObject {
public:
    virtual ~CommandQueue() noexcept = default;

    GpuObjectTags GetTag() const noexcept final;

    virtual bool Submit(const CommandQueueSubmitDescriptor& desc) noexcept = 0;

    virtual void Wait() noexcept = 0;

    virtual QueueType GetQueueType() const noexcept = 0;

    // Zero means this queue cannot record regular timestamp queries.
    virtual uint32_t GetTimestampValidBits() const noexcept;

    /// Success associates this queue's GPU clock with CpuDomain. Call interval is
    /// observation latency, not a bound on hardware error. Never submits or waits.
    virtual TimestampClockCalibrationResult GetTimestampClockCalibration() const noexcept = 0;
};

/// Single recording thread, one queue. Children must be destroyed before their allocator.
/// D3D12 owns one native allocator and permits one open recording. Vulkan owns one pool
/// and permits interleaved recordings; all access to the pool and its children is serialized.
class CommandAllocator : public GpuObject, public IDebugName {
public:
    virtual ~CommandAllocator() noexcept = default;

    GpuObjectTags GetTag() const noexcept final;

    /// Caller must finish all recording and GPU use, and discard unsubmitted old recordings.
    /// Invalidates every child's recording and releases its temporary CPU/GPU references; never waits.
    virtual void Reset() noexcept = 0;
};

class CommandBuffer : public GpuObject, public IDebugName {
public:
    virtual ~CommandBuffer() noexcept = default;

    GpuObjectTags GetTag() const noexcept final;

    /// Begin once after creation or parent Reset, using the allocator bound at creation.
    /// Never resets shared storage. On D3D12, no sibling may have an open recording.
    virtual void Begin() noexcept = 0;

    virtual void End() noexcept = 0;

    virtual void PushDebugGroup(std::string_view name) noexcept = 0;

    virtual void PopDebugGroup() noexcept = 0;

    virtual void ResourceBarrier(std::span<const ResourceBarrierDescriptor> barriers) noexcept = 0;

    /// Requires a recording direct command buffer outside a pass and a valid render scope.
    /// Returns null on native acquisition failure or when RHI validation rejects the scope.
    virtual Nullable<unique_ptr<GraphicsCommandEncoder>> BeginRenderPass(const RenderPassBeginDescriptor& desc) noexcept = 0;

    /// Takes ownership of encoder on entry and destroys it before returning; validation failure aborts.
    virtual void EndRenderPass(unique_ptr<GraphicsCommandEncoder> encoder) noexcept = 0;

    virtual Nullable<unique_ptr<ComputeCommandEncoder>> BeginComputePass() noexcept = 0;

    /// Takes ownership of encoder on entry and destroys it before returning; validation failure aborts.
    virtual void EndComputePass(unique_ptr<ComputeCommandEncoder> encoder) noexcept = 0;

    virtual void CopyBufferToBuffer(Buffer* dst, uint64_t dstOffset, Buffer* src, uint64_t srcOffset, uint64_t size) noexcept = 0;

    virtual void CopyBufferToTexture(Texture* dst, SubresourceRange dstRange, Buffer* src, uint64_t srcOffset) noexcept = 0;

    virtual bool CopyTextureToBufferRegion(const TextureToBufferCopyDescriptor&) noexcept = 0;

    virtual bool CopyBufferToTextureRegion(const BufferToTextureCopyDescriptor&) noexcept = 0;

    virtual void CopyTextureToBuffer(Buffer* dst, uint64_t dstOffset, Texture* src, SubresourceRange srcRange) noexcept = 0;

    virtual void CopyTextureToTexture(const TextureCopyDescriptor& desc) noexcept = 0;

    virtual void ResolveTexture(const TextureResolveDescriptor& desc) noexcept = 0;

    virtual void ResetQueryPool(QueryPool* pool, uint32_t firstIndex, uint32_t count) noexcept = 0;

    virtual void WriteTimestamp(const QueryTimestampDescriptor& desc) noexcept = 0;

    virtual void ResolveQueryData(const QueryResolveDescriptor& desc) noexcept = 0;
};

class QueryPool : public GpuObject, public IDebugName {
public:
    virtual ~QueryPool() noexcept = default;

    GpuObjectTags GetTag() const noexcept final;

    virtual QueryType GetType() const noexcept = 0;

    virtual uint32_t GetCount() const noexcept = 0;

    virtual TimestampQueryCalibration GetTimestampCalibration(CommandQueue* queue) const noexcept = 0;
};

/// Use only during the corresponding pass. Bind a matching pipeline before setting parameters.
/// After a layout change or subpass transition, bind all required groups before drawing or dispatching.
class CommandEncoder : public GpuObject {
public:
    virtual ~CommandEncoder() noexcept = default;

    GpuObjectTags GetTag() const noexcept override;

    virtual CommandBuffer* GetCommandBuffer() const noexcept = 0;

    virtual void BindShaderParameterSet(uint32_t groupIndex, ShaderParameterSet* set, std::span<const ShaderParameterDynamicOffset> dynamicOffsets = {}) noexcept = 0;

    // The handle already names one push declaration in the bound layout, so there is no group
    // parameter: a D3D12 declaration may fan out to several RootConstants destinations and a Vulkan
    // variant has at most one active push block.
    /// Update a 4-byte-aligned subrange of the current pipeline push block.
    virtual bool SetPushConstants(uint32_t pushId, uint32_t byteOffset, std::span<const byte> data) noexcept = 0;
};

class GraphicsCommandEncoder : public CommandEncoder {
public:
    virtual ~GraphicsCommandEncoder() noexcept = default;

    GpuObjectTags GetTag() const noexcept final;

    virtual void SetViewport(Viewport vp) noexcept = 0;

    virtual void SetScissor(Rect rect) noexcept = 0;

    // Both faces share the reference. BeginRenderPass resets it to zero; PSO changes preserve it.
    // May be set before binding a PSO. The value is used only when stencil testing is enabled.
    virtual void SetStencilReference(uint8_t reference) noexcept = 0;

    // 先绑定 VB、后绑定 PSO，以及切换 PSO 时由后端自动重新绑定 VB，均依赖 RHI 后端行为，不保证正确性。
    // 可移植的调用顺序是先绑定 PSO，再绑定其使用的 VB；切换 PSO 后应显式重新绑定 VB。
    virtual void BindVertexBuffers(std::span<const VertexBufferBinding> bindings) noexcept = 0;

    virtual void BindIndexBuffer(IndexBufferView ibv) noexcept = 0;

    // 不保证自动更新已有 VB 的绑定；绑定顺序约定见 BindVertexBuffers。
    virtual void BindGraphicsPipelineState(GraphicsPipelineState* pso) noexcept = 0;

    virtual void Draw(uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance) noexcept = 0;

    virtual void DrawIndexed(uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t vertexOffset, uint32_t firstInstance) noexcept = 0;

    virtual void DrawIndirect(Buffer* argumentBuffer, uint64_t argumentOffset, uint32_t drawCount = 1) noexcept = 0;

    virtual void DrawIndexedIndirectCount(Buffer* argumentBuffer, uint64_t argumentOffset, Buffer* countBuffer, uint64_t countOffset, uint32_t maxDrawCount) noexcept = 0;
    virtual void DrawIndexedIndirect(Buffer* argumentBuffer, uint64_t argumentOffset, uint32_t drawCount = 1) noexcept = 0;
};

class ComputeCommandEncoder : public CommandEncoder {
public:
    virtual ~ComputeCommandEncoder() noexcept = default;

    GpuObjectTags GetTag() const noexcept final;

    virtual void BindComputePipelineState(ComputePipelineState* pso) noexcept = 0;

    virtual void Dispatch(uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ) noexcept = 0;

    virtual void DispatchIndirect(Buffer* argumentBuffer, uint64_t argumentOffset) noexcept = 0;
};

class Fence : public GpuObject, public IDebugName {
public:
    virtual ~Fence() noexcept = default;

    GpuObjectTags GetTag() const noexcept final;

    // Zero checks once. A finite wait that expires reports Timeout.
    virtual FenceStatus WaitForStatus(uint64_t value, uint64_t timeoutNs) noexcept = 0;

    // Host timeline signal. Serialize signals to the same fence and never decrease the value.
    virtual bool Signal(uint64_t value) noexcept = 0;

    virtual uint64_t GetCompletedValue() const noexcept = 0;

    virtual void Wait(uint64_t value) noexcept = 0;
};

class Resource : public GpuObject, public IDebugName {
public:
    virtual ~Resource() noexcept = default;
};

class ResourceView : public GpuObject, public IDebugName {
public:
    virtual ~ResourceView() noexcept = default;
};

class Buffer : public Resource, public IBindableGpuResource {
public:
    virtual ~Buffer() noexcept = default;

    GpuObjectTags GetTag() const noexcept final;

    // Physical memory type selected for this allocation.
    virtual BufferMemoryProperties GetMemoryProperties() const noexcept = 0;

    // Mappable buffers retain this base address until destruction.
    virtual Nullable<void*> GetMappedData() noexcept = 0;

    virtual bool FlushMappedRange(BufferRange range) noexcept = 0;

    virtual bool InvalidateMappedRange(BufferRange range) noexcept = 0;

    virtual BufferDescriptor GetDesc() const noexcept = 0;
};

class Texture : public Resource {
public:
    virtual ~Texture() noexcept = default;

    GpuObjectTags GetTag() const noexcept final;

    virtual TextureDescriptor GetDesc() const noexcept = 0;
};

class TextureView : public ResourceView, public IBindableGpuResource {
public:
    virtual ~TextureView() noexcept = default;

    GpuObjectTags GetTag() const noexcept final;

    virtual TextureViewDescriptor GetDesc() const noexcept = 0;
};

class Shader : public GpuObject {
public:
    virtual ~Shader() noexcept = default;

    GpuObjectTags GetTag() const noexcept final;

    virtual ShaderStages GetStages() const noexcept = 0;
};

class BindingGroupLayout : public GpuObject, public IDebugName {
public:
    virtual ~BindingGroupLayout() noexcept = default;

    GpuObjectTags GetTag() const noexcept final;

    // Returned spans are borrowed until this layout is destroyed.
    virtual BindingGroupLayoutDescriptor GetDesc() const noexcept = 0;
};

class PipelineLayout : public GpuObject, public IDebugName {
public:
    virtual ~PipelineLayout() noexcept = default;

    GpuObjectTags GetTag() const noexcept final;

    virtual PipelineLayoutDescriptor GetDesc() const noexcept = 0;
};

/// Supply resources compatible with the declared binding, usage, range and alignment.
/// Finish writes before binding. Keep the set and resources alive until the command epoch ends.
class ShaderParameterSet : public GpuObject {
public:
    virtual ~ShaderParameterSet() noexcept = default;

    GpuObjectTags GetTag() const noexcept final;

    virtual bool Set(uint32_t bindingId, uint32_t arrayElement, ShaderParameterValue value) noexcept = 0;

    /// Flush all descriptor table updates successfully before binding. Vulkan also flushes
    /// pending descriptor writes on bind. A failed flush can be retried after freeing storage.
    virtual bool FlushWrites() noexcept = 0;

    /// Caller must have ended every command epoch using this set before reuse.
    virtual void ResetBindingsForReuse() noexcept = 0;
};

class PipelineState : public GpuObject, public IDebugName {
public:
    virtual ~PipelineState() noexcept = default;

    GpuObjectTags GetTag() const noexcept override;

    // 返回该管线借用的 PipelineLayout；对象无效时返回空。
    virtual Nullable<PipelineLayout*> GetLayout() const noexcept = 0;
};

class GraphicsPipelineState : public PipelineState {
public:
    virtual ~GraphicsPipelineState() noexcept = default;

    GpuObjectTags GetTag() const noexcept final;
};

class ComputePipelineState : public PipelineState {
public:
    virtual ~ComputePipelineState() noexcept = default;

    GpuObjectTags GetTag() const noexcept final;
};

class Sampler : public GpuObject, public IDebugName, public IBindableGpuResource {
public:
    virtual ~Sampler() noexcept = default;

    GpuObjectTags GetTag() const noexcept final;
};

// Function declarations

constexpr BufferSyncState MergeReadOnlyBufferSync(BufferSyncState a, BufferSyncState b) noexcept {
    RADRAY_ASSERT(!((a.Access | b.Access) & (AccessFlag::ShaderWrite | AccessFlag::CopyWrite | AccessFlag::HostWrite | AccessFlag::MemoryWrite)));
    return {a.Stages | b.Stages, a.Access | b.Access};
}

AttachmentSignature GetAttachmentSignature(const GraphicsPipelineStateDescriptor& desc);
SubresourceRange ResolveSubresourceRange(const TextureDescriptor& desc, SubresourceRange range) noexcept;
std::optional<SubresourceRange> NormalizeSubresourceRange(const TextureDescriptor& desc, SubresourceRange range) noexcept;
bool ValidTextureHints(const TextureDescriptor& desc) noexcept;
bool AreWaitStagesSupported(QueueType queue, PipelineStages stages) noexcept;
bool IsValidShaderStages(ShaderStages stages) noexcept;
bool IsValidSamplerDescriptor(const SamplerDescriptor& s) noexcept;
bool IsValidBindingMapping(const BindingDescriptor& b, GpuBackend backend) noexcept;
bool BindingMappingsOverlap(const BindingDescriptor& a, const BindingDescriptor& b, GpuBackend backend) noexcept;
bool IsValidPushConstantRange(const PushConstantDescriptor& p, GpuBackend backend) noexcept;
BindingRegisterClass GetBindingRegisterClass(BindingKind kind) noexcept;
bool IsWritableBinding(BindingKind kind) noexcept;
bool CanBeRootDescriptor(BindingKind kind) noexcept;
TextureSyncState TextureSyncForAspect(TextureSyncState state, TextureAspect aspect) noexcept;
bool IsDepthStencilViewUsage(TextureViewUsage usage) noexcept;
bool IsDepthReadOnly(TextureViewUsage usage) noexcept;
bool IsStencilReadOnly(TextureViewUsage usage) noexcept;
uint32_t GetVertexFormatSizeInBytes(VertexFormat format) noexcept;
bool IsDepthStencilFormat(TextureFormat format) noexcept;
TextureAspects GetTextureFormatAspects(TextureFormat format) noexcept;
bool IsUintFormat(TextureFormat format) noexcept;
bool IsSintFormat(TextureFormat format) noexcept;
uint32_t GetIndexFormatSizeInBytes(IndexFormat format) noexcept;
IndexFormat SizeInBytesToIndexFormat(uint32_t size) noexcept;
TextureFormatBlockInfo GetTextureFormatBlockInfo(TextureFormat format) noexcept;
bool IsBlockCompressedFormat(TextureFormat format) noexcept;
uint32_t GetTextureFormatBytesPerPixel(TextureFormat format) noexcept;
PipelineStages SupportedStages(QueueType queue) noexcept;
BarrierTextureDescriptor MakeTextureBarrier(
    Texture* target, TextureSyncState before, TextureSyncState after,
    SubresourceRange range = SubresourceRange::AllSub(), bool discardContent = false,
    bool afterWait = false) noexcept;
BarrierBufferDescriptor MakeBufferBarrier(
    Buffer* target, BufferSyncState before, BufferSyncState after,
    BufferRange range = BufferRange::AllRange(), bool afterWait = false) noexcept;

std::string_view format_as(ShaderStage v) noexcept;
std::string_view format_as(ShaderBlobCategory v) noexcept;
std::string_view format_as(VertexFormat v) noexcept;
std::string_view format_as(GpuBackend v) noexcept;
std::string_view format_as(TextureFormat v) noexcept;
std::string_view format_as(TextureAspect value) noexcept;
std::string_view format_as(SampleCount value) noexcept;
std::string_view format_as(QueueType v) noexcept;
std::string_view format_as(PolygonMode v) noexcept;
std::string_view format_as(LineRasterizationMode v) noexcept;
std::string_view format_as(TextureDimension v) noexcept;
std::string_view format_as(PipelineStage v) noexcept;
std::string_view format_as(AccessFlag v) noexcept;
std::string_view format_as(ResolveMode v) noexcept;
std::string_view format_as(TextureLayout v) noexcept;
std::string_view format_as(TextureViewUsage v) noexcept;
std::string_view format_as(GpuObjectTag v) noexcept;
std::string_view format_as(FenceStatus v) noexcept;

// Constant expressions

constexpr uint32_t TextureFormatBlockInfo::Columns(uint32_t width) const noexcept { return width / BlockWidth + (width % BlockWidth != 0); }

constexpr uint32_t TextureFormatBlockInfo::Rows(uint32_t height) const noexcept { return height / BlockHeight + (height % BlockHeight != 0); }

constexpr uint64_t BufferRange::All() noexcept {
    return std::numeric_limits<uint64_t>::max();
}

constexpr BufferRange BufferRange::AllRange() noexcept {
    return BufferRange{0, BufferRange::All()};
}

constexpr SubresourceRange SubresourceRange::AllSub() noexcept {
    return SubresourceRange{0, SubresourceRange::All, 0, SubresourceRange::All};
}

constexpr PrimitiveState PrimitiveState::Default() noexcept {
    return {
        .Topology = PrimitiveTopology::TriangleList,
        .FaceClockwise = FrontFace::CW,
        .Cull = CullMode::Back,
        .Poly = PolygonMode::Fill,
        .LineRasterization = LineRasterizationMode::Default,
        .StripIndexFormat = std::nullopt,
        .UnclippedDepth = true,
        .Conservative = false};
}

constexpr StencilState StencilState::Default() noexcept {
    return {
        {
            CompareFunction::Always,
            StencilOperation::Keep,
            StencilOperation::Keep,
            StencilOperation::Keep,
        },
        {
            CompareFunction::Always,
            StencilOperation::Keep,
            StencilOperation::Keep,
            StencilOperation::Keep,
        },
        DefaultMask,
        DefaultMask};
}

constexpr DepthStencilState DepthStencilState::Default() noexcept {
    return {
        TextureFormat::D32_FLOAT,
        CompareFunction::Less,
        {
            0,
            0.0f,
            0.0f,
        },
        std::nullopt,
        true,
        true};
}

constexpr MultiSampleState MultiSampleState::Default() noexcept {
    return {
        1,
        0xFFFFFFFF,
        false};
}

constexpr BlendState BlendState::Default() noexcept {
    return {
        {BlendFactor::One,
         BlendFactor::Zero,
         BlendOperation::Add},
        {BlendFactor::One,
         BlendFactor::Zero,
         BlendOperation::Add}};
}

constexpr ColorTargetState ColorTargetState::Default(TextureFormat format) noexcept {
    return {
        format,
        std::nullopt,
        ColorWrite::All};
}

}  // namespace radray::gpu
