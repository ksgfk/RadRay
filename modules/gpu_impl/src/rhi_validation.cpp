#include <radray/gpu_impl/rhi_validation.h>
#include <radray/gpu/capabilities.h>
#include <radray/gpu/tiled_pass.h>
#include <radray/gpu/types.h>
#include <radray/enum_flags.h>
#include <radray/inline_vector.h>
#include <radray/intrusive_ptr.h>
#include <radray/nullable.h>
#include <radray/gpu/low_latency.h>
#include "external_resource.h"
#include "swap_chain.h"
#include <radray/gpu/swap_chain.h>
#include <radray/gpu/vulkan_extension.h>
#include <radray/types.h>
#include <radray/gpu/validation.h>

#include <radray/logger.h>

#include <limits>
#include <radray/gpu/external_resource.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <mutex>
#include <type_traits>
#include <typeinfo>
#include <utility>
#include <variant>
#include <radray/basic_math.h>

#include <magic_enum/magic_enum.hpp>
#ifdef RADRAY_ENABLE_D3D12
#include "d3d12/rhi_validation_d3d12.h"
#include <radray/gpu_impl/backend/d3d12_impl.h>
#include <radray/gpu_impl/backend/d3d12_helper.h>
#include <dxgi.h>
#endif
#ifdef RADRAY_ENABLE_VULKAN
#include "vk/rhi_validation_vulkan.h"
#include <radray/gpu_impl/backend/swap_chain_vulkan.h>
#include <radray/gpu_impl/backend/vulkan_impl.h>
#include <radray/gpu_impl/backend/vulkan_helper.h>
#include <radray/gpu_impl/backend/vulkan_render_pass.h>
#else
#include <radray/utility.h>
#endif

namespace radray::gpu::detail {
namespace {

struct ObjectRecord;

struct ValidationDeviceCaps {
    uint64_t MaxBufferSize{0};
    uint64_t MaxUniformBufferRange{0};
    uint64_t MaxStorageBufferRange{0};
    uint64_t BufferCopyOffsetAlignment{1};
    uint64_t TextureDataPlacementAlignment{1};
    uint32_t TextureDataPitchAlignment{1};
    uint64_t CBufferOffsetAlignment{1};
    uint64_t StorageBufferOffsetAlignment{1};
    uint64_t TexelBufferOffsetAlignment{1};
    uint32_t MaxTexture1DDimension{0};
    uint32_t MaxTexture2DDimension{0};
    uint32_t MaxTexture3DDimension{0};
    uint32_t MaxTextureArrayLayers{0};
    uint32_t MaxPushConstantBytes{0};
    bool DescriptorIndexing{false};
    float MaxSamplerAnisotropy{1.0f};
    float MinSamplerLodBias{0.0f};
    float MaxSamplerLodBias{0.0f};
    bool SamplerAnisotropy{false};
    bool SamplerAnisotropyPointMip{false};
    bool SamplerMirrorClampToEdge{false};
    bool SamplerFilterMinmax{false};
    bool SamplerUnnormalizedCoordinates{false};
    bool SamplerIntegerBorderColor{false};
    uint32_t MaxColorAttachments{0};
    uint32_t MaxVertexInputBindings{0};
    bool NarrowQuadrilateralLines{false};
    uint32_t MaxDrawIndirectCount{0};
    bool IndirectDraw{false};
    bool IndirectDrawCount{false};
    bool IndirectDispatch{false};
    bool IndependentDepthStencilTransitions{false};
    bool TimestampQueries{false};
    bool SupportsNativeTiledPass{false};
};

ValidationDeviceCaps ReadValidationCaps(const Device& device) noexcept {
    ValidationDeviceCaps caps{};
    caps.MaxBufferSize = device.GetCapability(capabilities::MaxBufferSize);
    caps.MaxUniformBufferRange = device.GetCapability(capabilities::MaxUniformBufferRange);
    caps.MaxStorageBufferRange = device.GetCapability(capabilities::MaxStorageBufferRange);
    caps.BufferCopyOffsetAlignment = device.GetCapability(capabilities::BufferCopyOffsetAlignment);
    caps.TextureDataPlacementAlignment = device.GetCapability(capabilities::TextureDataPlacementAlignment);
    caps.TextureDataPitchAlignment = device.GetCapability(capabilities::TextureDataPitchAlignment);
    caps.CBufferOffsetAlignment = device.GetCapability(capabilities::CBufferOffsetAlignment);
    caps.StorageBufferOffsetAlignment = device.GetCapability(capabilities::StorageBufferOffsetAlignment);
    caps.TexelBufferOffsetAlignment = device.GetCapability(capabilities::TexelBufferOffsetAlignment);
    caps.MaxTexture1DDimension = device.GetCapability(capabilities::MaxTexture1DDimension);
    caps.MaxTexture2DDimension = device.GetCapability(capabilities::MaxTexture2DDimension);
    caps.MaxTexture3DDimension = device.GetCapability(capabilities::MaxTexture3DDimension);
    caps.MaxTextureArrayLayers = device.GetCapability(capabilities::MaxTextureArrayLayers);
    caps.MaxPushConstantBytes = device.GetCapability(capabilities::MaxPushConstantBytes);
    caps.DescriptorIndexing = device.GetCapability(capabilities::DescriptorIndexing);
    caps.MaxSamplerAnisotropy = device.GetCapability(capabilities::MaxSamplerAnisotropy);
    caps.MinSamplerLodBias = device.GetCapability(capabilities::MinSamplerLodBias);
    caps.MaxSamplerLodBias = device.GetCapability(capabilities::MaxSamplerLodBias);
    caps.SamplerAnisotropy = device.GetCapability(capabilities::SamplerAnisotropy);
    caps.SamplerAnisotropyPointMip = device.GetCapability(capabilities::SamplerAnisotropyPointMip);
    caps.SamplerMirrorClampToEdge = device.GetCapability(capabilities::SamplerMirrorClampToEdge);
    caps.SamplerFilterMinmax = device.GetCapability(capabilities::SamplerFilterMinmax);
    caps.SamplerUnnormalizedCoordinates = device.GetCapability(capabilities::SamplerUnnormalizedCoordinates);
    caps.SamplerIntegerBorderColor = device.GetCapability(capabilities::SamplerIntegerBorderColor);
    caps.MaxColorAttachments = device.GetCapability(capabilities::MaxColorAttachments);
    caps.MaxVertexInputBindings = device.GetCapability(capabilities::MaxVertexInputBindings);
    caps.NarrowQuadrilateralLines = device.GetCapability(capabilities::NarrowQuadrilateralLines);
    caps.MaxDrawIndirectCount = device.GetCapability(capabilities::MaxDrawIndirectCount);
    caps.IndirectDraw = device.GetCapability(capabilities::IndirectDraw);
    caps.IndirectDrawCount = device.GetCapability(capabilities::IndirectDrawCount);
    caps.IndirectDispatch = device.GetCapability(capabilities::IndirectDispatch);
    caps.IndependentDepthStencilTransitions = device.GetCapability(capabilities::IndependentDepthStencilTransitions);
    caps.TimestampQueries = device.GetCapability(capabilities::TimestampQueries);
    caps.SupportsNativeTiledPass = device.GetCapability(capabilities::SupportsNativeTiledPass);
    return caps;
}

struct ValidationContext {
    // Backend-specific checks require the actual implementation. A proxy device may
    // expose the same public backend without owning native command or view objects.
    shared_ptr<Device> NativeDevice;
#ifdef RADRAY_ENABLE_D3D12
    Nullable<d3d12::DeviceD3D12*> D3D12Device{nullptr};
#endif
#ifdef RADRAY_ENABLE_VULKAN
    Nullable<Device*> PublicDevice{nullptr};
    Nullable<vulkan::DeviceVulkan*> VulkanDevice{nullptr};
#endif
    GpuValidationOptions Options;
    ValidationDeviceCaps Caps{};
    mutable std::mutex Mutex;
    uint64_t NextObjectId{1};
    unordered_map<const GpuObject*, ObjectRecord*> Objects;
    size_t LiveOwned{0};

    bool Reject(std::string_view operation, std::string_view reason) const noexcept {
        const auto message = radray::format("RHI validation: {}: {}", operation, reason);
        if (Options.LogCallback)
            Options.LogCallback(LogLevel::Err, message, Options.LogUserData);
        else
            RADRAY_ERR_LOG("{}", message);
        return false;
    }

    void Fatal(std::string_view operation, std::string_view reason) const noexcept {
        Reject(operation, reason);
        RADRAY_ABORT("RHI validation: {}: {}", operation, reason);
    }

    Nullable<ObjectRecord*> Find(const GpuObject* object) const noexcept {
        std::lock_guard lock{Mutex};
        const auto found = Objects.find(object);
        return found == Objects.end() ? Nullable<ObjectRecord*>{nullptr} : found->second;
    }
};

struct ObjectRecord {
    shared_ptr<ValidationContext> Context;
    GpuObject* Native;
    GpuObject* Public;
    bool Owned;
    uint64_t ObjectId;
    std::atomic<bool> Live{true};
    bool Open{false};
    size_t Dependents{0};
    vector<ObjectRecord*> Dependencies;
    string Name;

    ObjectRecord(shared_ptr<ValidationContext> context, GpuObject* native, GpuObject* object, bool owned)
        : Context(std::move(context)), Native(native), Public(object), Owned(owned) {
        std::lock_guard lock{Context->Mutex};
        if (!Context->NextObjectId) RADRAY_ABORT("RHI validation: object IDs exhausted");
        ObjectId = Context->NextObjectId++;
        Context->Objects.emplace(Public, this);
        if (Owned) ++Context->LiveOwned;
    }

    virtual ~ObjectRecord() noexcept {
        Retire();
        std::lock_guard lock{Context->Mutex};
        Context->Objects.erase(Public);
    }

    bool Ready(std::string_view operation) const noexcept {
        return (Live && Context->NativeDevice->IsValid() && Native->IsValid()) ||
               Context->Reject(operation, "object is destroyed or invalid");
    }

    bool CanDestroy() const noexcept {
        if (Open) return false;
        std::lock_guard lock{Context->Mutex};
        // The caller reports after releasing the lock, including callbacks from other workers.
        return Dependents == 0;
    }

    void AddDependency(ObjectRecord* dependency) {
        if (std::find(Dependencies.begin(), Dependencies.end(), dependency) != Dependencies.end()) return;
        std::lock_guard lock{Context->Mutex};
        ++dependency->Dependents;
        Dependencies.push_back(dependency);
    }

    void RemoveDependency(ObjectRecord* dependency) noexcept {
        const auto found = std::find(Dependencies.begin(), Dependencies.end(), dependency);
        if (found == Dependencies.end()) return;
        std::lock_guard lock{Context->Mutex};
        --dependency->Dependents;
        Dependencies.erase(found);
    }

    void Retire() noexcept {
        if (!Live) return;
        std::lock_guard lock{Context->Mutex};
        for (auto* dependency : Dependencies) --dependency->Dependents;
        Dependencies.clear();
        Live = false;
        if (Owned) --Context->LiveOwned;
    }
};

template <class T>
class ValidatedObject : public T, public ObjectRecord {
public:
    ValidatedObject(shared_ptr<ValidationContext> context, unique_ptr<T> native)
        : ObjectRecord(std::move(context), native.get(), static_cast<T*>(this), true), _owned(std::move(native)) {}
    ValidatedObject(shared_ptr<ValidationContext> context, T* native)
        : ObjectRecord(std::move(context), native, static_cast<T*>(this), false) {}
    ~ValidatedObject() noexcept override {
        if (Live && !CanDestroy()) Context->Fatal("destructor", "object still has dependents or an open recording");
        if (Live && Owned) Native->Destroy();
        Retire();
    }
    bool IsValid() const noexcept override { return Live && Context->NativeDevice->IsValid() && Native->IsValid(); }
    void Destroy() noexcept override {
        if (!Live) return;
        if (!Owned) {
            Context->Reject("Destroy", "object is borrowed from its owner");
            return;
        }
        if (!CanDestroy()) {
            Context->Reject("Destroy", "object still has dependents or an open recording");
            return;
        }
        Native->Destroy();
        Retire();
    }
    void ForwardDebugName(std::string_view name) noexcept {
        if (!Ready("SetDebugName")) return;
        Name = name;
        static_cast<IDebugName*>(static_cast<T*>(Native))->SetDebugName(name);
    }
    T* Real() const noexcept { return static_cast<T*>(Native); }
    unique_ptr<T> TakeNative() noexcept { return std::move(_owned); }

private:
    unique_ptr<T> _owned;
};

Nullable<ObjectRecord*> LookupRecord(const ValidationContext& context, GpuObject* object, std::string_view operation) noexcept {
    const auto record = context.Find(object);
    if (!record) {
        context.Reject(operation, "object is null, foreign, or not registered");
        return nullptr;
    }
    return record->Ready(operation) ? record : nullptr;
}

template <class T>
Nullable<T*> Lookup(const ValidationContext& context, T* object, std::string_view operation, Nullable<uint64_t*> objectId = nullptr) noexcept {
    const auto record = LookupRecord(context, object, operation);
    if (!record) return nullptr;
    auto* native = dynamic_cast<T*>(record->Native);
    if (!native) {
        context.Reject(operation, "object type mismatch");
        return nullptr;
    }
    if (objectId) *objectId.Get() = record->ObjectId;
    return native;
}

template <class Wrapper, class T>
Nullable<Wrapper*> WrapperOf(const ValidationContext& context, T* object, std::string_view operation) noexcept {
    static_assert(std::is_final_v<Wrapper>);
    const auto record = LookupRecord(context, object, operation);
    if (!record) return nullptr;
    if (typeid(*record.Get()) != typeid(Wrapper)) {
        context.Reject(operation, "object type mismatch");
        return nullptr;
    }
    return static_cast<Wrapper*>(record.Get());
}

template <class E>
bool ValidEnum(E value) noexcept { return magic_enum::enum_contains(value); }

bool RangeFits(uint64_t total, uint64_t offset, uint64_t size, bool allowEmpty = false) noexcept {
    return offset <= total && size <= total - offset && (allowEmpty || size != 0);
}

uint64_t RangeSize(const BufferDescriptor& desc, BufferRange range) noexcept {
    return range.Size == BufferRange::All() ? desc.Size - range.Offset : range.Size;
}

uint32_t ArrayLayers(const TextureDescriptor& desc) noexcept {
    return desc.Dim == TextureDimension::Dim3D ? 1 : desc.DepthOrArraySize;
}

bool Is3D(const TextureDescriptor& desc) noexcept { return desc.Dim == TextureDimension::Dim3D; }

// Half-open intervals. All endpoints originate in checked buffer ranges.
class BufferValidation final : public ValidatedObject<Buffer> {
public:
    uint64_t GetBindingIdentity() const noexcept override { return 0; }
    BufferValidation(shared_ptr<ValidationContext> context, unique_ptr<Buffer> native)
        : ValidatedObject(std::move(context), std::move(native)), Desc(Real()->GetDesc()) {}
    BufferDescriptor Desc;
    BufferMemoryProperties GetMemoryProperties() const noexcept override {
        return Ready("GetMemoryProperties") ? Real()->GetMemoryProperties() : BufferMemoryProperties{};
    }
    Nullable<void*> GetMappedData() noexcept override {
        return Ready("GetMappedData") ? Real()->GetMappedData() : nullptr;
    }
    bool ValidateMapped(BufferRange range, BufferUse usage, std::string_view operation) const noexcept {
        if (!Ready(operation) || Context->NativeDevice->IsDeviceLost()) return false;
        const bool mapped = usage == BufferUse::MapRead ? Desc.Memory == MemoryType::HostReadBack
                                                        : (Desc.Memory == MemoryType::HostUpload || Desc.Memory == MemoryType::DeviceUpload);
        return (mapped && Desc.Usage.HasFlag(usage) && Real()->GetMappedData() && BufferRangeFits(Desc.Size, range)) ||
               Context->Reject(operation, "mapped memory usage or range is invalid");
    }
    bool FlushMappedRange(BufferRange range) noexcept override {
        return ValidateMapped(range, BufferUse::MapWrite, "FlushMappedRange") && Real()->FlushMappedRange(range);
    }
    bool InvalidateMappedRange(BufferRange range) noexcept override {
        return ValidateMapped(range, BufferUse::MapRead, "InvalidateMappedRange") && Real()->InvalidateMappedRange(range);
    }
    BufferDescriptor GetDesc() const noexcept override {
        if (!Ready("GetDesc")) Context->Fatal("GetDesc", "cannot query a destroyed object");
        return Desc;
    }
    void SetDebugName(std::string_view name) noexcept override { ValidatedObject::ForwardDebugName(name); }
};

class TextureValidation final : public ValidatedObject<Texture> {
public:
    TextureValidation(shared_ptr<ValidationContext> context, unique_ptr<Texture> native)
        : ValidatedObject(std::move(context), std::move(native)), Desc(Real()->GetDesc()) {}
    TextureValidation(shared_ptr<ValidationContext> context, Texture* native)
        : ValidatedObject(std::move(context), native), Desc(Real()->GetDesc()) {}
    TextureDescriptor Desc;
    TextureDescriptor GetDesc() const noexcept override {
        if (!Ready("GetDesc")) Context->Fatal("GetDesc", "cannot query a destroyed object");
        return Desc;
    }
    void SetDebugName(std::string_view name) noexcept override { ValidatedObject::ForwardDebugName(name); }
};

class TextureViewValidation final : public ValidatedObject<TextureView> {
public:
    uint64_t GetBindingIdentity() const noexcept override { return 0; }
    TextureViewValidation(shared_ptr<ValidationContext> context, unique_ptr<TextureView> native, Texture* texture)
        : ValidatedObject(std::move(context), std::move(native)), Desc(Real()->GetDesc()) {
        Desc.Target = texture;
        AddDependency(Context->Find(texture).Get());
    }
    TextureViewDescriptor Desc;
    TextureViewDescriptor GetDesc() const noexcept override {
        if (!Ready("GetDesc")) Context->Fatal("GetDesc", "cannot query a destroyed object");
        return Desc;
    }
    void SetDebugName(std::string_view name) noexcept override { ValidatedObject::ForwardDebugName(name); }
};

class ShaderValidation final : public ValidatedObject<Shader> {
public:
    using ValidatedObject::ValidatedObject;
    ShaderStages GetStages() const noexcept override {
        if (!Ready("GetStages")) Context->Fatal("GetStages", "cannot query a destroyed shader");
        return Real()->GetStages();
    }
};

class SamplerValidation final : public ValidatedObject<Sampler> {
public:
    uint64_t GetBindingIdentity() const noexcept override { return 0; }
    using ValidatedObject::ValidatedObject;
    void SetDebugName(std::string_view name) noexcept override { ValidatedObject::ForwardDebugName(name); }
};

class FenceValidation final : public ValidatedObject<Fence> {
public:
    FenceValidation(shared_ptr<ValidationContext> context, unique_ptr<Fence> native, bool external = false)
        : ValidatedObject(std::move(context), std::move(native)), External(external) {}
    std::mutex SignalMutex;
    const bool External;
    uint64_t LastSignal{0};
    uint64_t SignalFloor() const noexcept {
        // An external timeline can advance on a different device between two submissions.
        return External ? std::max(LastSignal, Real()->GetCompletedValue()) : LastSignal;
    }
    bool Signal(uint64_t value) noexcept override {
        if (!Ready("Signal")) return false;
        std::lock_guard lock{SignalMutex};
        if (value == std::numeric_limits<uint64_t>::max()) return Context->Reject("Signal", "reserved fence value");
        if (value < Real()->GetCompletedValue()) return Context->Reject("Signal", "fence timeline value would decrease");
        if (!Real()->Signal(value)) return false;
        LastSignal = std::max(LastSignal, value);
        return true;
    }
    FenceStatus WaitForStatus(uint64_t value, uint64_t timeoutNs) noexcept override {
        if (!Ready("WaitForStatus")) Context->Fatal("WaitForStatus", "cannot wait on a destroyed fence");
        return Real()->WaitForStatus(value, timeoutNs);
    }
    uint64_t GetCompletedValue() const noexcept override {
        if (!Ready("GetCompletedValue")) Context->Fatal("GetCompletedValue", "cannot query a destroyed fence");
        return Real()->GetCompletedValue();
    }
    void Wait(uint64_t value) noexcept override {
        if (!Ready("Wait")) return;
        Real()->Wait(value);
    }
    void SetDebugName(std::string_view name) noexcept override { ValidatedObject::ForwardDebugName(name); }
};

class QueryPoolValidation final : public ValidatedObject<QueryPool> {
public:
    QueryPoolValidation(shared_ptr<ValidationContext> context, unique_ptr<QueryPool> native)
        : ValidatedObject(std::move(context), std::move(native)), Type(Real()->GetType()), Count(Real()->GetCount()) {}
    QueryType Type;
    uint32_t Count;
    QueryType GetType() const noexcept override {
        if (!Ready("GetType")) Context->Fatal("GetType", "cannot query a destroyed pool");
        return Type;
    }
    uint32_t GetCount() const noexcept override {
        if (!Ready("GetCount")) Context->Fatal("GetCount", "cannot query a destroyed pool");
        return Count;
    }
    TimestampQueryCalibration GetTimestampCalibration(CommandQueue* queue) const noexcept override {
        if (!Ready("GetTimestampCalibration")) Context->Fatal("GetTimestampCalibration", "cannot query a destroyed pool");
        const auto native = Lookup(*Context, queue, "GetTimestampCalibration");
        if (!native) Context->Fatal("GetTimestampCalibration", "queue is null, foreign, or invalid");
        return Real()->GetTimestampCalibration(native.Get());
    }
    void SetDebugName(std::string_view name) noexcept override { ValidatedObject::ForwardDebugName(name); }
};

struct BindingInfo {
    uint32_t Binding{0}, Count{0};
    BindingKind Kind{BindingKind::CBuffer};
    BindingFlags Flags{BindingFlag::None};
    bool Dynamic{false}, Immutable{false};
    std::optional<uint32_t> InputSlot{};
};
class BindingGroupLayoutValidation final : public ValidatedObject<BindingGroupLayout> {
public:
    using ValidatedObject::ValidatedObject;
    vector<BindingDescriptor> Descriptors;
    vector<BindingInfo> Bindings;
    bool HasVariableCount{false};
    uint32_t VariableMaxCount{0};
    BindingGroupLayoutDescriptor GetDesc() const noexcept override { return {Descriptors}; }
    bool Compatible(const BindingGroupLayoutValidation& source) const noexcept {
        if (this == &source) return true;
#ifdef RADRAY_ENABLE_VULKAN
        if (Context->VulkanDevice)
            return vulkan::CompatibleGroups(*vulkan::CastVkObject(Real()), *vulkan::CastVkObject(source.Real()));
#endif
#ifdef RADRAY_ENABLE_D3D12
        if (Context->D3D12Device)
            return d3d12::CompatibleGroups(*d3d12::CastD3D12Object(Real()), *d3d12::CastD3D12Object(source.Real()));
#endif
        return Descriptors == source.Descriptors;
    }
    Nullable<const BindingInfo*> Resolve(uint32_t id, std::string_view operation) const noexcept {
        if (!Ready(operation)) return nullptr;
        const auto found = std::find_if(Bindings.begin(), Bindings.end(), [&](const auto& b) { return b.Binding == id; });
        if (found == Bindings.end()) {
            Context->Reject(operation, "unknown group binding ID");
            return nullptr;
        }
        return &*found;
    }
    void SetDebugName(std::string_view name) noexcept override { ValidatedObject::ForwardDebugName(name); }
};
class PipelineLayoutValidation final : public ValidatedObject<PipelineLayout> {
public:
    using ValidatedObject::ValidatedObject;
    vector<PipelineLayoutGroupDescriptor> Groups;
    vector<PushConstantDescriptor> Pushes;
    PipelineLayoutDescriptor GetDesc() const noexcept override { return {Groups, Pushes}; }
    Nullable<BindingGroupLayoutValidation*> FindGroup(uint32_t slot) const noexcept {
        const auto group = std::find_if(Groups.begin(), Groups.end(), [&](const auto& g) { return g.GroupSlot == slot; });
        return group == Groups.end() ? Nullable<BindingGroupLayoutValidation*>{nullptr} : static_cast<BindingGroupLayoutValidation*>(group->Layout);
    }
    void SetDebugName(std::string_view name) noexcept override { ValidatedObject::ForwardDebugName(name); }
};

class ShaderParameterSetValidation final : public ValidatedObject<ShaderParameterSet> {
public:
    ShaderParameterSetValidation(shared_ptr<ValidationContext> context, unique_ptr<ShaderParameterSet> native, BindingGroupLayoutValidation* layout, uint32_t variableCount)
        : ValidatedObject(std::move(context), std::move(native)), Layout(layout), VariableDescriptorCount(variableCount), Values(layout->Bindings.size()) {
        AddDependency(layout);
        for (size_t i = 0; i < Values.size(); ++i) {
            const auto& binding = layout->Bindings[i];
            Values[i].resize(binding.Flags.HasFlag(BindingFlag::VariableCount) ? variableCount : binding.Count);
        }
    }
    BindingGroupLayoutValidation* Layout;
    uint32_t VariableDescriptorCount{0};
    std::atomic<bool> Sealed{false};
    struct Slot {
        ShaderParameterValue Value{};
        uint64_t ObjectId{};
        GpuObject* Object() const noexcept {
            if (const auto* buffer = std::get_if<ShaderBufferBinding>(&Value)) return buffer->Target;
            if (const auto* texel = std::get_if<ShaderTexelBufferBinding>(&Value)) return texel->Target;
            if (const auto* view = std::get_if<TextureView*>(&Value)) return *view;
            return *std::get_if<Sampler*>(&Value);
        }
    };
    vector<vector<Slot>> Values;
    bool PendingTables{};
    // The descriptor and format were checked at Set. Later uses must refer to the same live object,
    // even if the allocator has already reused a destroyed wrapper's address.
    bool LiveValue(const Slot& slot, std::string_view operation) const noexcept {
        if (!slot.ObjectId) return Context->Reject(operation, "required resource is unset");
        const auto record = LookupRecord(*Context, slot.Object(), operation);
        return record && (record->ObjectId == slot.ObjectId || Context->Reject(operation, "bound resource was replaced"));
    }
    bool ConvertValue(const BindingInfo& binding, ShaderParameterValue& value, uint64_t& objectId, std::string_view operation) const noexcept {
        const auto validateBuffer = [&](Buffer*& buffer, BufferRange range, bool texel, uint32_t stride, TextureFormat format) {
            const auto native = Lookup(*Context, buffer, operation, &objectId);
            if (!native) return false;
            const auto desc = buffer->GetDesc();
            const auto kind = binding.Kind;
            const auto usage = kind == BindingKind::CBuffer ? BufferUse::CBuffer : kind == BindingKind::RWStructuredBuffer || kind == BindingKind::RWRawBuffer || kind == BindingKind::RWTypedBuffer ? BufferUse::UnorderedAccess
                                                                                                                                                                                                     : BufferUse::Resource;
            if (!desc.Usage.HasFlag(usage) || !BufferRangeFits(desc.Size, range)) return Context->Reject(operation, "buffer binding usage or range is invalid");
            const auto size = RangeSize(desc, range);
            const auto& limits = Context->Caps;
            if (texel) {
                if (range.Offset % std::max(uint64_t{1}, limits.TexelBufferOffsetAlignment)) return Context->Reject(operation, "texel buffer offset is not aligned");
            } else if (kind == BindingKind::CBuffer) {
                const auto alignment = std::max(uint64_t{1}, limits.CBufferOffsetAlignment);
                if (range.Offset % alignment || (limits.MaxUniformBufferRange && size > limits.MaxUniformBufferRange)) return Context->Reject(operation, "constant buffer range or alignment is invalid");
            } else if (Context->NativeDevice->GetBackend() == GpuBackend::Vulkan) {
                if (range.Offset % std::max(uint64_t{1}, limits.StorageBufferOffsetAlignment) || (limits.MaxStorageBufferRange && size > limits.MaxStorageBufferRange))
                    return Context->Reject(operation, "storage buffer range or alignment is invalid");
            }
            if (texel) {
                if (!ValidEnum(format) || format == TextureFormat::UNKNOWN || IsDepthStencilFormat(format) || IsBlockCompressedFormat(format))
                    return Context->Reject(operation, "invalid texel buffer format");
                const auto element = GetTextureFormatBytesPerPixel(format);
                if (!element || range.Offset % element || size % element)
                    return Context->Reject(operation, "texel range must contain whole elements");
            }
            if ((kind == BindingKind::StructuredBuffer || kind == BindingKind::RWStructuredBuffer) && (!stride || size % stride || range.Offset % stride))
                return Context->Reject(operation, "structured buffer stride or range is invalid");
            if ((kind == BindingKind::RawBuffer || kind == BindingKind::RWRawBuffer) && (stride || range.Offset % 4 || size % 4))
                return Context->Reject(operation, "raw buffers require zero stride and a four-byte aligned range");
#ifdef RADRAY_ENABLE_D3D12
            if (Context->NativeDevice->GetBackend() == GpuBackend::D3D12) {
                if (stride > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES)
                    return Context->Reject(operation, "structured buffer stride exceeds the D3D12 limit");
                if (texel && Context->D3D12Device && !d3d12::SupportsTexelBuffer(*Context->D3D12Device.Get(), format, kind))
                    return Context->Reject(operation, "typed buffer format is unsupported by D3D12");
            }
#endif
#ifdef RADRAY_ENABLE_VULKAN
            if (texel && Context->VulkanDevice && !vulkan::SupportsTexelBuffer(*Context->VulkanDevice.Get(), format, kind, size))
                return Context->Reject(operation, "typed buffer format or element count is unsupported by Vulkan");
#endif
            buffer = native.Get();
            return true;
        };
        switch (binding.Kind) {
            case BindingKind::CBuffer:
            case BindingKind::StructuredBuffer:
            case BindingKind::RWStructuredBuffer:
            case BindingKind::RawBuffer:
            case BindingKind::RWRawBuffer: {
                auto* input = std::get_if<ShaderBufferBinding>(&value);
                return input ? validateBuffer(input->Target, input->Range, false, input->StructureByteStride, TextureFormat::UNKNOWN) : Context->Reject(operation, "binding requires ShaderBufferBinding");
            }
            case BindingKind::TypedBuffer:
            case BindingKind::RWTypedBuffer: {
                auto* input = std::get_if<ShaderTexelBufferBinding>(&value);
                return input ? validateBuffer(input->Target, input->Range, true, 0, input->Format) : Context->Reject(operation, "binding requires ShaderTexelBufferBinding");
            }
            case BindingKind::Texture:
            case BindingKind::RWTexture: {
                auto* input = std::get_if<TextureView*>(&value);
                if (!input) return Context->Reject(operation, "binding requires TextureView");
                const auto native = Lookup(*Context, *input, operation, &objectId);
                if (!native) return false;
                const auto desc = (*input)->GetDesc();
                const auto target = Lookup(*Context, desc.Target, operation);
                if (!target) return false;
                *input = native.Get();
                if (binding.InputSlot) {
                    if (desc.Usage == TextureViewUsage::PixelLocal) return true;
                    return Context->Reject(operation, "input attachment binding requires an input attachment view");
                }
                const auto expected = binding.Kind == BindingKind::RWTexture ? TextureViewUsage::UnorderedAccess : TextureViewUsage::Resource;
                return desc.Usage == expected || Context->Reject(operation, "texture view usage does not match the binding");
            }
            case BindingKind::Sampler: {
                auto* input = std::get_if<Sampler*>(&value);
                if (!input) return Context->Reject(operation, "binding requires Sampler");
                const auto native = Lookup(*Context, *input, operation, &objectId);
                if (!native) return false;
                *input = native.Get();
                return true;
            }
        }
        return Context->Reject(operation, "unsupported binding kind");
    }
    bool Set(uint32_t bindingId, uint32_t element, ShaderParameterValue value) noexcept override {
        if (!Ready("Set")) return false;
        const auto binding = Layout->Resolve(bindingId, "Set");
        if (!binding) return false;
        const auto index = static_cast<size_t>(binding.Get() - Layout->Bindings.data());
        if (Sealed || element >= Values[index].size() || binding.Get()->Immutable)
            return Context->Reject("Set", "parameter set is sealed, or group, array element, or immutable slot is invalid");
        Slot slot{value};
        if (!ConvertValue(*binding.Get(), value, slot.ObjectId, "Set")) return false;
        if (!Real()->Set(bindingId, element, value)) return false;
        Values[index][element] = slot;
        if (!binding->Dynamic && Context->NativeDevice->GetBackend() == GpuBackend::D3D12) PendingTables = true;
        return true;
    }
    bool FlushWrites() noexcept override {
        if (!Ready("FlushWrites")) return false;
        for (const auto& values : Values)
            for (const auto& slot : values)
                if (slot.ObjectId && !LiveValue(slot, "FlushWrites")) return false;
        if (!Real()->FlushWrites()) return false;
        PendingTables = false;
        return true;
    }
    void ResetBindingsForReuse() noexcept override {
        if (!Ready("ResetBindingsForReuse")) return;
        bool active;
        {
            std::lock_guard lock{Context->Mutex};
            active = Dependents != 0;
        }
        if (active) {
            Context->Reject("ResetBindingsForReuse", "set is referenced by a command epoch");
            return;
        }
        Real()->ResetBindingsForReuse();
        for (auto& values : Values)
            for (auto& value : values) value = {};
        PendingTables = false;
        Sealed = false;
    }
};

class PipelineCacheValidation final : public ValidatedObject<PipelineCache> {
public:
    using ValidatedObject::ValidatedObject;
    vector<byte> GetData() const noexcept override { return Ready("GetData") ? Real()->GetData() : vector<byte>{}; }
};

class GraphicsPipelineValidation final : public ValidatedObject<GraphicsPipelineState> {
public:
    GraphicsPipelineValidation(shared_ptr<ValidationContext> context, unique_ptr<GraphicsPipelineState> native, PipelineLayoutValidation* layout, const GraphicsPipelineStateDescriptor& desc)
        : ValidatedObject(std::move(context), std::move(native)), Layout(layout), Signature(GetAttachmentSignature(desc)), Buffers(desc.VertexInput.Buffers.begin(), desc.VertexInput.Buffers.end()), Primitive(desc.Primitive) {
        AddDependency(layout);
        if (desc.DepthStencil) {
            const auto& depth = *desc.DepthStencil;
            const auto writes = [](const StencilFaceState& face) {
                return face.FailOp != StencilOperation::Keep || face.DepthFailOp != StencilOperation::Keep || face.PassOp != StencilOperation::Keep;
            };
            WritesDepth = depth.DepthWriteEnable;
            WritesStencil = depth.Stencil && depth.Stencil->WriteMask && (writes(depth.Stencil->Front) || writes(depth.Stencil->Back));
        }
    }
    PipelineLayoutValidation* Layout;
#ifdef RADRAY_ENABLE_VULKAN
    vulkan::SubpassTargetVulkan Target{};
    void Destroy() noexcept override {
        ValidatedObject::Destroy();
        if (!Live) Target = {};
    }
#endif
    AttachmentSignature Signature;
    vector<VertexBufferLayout> Buffers;
    PrimitiveState Primitive;
    bool WritesDepth{false}, WritesStencil{false};
    void SetDebugName(std::string_view name) noexcept override { ValidatedObject::ForwardDebugName(name); }
    Nullable<PipelineLayout*> GetLayout() const noexcept override { return Ready("GetLayout") ? Layout : nullptr; }
};

class ComputePipelineValidation final : public ValidatedObject<ComputePipelineState> {
public:
    ComputePipelineValidation(shared_ptr<ValidationContext> context, unique_ptr<ComputePipelineState> native, PipelineLayoutValidation* layout)
        : ValidatedObject(std::move(context), std::move(native)), Layout(layout) { AddDependency(layout); }
    PipelineLayoutValidation* Layout;
    void SetDebugName(std::string_view name) noexcept override { ValidatedObject::ForwardDebugName(name); }
    Nullable<PipelineLayout*> GetLayout() const noexcept override { return Ready("GetLayout") ? Layout : nullptr; }
};

class CommandBufferValidation;

class CommandAllocatorValidation final : public ValidatedObject<CommandAllocator> {
public:
    CommandAllocatorValidation(shared_ptr<ValidationContext> context, unique_ptr<CommandAllocator> native, CommandQueue* queue)
        : ValidatedObject(std::move(context), std::move(native)), Queue(queue) { AddDependency(Context->Find(queue).Get()); }
    CommandQueue* Queue;
    vector<CommandBufferValidation*> Children;
    Nullable<CommandBufferValidation*> RecordingCommand{nullptr};
    void Reset() noexcept override;
    void SetDebugName(std::string_view name) noexcept override { ValidatedObject::ForwardDebugName(name); }
};

class CommandBufferValidation final : public ValidatedObject<CommandBuffer> {
public:
    enum class RecordingState { Initial,
                                Recording,
                                Executable,
                                Submitted };
    CommandBufferValidation(shared_ptr<ValidationContext> context, unique_ptr<CommandBuffer> native, CommandAllocatorValidation* allocator)
        : ValidatedObject(std::move(context), std::move(native)), Allocator(allocator) {
        AddDependency(allocator);
        Allocator->Children.push_back(this);
    }
    ~CommandBufferValidation() noexcept override { Destroy(); }
    CommandAllocatorValidation* Allocator;
    RecordingState State{RecordingState::Initial};
    Nullable<ObjectRecord*> Active{nullptr};
    uint32_t TimestampQueryWidth{1};
    uint32_t DebugDepth{0};
    vector<ObjectRecord*> EpochReferences;
    vector<std::pair<const GpuObject*, uint64_t>> RecordedObjects;
    void Track(const GpuObject* object) {
        const auto record = Context->Find(object);
        const std::pair<const GpuObject*, uint64_t> reference{object, record.Get()->ObjectId};
        if (std::find(RecordedObjects.begin(), RecordedObjects.end(), reference) == RecordedObjects.end())
            RecordedObjects.push_back(reference);
    }
    bool ReferencesLive() const noexcept {
        std::lock_guard lock{Context->Mutex};
        for (const auto& [object, id] : RecordedObjects) {
            const auto found = Context->Objects.find(object);
            if (found == Context->Objects.end() || found->second->ObjectId != id ||
                !found->second->Live || !found->second->Native->IsValid()) return false;
        }
        return true;
    }
    void Destroy() noexcept override {
        if (!Live) return;
        if (!CanDestroy()) {
            Context->Reject("Destroy", "command has an open recording or encoder");
            return;
        }
        Real()->Destroy();
        std::erase(Allocator->Children, this);
        Retire();
    }
    void ResetLogical() noexcept {
        for (auto* reference : EpochReferences) RemoveDependency(reference);
        EpochReferences.clear();
        RecordedObjects.clear();
        Active = nullptr;
        Open = false;
        State = RecordingState::Initial;
        DebugDepth = 0;
    }
    void Pin(ObjectRecord* reference) {
        if (std::find(EpochReferences.begin(), EpochReferences.end(), reference) != EpochReferences.end()) return;
        EpochReferences.push_back(reference);
        AddDependency(reference);
    }
    bool Recording(std::string_view operation, bool outside = true) const noexcept {
        if (!Ready(operation)) return false;
        return (State == RecordingState::Recording && (!outside || !Active)) || Context->Reject(operation, "command requires recording in the appropriate encoder scope");
    }
    void Begin() noexcept override {
        if (!Ready("Begin")) return;
        if (State != RecordingState::Initial) {
            Context->Reject("Begin", "command must be new or reset by its allocator");
            return;
        }
        const bool d3d12 = Context->NativeDevice->GetBackend() == GpuBackend::D3D12;
        if (d3d12 && Allocator->RecordingCommand) {
            Context->Reject("Begin", "D3D12 allocator already has an open recording");
            return;
        }
        if (Context->NativeDevice->IsDeviceLost()) return;
        Real()->Begin();
        if (Context->NativeDevice->IsDeviceLost()) return;
        if (d3d12) Allocator->RecordingCommand = this;
        State = RecordingState::Recording;
        Open = true;
    }
    void End() noexcept override {
        if (Context->NativeDevice->IsDeviceLost() && !Active) {
            if (Allocator->RecordingCommand.Get() == this) Allocator->RecordingCommand = nullptr;
            State = RecordingState::Executable;
            Open = false;
            DebugDepth = 0;
            return;
        }
        if (!Recording("End")) return;
        if (DebugDepth) {
            Context->Reject("End", "debug groups are unbalanced");
            return;
        }
        Real()->End();
        if (Context->NativeDevice->GetBackend() == GpuBackend::D3D12) Allocator->RecordingCommand = nullptr;
        State = RecordingState::Executable;
        Open = false;
    }
    void PushDebugGroup(std::string_view name) noexcept override {
        if (Recording("PushDebugGroup", false)) {
            Real()->PushDebugGroup(name);
            ++DebugDepth;
        }
    }
    void PopDebugGroup() noexcept override {
        if (!Recording("PopDebugGroup", false)) return;
        if (!DebugDepth) {
            Context->Reject("PopDebugGroup", "no debug group is open");
            return;
        }
        Real()->PopDebugGroup();
        --DebugDepth;
    }
    void ResourceBarrier(std::span<const ResourceBarrierDescriptor> barriers) noexcept override;
    bool CanBeginRenderPass() noexcept;
    Nullable<unique_ptr<GraphicsCommandEncoder>> BeginRenderPass(const RenderPassBeginDescriptor& desc) noexcept override;
    template <class BeginFn>
    Nullable<unique_ptr<GraphicsCommandEncoder>> BeginValidatedRenderPass(const RenderPassBeginDescriptor& desc, BeginFn&& begin) noexcept;
#ifdef RADRAY_ENABLE_VULKAN
    Nullable<unique_ptr<GraphicsCommandEncoder>> BeginRenderPass(const RenderPassBeginDescriptor& desc, const vulkan::RenderPassInstanceVulkan& instance) noexcept;
#endif
    void EndRenderPass(unique_ptr<GraphicsCommandEncoder> encoder) noexcept override;
    Nullable<unique_ptr<ComputeCommandEncoder>> BeginComputePass() noexcept override;
    void EndComputePass(unique_ptr<ComputeCommandEncoder> encoder) noexcept override;
    void CopyBufferToBuffer(Buffer* dst, uint64_t dstOffset, Buffer* src, uint64_t srcOffset, uint64_t size) noexcept override;
    void CopyBufferToTexture(Texture* dst, SubresourceRange range, Buffer* src, uint64_t offset) noexcept override;
    bool CopyTextureToBufferRegion(const TextureToBufferCopyDescriptor& desc) noexcept override;
    bool CopyBufferToTextureRegion(const BufferToTextureCopyDescriptor& desc) noexcept override;
    void CopyTextureToBuffer(Buffer* dst, uint64_t offset, Texture* src, SubresourceRange range) noexcept override;
    void CopyTextureToTexture(const TextureCopyDescriptor& desc) noexcept override;
    void ResolveTexture(const TextureResolveDescriptor& desc) noexcept override;
    void ResetQueryPool(QueryPool* pool, uint32_t first, uint32_t count) noexcept override;
    void WriteTimestamp(const QueryTimestampDescriptor& desc) noexcept override;
    void ResolveQueryData(const QueryResolveDescriptor& desc) noexcept override;
    bool ValidateTransferQueue(const TextureDescriptor& texture, const TextureRegion2D& image, uint64_t bufferOffset, std::string_view operation) const noexcept;
    void RecordTextureBufferCopy(Texture* texture, SubresourceRange range, Buffer* buffer, uint64_t offset, bool toTexture) noexcept;
    bool ValidateTextureBufferCopy(Texture* texture, SubresourceRange range, Buffer* buffer, uint64_t offset, bool toTexture, std::string_view operation) noexcept;
    bool ValidateQueryQueue(std::string_view operation, std::optional<QueryPipelineStage> stage = std::nullopt) const noexcept;
    void SetDebugName(std::string_view name) noexcept override { ValidatedObject::ForwardDebugName(name); }
};

void CommandAllocatorValidation::Reset() noexcept {
    if (!Ready("Reset")) return;
    for (auto* child : Children)
        if (child->Active || (child->State == CommandBufferValidation::RecordingState::Recording && !Context->NativeDevice->IsDeviceLost())) {
            Context->Reject("Reset", "allocator has an open recording");
            return;
        }
    Real()->Reset();
    RecordingCommand = nullptr;
    for (auto* child : Children) child->ResetLogical();
}

template <class T>
class EncoderValidation : public ValidatedObject<T> {
public:
    EncoderValidation(shared_ptr<ValidationContext> context, unique_ptr<T> native, CommandBufferValidation* command)
        : ValidatedObject<T>(std::move(context), std::move(native)), Command(command) {
        this->Open = true;
        this->AddDependency(command);
    }
    CommandBufferValidation* Command;
    Nullable<PipelineLayoutValidation*> Layout{nullptr};
    unordered_map<uint32_t, ShaderParameterSetValidation*> BoundSets;
    struct AttachmentAccess {
        Texture* Target;
        SubresourceRange Range;
        TextureAspects Written;
    };
    vector<AttachmentAccess> Attachments;

    void AddAttachment(TextureView& view, TextureAspects used, TextureAspects written) {
        const auto desc = view.GetDesc();
        // CreateValidatedTextureView has already validated the view and its range.
        auto range = ResolveSubresourceRange(desc.Target->GetDesc(), desc.Range);
        range.Aspects &= used;
        Attachments.push_back({desc.Target, range, range.Aspects & written});
    }

    bool AllowsBinding(const ShaderParameterValue& value) const noexcept {
        const auto* texture = std::get_if<TextureView*>(&value);
        if (!texture || Attachments.empty()) return true;
        const auto view = (*texture)->GetDesc();
        const auto range = NormalizeSubresourceRange(view.Target->GetDesc(), view.Range);
        if (!range) return false;
        for (const auto& attachment : Attachments) {
            const auto& other = attachment.Range;
            if (view.Target != attachment.Target ||
                range->BaseMipLevel >= other.BaseMipLevel + other.MipLevelCount ||
                other.BaseMipLevel >= range->BaseMipLevel + range->MipLevelCount ||
                range->BaseArrayLayer >= other.BaseArrayLayer + other.ArrayLayerCount ||
                other.BaseArrayLayer >= range->BaseArrayLayer + range->ArrayLayerCount) continue;
            const auto conflicting = view.Usage == TextureViewUsage::UnorderedAccess ? other.Aspects : attachment.Written;
            if (range->Aspects & conflicting) return false;
        }
        return true;
    }
    bool Active(std::string_view operation) const noexcept {
        if (!this->Ready(operation)) return false;
        return (this->Open && Command->State == CommandBufferValidation::RecordingState::Recording && Command->Active.Get() == this) || this->Context->Reject(operation, "encoder is not active on its command buffer");
    }
    CommandBuffer* GetCommandBuffer() const noexcept override {
        if (!this->Ready("GetCommandBuffer")) this->Context->Fatal("GetCommandBuffer", "cannot query a destroyed encoder");
        return Command;
    }
    virtual bool MatchesInput(uint32_t, TextureView*) const noexcept { return false; }
    void BindShaderParameterSet(uint32_t group, ShaderParameterSet* input, std::span<const ShaderParameterDynamicOffset> offsets) noexcept override {
        BindParameters(group, input, offsets);
    }
    bool BindParameters(uint32_t group, ShaderParameterSet* input, std::span<const ShaderParameterDynamicOffset> offsets) noexcept {
        if (!Active("BindShaderParameterSet")) return false;
        if (!Layout) {
            return this->Context->Reject("BindShaderParameterSet", "bind a pipeline before its parameters");
        }
        const auto set = WrapperOf<ShaderParameterSetValidation>(*this->Context, input, "BindShaderParameterSet");
        if (!set) return false;
        const auto target = Layout.Get()->FindGroup(group);
        if (!target) {
            return this->Context->Reject("BindShaderParameterSet", "unknown group slot");
        }
        if (!target.Get()->Compatible(*set.Get()->Layout)) {
            return this->Context->Reject("BindShaderParameterSet", "incompatible group layout or native descriptor mapping");
        }
        if (set->PendingTables) return this->Context->Reject("BindShaderParameterSet", "flush pending D3D12 descriptor tables before binding");
        size_t expectedCount = 0;
        for (const auto& expected : target.Get()->Bindings) {
            if (expected.Immutable) continue;
            const auto actual = set.Get()->Layout->Resolve(expected.Binding, "BindShaderParameterSet");
            if (!actual) return false;
            const auto index = static_cast<size_t>(actual.Get() - set.Get()->Layout->Bindings.data());
            const auto count = set.Get()->Values[index].size();
            for (size_t element = 0; element < count; ++element) {
                const auto& slot = set.Get()->Values[index][element];
                if (expected.Flags.HasFlag(BindingFlag::PartiallyBound) && !slot.ObjectId) continue;
                if (!set->LiveValue(slot, "BindShaderParameterSet")) return false;
                if (expected.InputSlot) {
                    const auto* view = std::get_if<TextureView*>(&slot.Value);
                    if (view && MatchesInput(*expected.InputSlot, *view)) continue;
                    return this->Context->Reject("BindShaderParameterSet", "input attachment does not match the current framebuffer slot, mip, layer or aspect");
                }
                if (!AllowsBinding(slot.Value)) {
                    return this->Context->Reject("BindShaderParameterSet", "shader texture overlaps a render attachment with conflicting write access");
                }
            }
            if (!expected.Dynamic) continue;
            ++expectedCount;
            const auto offset = std::ranges::find(offsets, expected.Binding, &ShaderParameterDynamicOffset::BindingId);
            if (offset == offsets.end() || offset->ArrayIndex != 0)
                return this->Context->Reject("BindShaderParameterSet", "each dynamic binding requires exactly one offset at array index zero");
            const auto& value = set.Get()->Values[index][0];
            const auto* buffer = std::get_if<ShaderBufferBinding>(&value.Value);
            if (!buffer) {
                return this->Context->Reject("BindShaderParameterSet", "dynamic buffer is unset");
            }
            const auto desc = buffer->Target->GetDesc();
            const auto& limits = this->Context->Caps;
            const auto alignment = expected.Kind == BindingKind::CBuffer ? limits.CBufferOffsetAlignment : limits.StorageBufferOffsetAlignment;
            if (offset->Offset % std::max(uint64_t{1}, alignment) || offset->Offset > desc.Size - buffer->Range.Offset ||
                RangeSize(desc, buffer->Range) > desc.Size - buffer->Range.Offset - offset->Offset) {
                return this->Context->Reject("BindShaderParameterSet", "dynamic buffer offset exceeds range or alignment");
            }
        }
        // Every required offset was found. Any remaining entry is a duplicate or an unknown binding.
        if (offsets.size() != expectedCount) {
            return this->Context->Reject("BindShaderParameterSet", "each dynamic binding requires exactly one offset");
        }
        this->Real()->BindShaderParameterSet(group, set.Get()->Real(), offsets);
        Command->Pin(set.Get());
        for (const auto& values : set->Values)
            for (const auto& slot : values)
                if (slot.ObjectId) Command->Track(slot.Object());
        set.Get()->Sealed = true;
        BoundSets[group] = set.Get();
        return true;
    }
    bool SetPushConstants(uint32_t pushId, uint32_t byteOffset, std::span<const byte> data) noexcept override {
        if (!Active("SetPushConstants")) return false;
        if (!Layout) return this->Context->Reject("SetPushConstants", "bind a pipeline before push constants");
        const auto& pushes = Layout.Get()->Pushes;
        const auto push = std::find_if(pushes.begin(), pushes.end(), [&](const auto& p) { return p.PushId == pushId; });
        if (push == pushes.end() || byteOffset % 4 || data.empty() || data.size() % 4 || byteOffset > push->Size || data.size() > push->Size - byteOffset)
            return this->Context->Reject("SetPushConstants", "push ID, alignment or range is invalid");
        return this->Real()->SetPushConstants(pushId, byteOffset, data);
    }
    bool ParametersReady(std::string_view operation) const noexcept {
        for (const auto& group : Layout.Get()->Groups) {
            auto* layout = static_cast<BindingGroupLayoutValidation*>(group.Layout);
            if (layout->Bindings.empty() ||
                (this->Context->NativeDevice->GetBackend() == GpuBackend::D3D12 &&
                 std::none_of(layout->Bindings.begin(), layout->Bindings.end(), [](const auto& b) { return !b.Immutable; }))) continue;
            const auto found = BoundSets.find(group.GroupSlot);
            if (found == BoundSets.end()) return this->Context->Reject(operation, "parameter group is not bound");
            if (!found->second->Ready(operation)) return false;
            const auto& set = *found->second;
            for (size_t i = 0; i < set.Values.size(); ++i) {
                const auto& binding = set.Layout->Bindings[i];
                if (binding.Immutable) continue;
                for (const auto& value : set.Values[i]) {
                    if (binding.Flags.HasFlag(BindingFlag::PartiallyBound) && !value.ObjectId) continue;
                    if (!set.LiveValue(value, operation)) return false;
                }
            }
        }
        return true;
    }
    Nullable<Buffer*> Indirect(Buffer* buffer, uint64_t offset, uint64_t bytes, std::string_view operation) const noexcept {
        const auto native = Lookup(*this->Context, buffer, operation);
        if (!native) return nullptr;
        const auto desc = native->GetDesc();
        if (!desc.Usage.HasFlag(BufferUse::Indirect) || offset % 4 || !RangeFits(desc.Size, offset, bytes, true)) {
            this->Context->Reject(operation, "indirect argument usage, alignment, or range is invalid");
            return nullptr;
        }
        return native;
    }
};

class GraphicsEncoderValidation final : public EncoderValidation<GraphicsCommandEncoder> {
public:
    GraphicsEncoderValidation(shared_ptr<ValidationContext> context, unique_ptr<GraphicsCommandEncoder> native, CommandBufferValidation* command, AttachmentSignature signature, TextureViewUsage depthUsage)
        : EncoderValidation(std::move(context), std::move(native), command), Signature(std::move(signature)), DepthUsage(depthUsage) {}
    AttachmentSignature Signature;
    TextureViewUsage DepthUsage{TextureViewUsage::UNKNOWN};
    Nullable<GraphicsPipelineValidation*> Pipeline{nullptr};
    unordered_map<uint32_t, VertexBufferView> VertexBuffers;
    std::optional<IndexBufferView> IndexBuffer;
#ifdef RADRAY_ENABLE_VULKAN
    vulkan::SubpassTargetVulkan Target{};
    vector<TextureView*> FramebufferViews;
    bool MatchesInput(uint32_t slot, TextureView* view) const noexcept override {
        if (!Target.Layout) return false;
        const auto& inputs = Target.Layout->GetDesc().Subpasses[Target.Index].Inputs;
        if (slot >= inputs.size() || inputs[slot].Attachment >= FramebufferViews.size()) return false;
        const auto* attachment = static_cast<TextureViewValidation*>(FramebufferViews[inputs[slot].Attachment]);
        return vulkan::MatchesInputAttachmentVulkan(*vulkan::CastVkObject(static_cast<TextureViewValidation*>(view)->Real()),
                                                    attachment->Real()->GetDesc(), inputs[slot]);
    }
    void EnterSubpass() {
        const auto& stage = Target.Layout->GetDesc().Subpasses[Target.Index];
        Command->TimestampQueryWidth = stage.GetTimestampQueryWidth();
        Signature = Target.Layout->GetSignature(Target.Index);
        DepthUsage = TextureViewUsage::UNKNOWN;
        Pipeline = nullptr;
        Layout = nullptr;
        VertexBuffers.clear();
        IndexBuffer.reset();
        BoundSets.clear();
        Attachments.clear();
        const auto add = [&](const vulkan::AttachmentReferenceVulkan& ref, TextureAspects writes) {
            if (ref.Attachment != VK_ATTACHMENT_UNUSED) AddAttachment(*FramebufferViews[ref.Attachment], ref.Aspects, writes);
        };
        for (const auto& ref : stage.Colors) add(ref, TextureAspect::Color);
        for (const auto& ref : stage.Resolves) add(ref, TextureAspect::Color);
        for (const auto& ref : stage.Inputs) add(ref, {});
        if (stage.DepthStencil.Attachment != VK_ATTACHMENT_UNUSED) {
            DepthUsage = vulkan::DepthViewUsageVulkan(stage.DepthStencil);
            TextureAspects writes{};
            if (!IsDepthReadOnly(DepthUsage)) writes |= TextureAspect::Depth;
            if (!IsStencilReadOnly(DepthUsage)) writes |= TextureAspect::Stencil;
            add(stage.DepthStencil, writes);
            add(stage.DepthStencilResolve, stage.DepthStencilResolve.Aspects);
        }
    }
#endif
    bool StageFailed{};
    bool CheckStage(bool success) noexcept {
#ifdef RADRAY_ENABLE_VULKAN
        if (!success && Target.Layout) StageFailed = true;
#endif
        return success;
    }
    void BindShaderParameterSet(uint32_t group, ShaderParameterSet* input, std::span<const ShaderParameterDynamicOffset> offsets) noexcept override {
        if (!StageFailed) CheckStage(BindParameters(group, input, offsets));
    }
    bool SetPushConstants(uint32_t pushId, uint32_t byteOffset, std::span<const byte> data) noexcept override {
        return !StageFailed && CheckStage(EncoderValidation::SetPushConstants(pushId, byteOffset, data));
    }
    void SetViewport(Viewport viewport) noexcept override {
        if (StageFailed || !CheckStage(Active("SetViewport"))) return;
        if (!std::isfinite(viewport.X) || !std::isfinite(viewport.Y) || !std::isfinite(viewport.Width) || !std::isfinite(viewport.Height) || !std::isfinite(viewport.MinDepth) || !std::isfinite(viewport.MaxDepth) || viewport.Width <= 0 || viewport.Height == 0 || (viewport.Height < 0 && Context->NativeDevice->GetBackend() != GpuBackend::Vulkan) || viewport.MinDepth < 0 || viewport.MaxDepth > 1 || viewport.MinDepth > viewport.MaxDepth) {
            CheckStage(Context->Reject("SetViewport", "viewport bounds or depth range is invalid"));
            return;
        }
        Real()->SetViewport(viewport);
    }
    void SetScissor(Rect rect) noexcept override {
        if (StageFailed || !CheckStage(Active("SetScissor"))) return;
        if (rect.X < 0 || rect.Y < 0 || !rect.Width || !rect.Height || uint64_t(rect.X) + rect.Width > std::numeric_limits<int32_t>::max() || uint64_t(rect.Y) + rect.Height > std::numeric_limits<int32_t>::max()) {
            CheckStage(Context->Reject("SetScissor", "scissor bounds are invalid"));
            return;
        }
        Real()->SetScissor(rect);
    }
    void BindGraphicsPipelineState(GraphicsPipelineState* input) noexcept override {
        if (!StageFailed) CheckStage(BindPipeline(input));
    }
    bool BindPipeline(GraphicsPipelineState* input) noexcept {
        if (!Active("BindGraphicsPipelineState")) return false;
        const auto pipeline = WrapperOf<GraphicsPipelineValidation>(*Context, input, "BindGraphicsPipelineState");
        if (!pipeline) return false;
#ifdef RADRAY_ENABLE_VULKAN
        if (pipeline.Get()->Target != Target)
            return Context->Reject("BindGraphicsPipelineState", "incompatible Vulkan render pass or subpass index");
#endif
        if (pipeline.Get()->Signature != Signature) {
            return Context->Reject("BindGraphicsPipelineState", "pipeline attachment signature does not match render scope");
        }
        if ((IsDepthReadOnly(DepthUsage) && pipeline.Get()->WritesDepth) || (IsStencilReadOnly(DepthUsage) && pipeline.Get()->WritesStencil)) {
            return Context->Reject("BindGraphicsPipelineState", "pipeline writes a read-only depth/stencil attachment");
        }
        Real()->BindGraphicsPipelineState(pipeline.Get()->Real());
        Command->Track(input);
        AddDependency(pipeline.Get());
        auto* selected = pipeline.Get()->Layout;
        if (Layout.Get() != selected) BoundSets.clear();
        if (Pipeline.Get() != pipeline.Get()) VertexBuffers.clear();
        Pipeline = pipeline;
        Layout = selected;
        return true;
    }
    void SetStencilReference(uint8_t reference) noexcept override {
        if (StageFailed || !CheckStage(Active("SetStencilReference"))) return;
        Real()->SetStencilReference(reference);
    }
    void BindVertexBuffers(std::span<const VertexBufferBinding> bindings) noexcept override {
        if (StageFailed || !CheckStage(Active("BindVertexBuffers"))) return;
        if (!Pipeline) {
            CheckStage(Context->Reject("BindVertexBuffers", "bind a pipeline before vertex buffers"));
            return;
        }
        InlineVector<VertexBufferBinding, 8> nativeBindings;
        uint32_t low = std::numeric_limits<uint32_t>::max(), high = 0;
        const auto maximum = Context->Caps.MaxVertexInputBindings;
        for (const auto& binding : bindings) {
            const auto native = Lookup(*Context, binding.View.Target, "BindVertexBuffers");
            if (!CheckStage(bool(native))) return;
            const auto desc = binding.View.Target->GetDesc();
            const auto slot = std::ranges::find(Pipeline->Buffers, binding.Binding, &VertexBufferLayout::Binding);
            if (slot == Pipeline->Buffers.end()) {
                CheckStage(Context->Reject("BindVertexBuffers", "slot is absent from the current pipeline vertex input"));
                return;
            }
            if (binding.Binding >= maximum || std::ranges::find(nativeBindings, binding.Binding, &VertexBufferBinding::Binding) != nativeBindings.end() || !desc.Usage.HasFlag(BufferUse::Vertex) || !RangeFits(desc.Size, binding.View.Offset, binding.View.Size) || binding.View.Size > std::numeric_limits<uint32_t>::max()) {
                CheckStage(Context->Reject("BindVertexBuffers", "vertex buffer slot, usage, or range is invalid"));
                return;
            }
            nativeBindings.push_back({binding.Binding, {native.Get(), binding.View.Offset, binding.View.Size}});
            low = std::min(low, binding.Binding);
            high = std::max(high, binding.Binding);
        }
        if (!bindings.empty() && high - low + 1 != bindings.size()) {
            CheckStage(Context->Reject("BindVertexBuffers", "vertex buffer bindings must be contiguous"));
            return;
        }
        Real()->BindVertexBuffers(nativeBindings);
        for (const auto& binding : bindings) {
            Command->Track(binding.View.Target);
            VertexBuffers[binding.Binding] = binding.View;
        }
    }
    void BindIndexBuffer(IndexBufferView view) noexcept override {
        if (StageFailed || !CheckStage(Active("BindIndexBuffer"))) return;
        const auto native = Lookup(*Context, view.Target, "BindIndexBuffer");
        if (!CheckStage(bool(native))) return;
        const auto desc = view.Target->GetDesc();
        if (!desc.Usage.HasFlag(BufferUse::Index) || (view.Stride != 2 && view.Stride != 4) || view.Offset >= desc.Size || view.Offset % view.Stride) {
            CheckStage(Context->Reject("BindIndexBuffer", "index buffer usage, stride, or offset is invalid"));
            return;
        }
        auto converted = view;
        converted.Target = native.Get();
        Real()->BindIndexBuffer(converted);
        Command->Track(view.Target);
        IndexBuffer = view;
    }
    bool DrawReady(std::string_view operation, bool indexed, uint64_t vertexEnd = 0, uint64_t instanceEnd = 0) noexcept {
        return !StageFailed && CheckStage(ValidateDraw(operation, indexed, vertexEnd, instanceEnd));
    }
    bool ValidateDraw(std::string_view operation, bool indexed, uint64_t vertexEnd, uint64_t instanceEnd) const noexcept {
        if (!Active(operation)) return false;
        if (!Pipeline) return Context->Reject(operation, "graphics pipeline is not bound");
        if (!Pipeline->Ready(operation)) return false;
        if (!ParametersReady(operation)) return false;
        for (const auto& binding : Pipeline.Get()->Buffers) {
            const auto found = VertexBuffers.find(binding.Binding);
            if (found == VertexBuffers.end()) return Context->Reject(operation, "required vertex buffer has not been bound");
            if (!Lookup(*Context, found->second.Target, operation)) return false;
            // Vertex indices come from the GPU on indexed draws. Direct instance bounds are still known.
            const auto end = binding.StepMode == VertexStepMode::Vertex ? vertexEnd : instanceEnd;
            if (end && end > found->second.Size / binding.ArrayStride)
                return Context->Reject(operation, "vertex or instance buffer range is too small");
        }
        if (indexed) {
            if (!IndexBuffer) return Context->Reject(operation, "index buffer has not been bound");
            if (!Lookup(*Context, IndexBuffer->Target, operation)) return false;
            if (Pipeline.Get()->Primitive.StripIndexFormat && GetIndexFormatSizeInBytes(*Pipeline.Get()->Primitive.StripIndexFormat) != IndexBuffer->Stride) return Context->Reject(operation, "index format does not match primitive restart format");
        }
        return true;
    }
    void Draw(uint32_t count, uint32_t instances, uint32_t first, uint32_t firstInstance) noexcept override {
        if (!DrawReady("Draw", false, count && instances ? uint64_t{first} + count : 0, count && instances ? uint64_t{firstInstance} + instances : 0)) return;
        Real()->Draw(count, instances, first, firstInstance);
    }
    void DrawIndexed(uint32_t count, uint32_t instances, uint32_t first, int32_t vertexOffset, uint32_t firstInstance) noexcept override {
        if (!DrawReady("DrawIndexed", true, 0, count && instances ? uint64_t{firstInstance} + instances : 0)) return;
        if (instances && (uint64_t(first) + count) * IndexBuffer->Stride > IndexBuffer->Target->GetDesc().Size - IndexBuffer->Offset) {
            CheckStage(Context->Reject("DrawIndexed", "index buffer range is too small"));
            return;
        }
        Real()->DrawIndexed(count, instances, first, vertexOffset, firstInstance);
    }
    void DrawIndexedIndirectCount(Buffer* argumentBuffer, uint64_t argumentOffset, Buffer* countBuffer, uint64_t countOffset, uint32_t maxDrawCount) noexcept override {
        constexpr auto operation = "DrawIndexedIndirectCount";
        if (!DrawReady(operation, true)) return;
        const auto& caps = Context->Caps;
        if (!caps.IndirectDrawCount || maxDrawCount > caps.MaxDrawIndirectCount) {
            CheckStage(Context->Reject(operation, "unsupported counted draw or maximum exceeds the device limit"));
            return;
        }
        auto args = Indirect(argumentBuffer, argumentOffset, uint64_t{maxDrawCount} * sizeof(DrawIndexedIndirectArguments), operation);
        if (!CheckStage(bool(args))) return;
        auto count = Indirect(countBuffer, countOffset, sizeof(uint32_t), operation);
        if (!CheckStage(bool(count))) return;
        Real()->DrawIndexedIndirectCount(args.Get(), argumentOffset, count.Get(), countOffset, maxDrawCount);
        Command->Track(argumentBuffer);
        Command->Track(countBuffer);
    }
    void RecordIndirect(Buffer* buffer, uint64_t offset, uint32_t count, bool indexed) noexcept {
        const auto operation = indexed ? "DrawIndexedIndirect" : "DrawIndirect";
        if (!DrawReady(operation, indexed)) return;
        if (!Context->Caps.IndirectDraw) {
            CheckStage(Context->Reject(operation, "indirect draws are unsupported"));
            return;
        }
        const auto stride = indexed ? sizeof(DrawIndexedIndirectArguments) : sizeof(DrawIndirectArguments);
        const auto native = Indirect(buffer, offset, count * uint64_t{stride}, operation);
        if (!CheckStage(bool(native))) return;
        if (indexed)
            Real()->DrawIndexedIndirect(native.Get(), offset, count);
        else
            Real()->DrawIndirect(native.Get(), offset, count);
        Command->Track(buffer);
    }
    void DrawIndirect(Buffer* buffer, uint64_t offset, uint32_t count) noexcept override {
        RecordIndirect(buffer, offset, count, false);
    }
    void DrawIndexedIndirect(Buffer* buffer, uint64_t offset, uint32_t count) noexcept override {
        RecordIndirect(buffer, offset, count, true);
    }
};

class ComputeEncoderValidation final : public EncoderValidation<ComputeCommandEncoder> {
public:
    using EncoderValidation::EncoderValidation;
    Nullable<ComputePipelineValidation*> Pipeline{nullptr};
    void BindComputePipelineState(ComputePipelineState* input) noexcept override {
        if (!Active("BindComputePipelineState")) return;
        const auto pipeline = WrapperOf<ComputePipelineValidation>(*Context, input, "BindComputePipelineState");
        if (!pipeline) return;
        Real()->BindComputePipelineState(pipeline.Get()->Real());
        Command->Track(input);
        AddDependency(pipeline.Get());
        if (Layout.Get() != pipeline.Get()->Layout) BoundSets.clear();
        Layout = pipeline.Get()->Layout;
        Pipeline = pipeline;
    }
    bool DispatchReady(std::string_view operation) const noexcept {
        if (!Active(operation)) return false;
        if (!Pipeline || !Context->Find(Pipeline.Get())) return Context->Reject(operation, "compute pipeline is not bound");
        return Pipeline->Ready(operation) && ParametersReady(operation);
    }
    void Dispatch(uint32_t x, uint32_t y, uint32_t z) noexcept override {
        if (!DispatchReady("Dispatch")) return;
        uint32_t limits[]{65535, 65535, 65535};
#ifdef RADRAY_ENABLE_VULKAN
        if (auto device = Context->VulkanDevice) std::copy_n(device->Properties.limits.maxComputeWorkGroupCount, 3, limits);
#endif
        if (x > limits[0] || y > limits[1] || z > limits[2]) {
            Context->Reject("Dispatch", "group count exceeds device limits");
            return;
        }
        Real()->Dispatch(x, y, z);
    }
    void DispatchIndirect(Buffer* buffer, uint64_t offset) noexcept override {
        if (!DispatchReady("DispatchIndirect")) return;
        if (!Context->Caps.IndirectDispatch) {
            Context->Reject("DispatchIndirect", "indirect dispatch is unsupported");
            return;
        }
        const auto native = Indirect(buffer, offset, sizeof(DispatchIndirectArguments), "DispatchIndirect");
        if (!native) return;
        Real()->DispatchIndirect(native.Get(), offset);
        Command->Track(buffer);
    }
};

bool CommandBufferValidation::CanBeginRenderPass() noexcept {
    return Recording("BeginRenderPass") &&
           (Allocator->Queue->GetQueueType() == QueueType::Direct || Context->Reject("BeginRenderPass", "render pass requires a graphics queue"));
}

#ifdef RADRAY_ENABLE_VULKAN
Nullable<unique_ptr<GraphicsCommandEncoder>> CommandBufferValidation::BeginRenderPass(
    const RenderPassBeginDescriptor& desc, const vulkan::RenderPassInstanceVulkan& instance) noexcept {
    if (!CanBeginRenderPass()) return nullptr;
    if (!Context->VulkanDevice || !instance.Layout || &instance.Layout->GetOwner() != Context->PublicDevice.Get()) {
        Context->Reject("BeginRenderPass", "explicit subpasses require a layout owned by this Vulkan device");
        return nullptr;
    }
    vector<vulkan::BoundAttachmentVulkan> attachments(instance.Attachments.begin(), instance.Attachments.end());
    for (auto& a : attachments) {
        const auto view = Lookup(*Context, a.View, "BeginRenderPass");
        if (!view) return nullptr;
        a.View = view.Get();
    }
    const vulkan::RenderPassInstanceVulkan converted{instance.Layout, attachments};
    if (!vulkan::ValidateRenderPassInstanceVulkan(desc, converted, *Context->VulkanDevice.Get())) {
        Context->Reject("BeginRenderPass", "invalid explicit Vulkan render pass attachments or dimensions");
        return nullptr;
    }
    auto native = static_cast<vulkan::CommandBufferVulkan*>(Real())->BeginRenderPass(desc, &converted);
    if (!native) return nullptr;
    auto encoder = make_unique<GraphicsEncoderValidation>(Context, native.Release(), this, instance.Layout->GetSignature(0), TextureViewUsage::UNKNOWN);
    for (const auto& a : instance.Attachments) {
        encoder->FramebufferViews.push_back(a.View);
        Pin(Context->Find(a.View).Get());
    }
    encoder->Target = {instance.Layout, 0};
    encoder->EnterSubpass();
    Active = encoder.get();
    return encoder;
}
#endif

std::optional<AttachmentSignature> ConvertRenderScope(
    const ValidationContext& context, std::string_view operation, RenderPassBeginDescriptor& scope,
    InlineVector<RenderPassColorAttachment, 8>& colors) noexcept {
    if (scope.Colors.size() > context.Caps.MaxColorAttachments) {
        context.Reject(operation, "too many color attachments");
        return std::nullopt;
    }
    for (auto color : scope.Colors) {
        const auto view = Lookup(context, color.View, operation);
        if (!view) return std::nullopt;
        color.View = view.Get();
        if (color.ResolveTarget) {
            const auto target = Lookup(context, color.ResolveTarget.Get(), operation);
            if (!target) return std::nullopt;
            color.ResolveTarget = target.Get();
        }
        colors.push_back(color);
    }
    scope.Colors = colors;
    if (scope.DepthStencil) {
        const auto view = Lookup(context, scope.DepthStencil->View, operation);
        if (!view) return std::nullopt;
        scope.DepthStencil->View = view.Get();
        if (scope.DepthStencil->Resolve) {
            const auto target = Lookup(context, scope.DepthStencil->Resolve->Target, operation);
            if (!target) return std::nullopt;
            scope.DepthStencil->Resolve->Target = target.Get();
        }
    }
    const auto signature = ValidateRenderScope(scope, *context.NativeDevice);
    if (!signature) context.Reject(operation, "attachments, load/store operations, or render area are invalid");
    return signature;
}

Nullable<unique_ptr<GraphicsCommandEncoder>> CommandBufferValidation::BeginRenderPass(const RenderPassBeginDescriptor& desc) noexcept {
    return BeginValidatedRenderPass(desc, [&](const auto& scope, const AttachmentSignature&) { return Real()->BeginRenderPass(scope); });
}

template <class BeginFn>
Nullable<unique_ptr<GraphicsCommandEncoder>> CommandBufferValidation::BeginValidatedRenderPass(
    const RenderPassBeginDescriptor& desc, BeginFn&& begin) noexcept {
    if (!CanBeginRenderPass()) return nullptr;
    InlineVector<RenderPassColorAttachment, 8> colors;
    auto converted = desc;
    const auto signature = ConvertRenderScope(*Context, "BeginRenderPass", converted, colors);
    if (!signature) return nullptr;
    auto native = begin(converted, *signature);
    if (!native) return nullptr;
    auto encoder = make_unique<GraphicsEncoderValidation>(Context, native.Release(), this, *signature, desc.DepthStencil ? desc.DepthStencil->View->GetDesc().Usage : TextureViewUsage::UNKNOWN);
    for (const auto& color : desc.Colors) {
        encoder->AddAttachment(*color.View, TextureAspect::Color, TextureAspect::Color);
        if (color.ResolveTarget) encoder->AddAttachment(*color.ResolveTarget.Get(), TextureAspect::Color, TextureAspect::Color);
        Pin(Context->Find(color.View).Get());
        if (color.ResolveTarget) Pin(Context->Find(color.ResolveTarget.Get()).Get());
    }
    if (desc.DepthStencil) {
        const auto& attachment = *desc.DepthStencil;
        const auto usage = attachment.View->GetDesc().Usage;
        TextureAspects written;
        if (!IsDepthReadOnly(usage)) written |= TextureAspect::Depth;
        if (!IsStencilReadOnly(usage)) written |= TextureAspect::Stencil;
        encoder->AddAttachment(*attachment.View, TextureAspect::Depth | TextureAspect::Stencil, written);
        if (attachment.Resolve) {
            TextureAspects resolved;
            if (attachment.Resolve->DepthMode != ResolveMode::None) resolved |= TextureAspect::Depth;
            if (attachment.Resolve->StencilMode != ResolveMode::None) resolved |= TextureAspect::Stencil;
            encoder->AddAttachment(*attachment.Resolve->Target, resolved, resolved);
        }
        Pin(Context->Find(desc.DepthStencil->View).Get());
        if (desc.DepthStencil->Resolve) Pin(Context->Find(desc.DepthStencil->Resolve->Target).Get());
    }
    Active = encoder.get();
    return encoder;
}

void CommandBufferValidation::EndRenderPass(unique_ptr<GraphicsCommandEncoder> encoder) noexcept {
    if (!Recording("EndRenderPass", false)) RADRAY_ABORT("RHI validation: EndRenderPass: command is not recording");
    const auto wrapper = WrapperOf<GraphicsEncoderValidation>(*Context, encoder.get(), "EndRenderPass");
    if (!wrapper) RADRAY_ABORT("RHI validation: EndRenderPass: invalid encoder");
    if (Active.Get() != wrapper.Get()) {
        Context->Fatal("EndRenderPass", "encoder belongs to another command or pass");
        return;
    }
    auto native = wrapper.Get()->TakeNative();
    Real()->EndRenderPass(std::move(native));
    TimestampQueryWidth = 1;
    wrapper.Get()->Open = false;
    wrapper.Get()->Retire();
    Active = nullptr;
    encoder.reset();
}

Nullable<unique_ptr<ComputeCommandEncoder>> CommandBufferValidation::BeginComputePass() noexcept {
    if (!Recording("BeginComputePass")) return nullptr;
    if (Allocator->Queue->GetQueueType() == QueueType::Copy) {
        Context->Reject("BeginComputePass", "compute pass is not supported on a copy queue");
        return nullptr;
    }
    auto native = Real()->BeginComputePass();
    if (!native) return nullptr;
    auto encoder = make_unique<ComputeEncoderValidation>(Context, native.Release(), this);
    Active = encoder.get();
    return encoder;
}

void CommandBufferValidation::EndComputePass(unique_ptr<ComputeCommandEncoder> encoder) noexcept {
    if (!Recording("EndComputePass", false)) RADRAY_ABORT("RHI validation: EndComputePass: command is not recording");
    const auto wrapper = WrapperOf<ComputeEncoderValidation>(*Context, encoder.get(), "EndComputePass");
    if (!wrapper) RADRAY_ABORT("RHI validation: EndComputePass: invalid encoder");
    if (Active.Get() != wrapper.Get()) {
        Context->Fatal("EndComputePass", "encoder belongs to another command or pass");
        return;
    }
    auto native = wrapper.Get()->TakeNative();
    Real()->EndComputePass(std::move(native));
    wrapper.Get()->Open = false;
    wrapper.Get()->Retire();
    Active = nullptr;
    encoder.reset();
}

void CommandBufferValidation::ResourceBarrier(std::span<const ResourceBarrierDescriptor> barriers) noexcept {
    if (!Recording("ResourceBarrier")) return;
    const auto queue = Allocator->Queue->GetQueueType();
    const auto queueStages = Context->NativeDevice->GetCapabilities().Queues[static_cast<size_t>(queue)].SupportedQueueStages;
    InlineVector<ResourceBarrierDescriptor, 8> converted;
    converted.reserve(barriers.size());
    const auto valid = [&](const auto& value) {
        using V = std::decay_t<decltype(value)>;
        const auto& before = value.Before;
        const auto& after = value.After;
        if (!ValidBarrierScope(before.Stages, before.Access, queueStages) || !ValidBarrierScope(after.Stages, after.Access, queueStages) ||
            !after.Stages) return false;
        const auto desc = value.Target->GetDesc();
        if constexpr (std::is_same_v<V, BarrierBufferDescriptor>) {
            if (!BufferRangeFits(desc.Size, value.Range) || !BufferAccessMatchesUsage(before.Access, desc.Usage) ||
                !BufferAccessMatchesUsage(after.Access, desc.Usage)) return false;
        } else {
            if (!after.IsDefined() || !TextureSyncMatchesUsage(before, desc.Usage, true) ||
                !TextureSyncMatchesUsage(after, desc.Usage)) return false;
            const auto range = NormalizeSubresourceRange(desc, value.Range);
            if (!range) return false;
            const auto allAspects = GetTextureFormatAspects(desc.Format);
            if (allAspects.HasFlag(TextureAspect::Stencil) && range->Aspects != allAspects &&
                !Context->Caps.IndependentDepthStencilTransitions) return false;
            for (const auto layout : {before.Layout, after.Layout}) {
                if ((layout == TextureLayout::DepthReadStencilWrite || layout == TextureLayout::DepthWriteStencilRead) &&
                    (!allAspects.HasFlag(TextureAspect::Stencil) || range->Aspects != allAspects)) return false;
            }
        }
        return true;
    };
    const auto convert = [&](auto value) {
        const auto native = Lookup(*Context, value.Target, "ResourceBarrier");
        if (!native) return false;
        value.Target = native.Get();
        if (!valid(value)) return Context->Reject("ResourceBarrier", "barrier state, usage, stages, or range is invalid");
#ifdef RADRAY_ENABLE_VULKAN
        if (Context->VulkanDevice) {
            const auto flags = static_cast<vulkan::CommandBufferVulkan*>(Real())->CmdPool->Queue->QueueFlags;
            const auto supported = [flags](PipelineStages stages) { return !stages || vulkan::ArePipelineStagesSupportedVulkan(vulkan::PipelineStagesToVulkan(stages), flags); };
            if (!supported(value.Before.Stages) || !supported(value.After.Stages))
                return Context->Reject("ResourceBarrier", "barrier stages are unsupported by this Vulkan queue family");
        }
#endif
#ifdef RADRAY_ENABLE_D3D12
        if (Context->D3D12Device && !d3d12::SupportsBarrier(*static_cast<d3d12::CmdListD3D12*>(Real()), value))
            return Context->Reject("ResourceBarrier", "resource states or shader stages are unsupported by this D3D12 command list");
#endif
        converted.emplace_back(value);
        return true;
    };
    for (const auto& barrier : barriers) {
        if (const auto* buffer = std::get_if<BarrierBufferDescriptor>(&barrier)) {
            if (!convert(*buffer)) return;
        } else if (const auto* texture = std::get_if<BarrierTextureDescriptor>(&barrier)) {
            if (!convert(*texture)) return;
        } else {
            Context->Reject("ResourceBarrier", "empty barrier");
            return;
        }
    }
    Real()->ResourceBarrier({converted.data(), converted.size()});
    for (const auto& barrier : barriers) {
        if (const auto* buffer = std::get_if<BarrierBufferDescriptor>(&barrier))
            Track(buffer->Target);
        else
            Track(std::get_if<BarrierTextureDescriptor>(&barrier)->Target);
    }
}

void CommandBufferValidation::CopyBufferToBuffer(Buffer* dst, uint64_t dstOffset, Buffer* src, uint64_t srcOffset, uint64_t size) noexcept {
    if (!Recording("CopyBufferToBuffer")) return;
    const auto destination = Lookup(*Context, dst, "CopyBufferToBuffer");
    if (!destination) return;
    const auto source = Lookup(*Context, src, "CopyBufferToBuffer");
    if (!source) return;
    const auto d = dst->GetDesc(), s = src->GetDesc();
    const auto alignment = std::max<uint64_t>(1, Context->Caps.BufferCopyOffsetAlignment);
    if (!d.Usage.HasFlag(BufferUse::CopyDestination) || !s.Usage.HasFlag(BufferUse::CopySource) || !RangeFits(d.Size, dstOffset, size) || !RangeFits(s.Size, srcOffset, size) || dstOffset % alignment || srcOffset % alignment || (dst == src && dstOffset < srcOffset + size && srcOffset < dstOffset + size)) {
        Context->Reject("CopyBufferToBuffer", "copy usage, alignment, overlap, or range is invalid");
        return;
    }
    Real()->CopyBufferToBuffer(destination.Get(), dstOffset, source.Get(), srcOffset, size);
    Track(src);
    Track(dst);
}

bool CommandBufferValidation::ValidateTransferQueue(const TextureDescriptor& texture, const TextureRegion2D& image, uint64_t bufferOffset, std::string_view operation) const noexcept {
#ifdef RADRAY_ENABLE_VULKAN
    if (Context->VulkanDevice) {
        const auto* queue = static_cast<vulkan::CommandBufferVulkan*>(Real())->CmdPool->Queue;
        if (!vulkan::IsBufferImageTransferSupported(texture, image, bufferOffset, queue->QueueFlags, queue->MinImageTransferGranularity))
            return Context->Reject(operation, "buffer offset or image region violates queue family transfer limits");
    }
#else
    RADRAY_UNUSED(texture);
    RADRAY_UNUSED(image);
    RADRAY_UNUSED(bufferOffset);
    RADRAY_UNUSED(operation);
#endif
    return true;
}

bool CommandBufferValidation::CopyTextureToBufferRegion(const TextureToBufferCopyDescriptor& desc) noexcept {
    if (!Recording("CopyTextureToBufferRegion")) return false;
    const auto source = Lookup(*Context, desc.Source, "CopyTextureToBufferRegion");
    if (!source) return false;
    const auto destination = Lookup(*Context, desc.Destination, "CopyTextureToBufferRegion");
    if (!destination) return false;
    const auto texture = desc.Source->GetDesc();
    const auto [valid, reason] = ValidateTextureReadbackRegion(
        texture, desc.Destination->GetDesc(), desc.Region,
        Context->Caps.TextureDataPlacementAlignment, Context->Caps.TextureDataPitchAlignment);
    if (!valid) return Context->Reject("CopyTextureToBufferRegion", reason);
    if (!ValidateTransferQueue(texture, desc.Region.Source, desc.Region.DestinationOffset, "CopyTextureToBufferRegion")) return false;
    if (!Real()->CopyTextureToBufferRegion({source.Get(), destination.Get(), desc.Region})) return false;
    Track(desc.Source);
    Track(desc.Destination);
    return true;
}

bool CommandBufferValidation::CopyBufferToTextureRegion(const BufferToTextureCopyDescriptor& desc) noexcept {
    if (!Recording("CopyBufferToTextureRegion")) return false;
    const auto source = Lookup(*Context, desc.Source, "CopyBufferToTextureRegion");
    if (!source) return false;
    const auto destination = Lookup(*Context, desc.Destination, "CopyBufferToTextureRegion");
    if (!destination) return false;
    const auto [valid, reason] = ValidateBufferTextureCopyRegion(
        desc.Source->GetDesc(), desc.Destination->GetDesc(), desc.Region,
        Context->Caps.TextureDataPlacementAlignment, Context->Caps.TextureDataPitchAlignment);
    if (!valid) return Context->Reject("CopyBufferToTextureRegion", reason);
    if (!ValidateTransferQueue(desc.Destination->GetDesc(), desc.Region.Destination, desc.Region.SourceOffset, "CopyBufferToTextureRegion")) return false;
    if (!Real()->CopyBufferToTextureRegion({source.Get(), destination.Get(), desc.Region})) return false;
    Track(desc.Source);
    Track(desc.Destination);
    return true;
}

bool CommandBufferValidation::ValidateTextureBufferCopy(Texture* texture, SubresourceRange range, Buffer* buffer, uint64_t offset, bool toTexture, std::string_view operation) noexcept {
    const auto t = texture->GetDesc();
    const auto b = buffer->GetDesc();
    if (range.ArrayLayerCount == SubresourceRange::All || range.MipLevelCount == SubresourceRange::All || !NormalizeSubresourceRange(t, range) || !t.Usage.HasFlag(toTexture ? TextureUse::CopyDestination : TextureUse::CopySource) || !b.Usage.HasFlag(toTexture ? BufferUse::CopySource : BufferUse::CopyDestination) || t.SampleCount != 1) return Context->Reject(operation, "texture-buffer copy usage or explicit subresources are invalid");
    range = ResolveSubresourceRange(t, range);
#ifdef RADRAY_ENABLE_D3D12
    if (Context->D3D12Device) {
        if (!std::has_single_bit(range.Aspects.value())) return Context->Reject(operation, "D3D12 buffer-texture copies require exactly one aspect");
        if (offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT) return Context->Reject(operation, "texture-buffer copy offset is not aligned");
        const auto* device = Context->D3D12Device.Get();
        const auto& nativeDesc = static_cast<d3d12::TextureD3D12*>(texture)->RawDesc;
        const auto plane = range.Aspects == TextureAspect::Stencil ? 1u : 0u;
        const auto layers = Is3D(t) ? 1u : t.DepthOrArraySize;
        uint64_t end = offset;
        for (uint32_t mip = range.BaseMipLevel; mip < range.BaseMipLevel + range.MipLevelCount; ++mip) {
            for (uint32_t layer = range.BaseArrayLayer; layer < range.BaseArrayLayer + range.ArrayLayerCount; ++layer) {
                end = Align(end, uint64_t{D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT});
                D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
                uint64_t bytes{};
                device->Device->GetCopyableFootprints(&nativeDesc, D3D12CalcSubresource(mip, layer, plane, t.MipLevels, layers), 1, end, &footprint, nullptr, nullptr, &bytes);
                if (bytes == std::numeric_limits<uint64_t>::max() || !RangeFits(b.Size, footprint.Offset, bytes)) return Context->Reject(operation, "texture-buffer copy exceeds buffer range");
                end = footprint.Offset + bytes;
            }
        }
        return true;
    }
#endif
    const auto& limits = Context->Caps;
    auto placement = std::max<uint64_t>(1, limits.TextureDataPlacementAlignment);
    auto pitch = std::max<uint64_t>(1, limits.TextureDataPitchAlignment);
    auto block = GetTextureFormatBlockInfo(t.Format);
#ifdef RADRAY_ENABLE_VULKAN
    if (Context->VulkanDevice) {
        block = vulkan::GetTextureCopyBlockInfoVulkan(t.Format, range.Aspects);
        if (!block.BytesPerBlock) return Context->Reject(operation, "Vulkan buffer-image copies require exactly one aspect");
        if (IsDepthStencilFormat(t.Format)) {
            const auto flags = static_cast<vulkan::CommandBufferVulkan*>(Real())->CmdPool->Queue->QueueFlags;
            if (!(flags & VK_QUEUE_GRAPHICS_BIT)) return Context->Reject(operation, "Vulkan 1.2 depth/stencil copies require a graphics queue");
            placement = std::max<uint64_t>(placement, 4);
            pitch = std::max<uint64_t>(pitch, 4);
        }
    }
#endif
    if (offset % placement || offset % block.BytesPerBlock) return Context->Reject(operation, "texture-buffer copy offset is not aligned");
    uint64_t end = offset;
    for (uint32_t mip = range.BaseMipLevel; mip < range.BaseMipLevel + range.MipLevelCount; ++mip) {
        const uint64_t rowBytes = uint64_t(block.Columns(std::max(1u, t.Width >> mip))) * block.BytesPerBlock;
        const uint64_t rowPitch = (rowBytes + pitch - 1) / pitch * pitch;
        const uint64_t rows = block.Rows(std::max(1u, t.Height >> mip));
        const uint64_t depth = Is3D(t) ? std::max(1u, t.DepthOrArraySize >> mip) : 1;
        if (!rowBytes || rowPitch % block.BytesPerBlock) return Context->Reject(operation, "row pitch cannot be represented in format blocks");
        for (uint32_t layer = 0; layer < range.ArrayLayerCount; ++layer) {
            const TextureRegion2D whole{mip, range.BaseArrayLayer + layer, 0, 0, std::max(1u, t.Width >> mip),
                                        std::max(1u, t.Height >> mip), 0, static_cast<uint32_t>(depth)};
            if (!ValidateTransferQueue(t, whole, end, operation)) return false;
            const uint64_t required = rowPitch * rows * depth;
            if (!RangeFits(b.Size, end, required)) return Context->Reject(operation, "texture-buffer copy exceeds buffer range");
            end += required;
        }
    }
    return true;
}

void CommandBufferValidation::RecordTextureBufferCopy(Texture* texture, SubresourceRange range, Buffer* buffer, uint64_t offset, bool toTexture) noexcept {
    const auto operation = toTexture ? "CopyBufferToTexture" : "CopyTextureToBuffer";
    if (!Recording(operation)) return;
    const auto nativeTexture = Lookup(*Context, texture, operation);
    if (!nativeTexture) return;
    const auto nativeBuffer = Lookup(*Context, buffer, operation);
    if (!nativeBuffer || !ValidateTextureBufferCopy(nativeTexture.Get(), range, nativeBuffer.Get(), offset, toTexture, operation)) return;
    if (toTexture)
        Real()->CopyBufferToTexture(nativeTexture.Get(), range, nativeBuffer.Get(), offset);
    else
        Real()->CopyTextureToBuffer(nativeBuffer.Get(), offset, nativeTexture.Get(), range);
    Track(texture);
    Track(buffer);
}

void CommandBufferValidation::CopyBufferToTexture(Texture* dst, SubresourceRange range, Buffer* src, uint64_t offset) noexcept {
    RecordTextureBufferCopy(dst, range, src, offset, true);
}

void CommandBufferValidation::CopyTextureToBuffer(Buffer* dst, uint64_t offset, Texture* src, SubresourceRange range) noexcept {
    RecordTextureBufferCopy(src, range, dst, offset, false);
}

uint32_t NativeDimension(TextureDimension dim) noexcept {
    return dim == TextureDimension::Dim3D ? 3 : dim == TextureDimension::Dim1D || dim == TextureDimension::Dim1DArray ? 1
                                                                                                                      : 2;
}

void CommandBufferValidation::CopyTextureToTexture(const TextureCopyDescriptor& desc) noexcept {
    if (!Recording("CopyTextureToTexture")) return;
    const auto src = Lookup(*Context, desc.Source, "CopyTextureToTexture");
    if (!src) return;
    const auto dst = Lookup(*Context, desc.Destination, "CopyTextureToTexture");
    if (!dst) return;
    if (Context->NativeDevice->GetBackend() == GpuBackend::D3D12 && desc.Source == desc.Destination && desc.SourceMipLevel == desc.DestinationMipLevel && desc.SourceArrayLayer == desc.DestinationArrayLayer) {
        Context->Reject("CopyTextureToTexture", "D3D12 copies require different source and destination subresources");
        return;
    }
    const auto s = desc.Source->GetDesc(), d = desc.Destination->GetDesc();
    const bool depthCopy = IsDepthStencilFormat(s.Format);
    if (s.Format != d.Format || (depthCopy && s.Format != TextureFormat::D16_UNORM && s.Format != TextureFormat::D32_FLOAT) || s.SampleCount != d.SampleCount || NativeDimension(s.Dim) != NativeDimension(d.Dim) || !s.Usage.HasFlag(TextureUse::CopySource) || !d.Usage.HasFlag(TextureUse::CopyDestination) || desc.SourceMipLevel >= s.MipLevels || desc.DestinationMipLevel >= d.MipLevels) {
        Context->Reject("CopyTextureToTexture", "copy format, dimension, samples, usage, or mip is invalid");
        return;
    }
    const uint32_t sw = std::max(1u, s.Width >> desc.SourceMipLevel), sh = std::max(1u, s.Height >> desc.SourceMipLevel), sd = Is3D(s) ? std::max(1u, s.DepthOrArraySize >> desc.SourceMipLevel) : 1;
    const uint32_t dw = std::max(1u, d.Width >> desc.DestinationMipLevel), dh = std::max(1u, d.Height >> desc.DestinationMipLevel), dd = Is3D(d) ? std::max(1u, d.DepthOrArraySize >> desc.DestinationMipLevel) : 1;
    if (!RangeFits(sw, desc.SourceX, desc.Width) || !RangeFits(sh, desc.SourceY, desc.Height) || !RangeFits(sd, desc.SourceZ, desc.Depth) || !RangeFits(dw, desc.DestinationX, desc.Width) || !RangeFits(dh, desc.DestinationY, desc.Height) || !RangeFits(dd, desc.DestinationZ, desc.Depth) || !RangeFits(ArrayLayers(s), desc.SourceArrayLayer, desc.ArrayLayerCount) || !RangeFits(ArrayLayers(d), desc.DestinationArrayLayer, desc.ArrayLayerCount) || ((depthCopy || s.SampleCount > 1) && (desc.SourceX || desc.SourceY || desc.SourceZ || desc.DestinationX || desc.DestinationY || desc.DestinationZ || desc.Width != sw || desc.Height != sh || desc.Depth != sd || sw != dw || sh != dh || sd != dd))) {
        Context->Reject("CopyTextureToTexture", "copy region or layer range is invalid");
        return;
    }
    auto converted = desc;
    converted.Source = src.Get();
    converted.Destination = dst.Get();
#ifdef RADRAY_ENABLE_VULKAN
    if (depthCopy && s.SampleCount > 1 && Context->VulkanDevice &&
        !(static_cast<vulkan::CommandBufferVulkan*>(Real())->CmdPool->Queue->QueueFlags & VK_QUEUE_GRAPHICS_BIT)) {
        Context->Reject("CopyTextureToTexture", "multisampled depth copy requires a graphics queue");
        return;
    }
#endif
    Real()->CopyTextureToTexture(converted);
    Track(desc.Source);
    Track(desc.Destination);
}

void CommandBufferValidation::ResolveTexture(const TextureResolveDescriptor& desc) noexcept {
    if (!Recording("ResolveTexture")) return;
#ifdef RADRAY_ENABLE_D3D12
    if (Context->NativeDevice->GetBackend() == GpuBackend::D3D12 && Allocator->Queue->GetQueueType() != QueueType::Direct) {
        Context->Reject("ResolveTexture", "D3D12 texture resolve requires a direct command list");
        return;
    }
#endif
    const auto src = Lookup(*Context, desc.Source, "ResolveTexture");
    if (!src) return;
    const auto dst = Lookup(*Context, desc.Destination, "ResolveTexture");
    if (!dst) return;
    const auto s = desc.Source->GetDesc(), d = desc.Destination->GetDesc();
    if (NativeDimension(s.Dim) != 2 || NativeDimension(d.Dim) != 2 || s.Format != d.Format || IsDepthStencilFormat(s.Format) || s.SampleCount <= 1 || d.SampleCount != 1 || !s.Usage.HasFlag(TextureUse::CopySource) || !d.Usage.HasFlag(TextureUse::CopyDestination) || desc.SourceMipLevel >= s.MipLevels || desc.DestinationMipLevel >= d.MipLevels || !RangeFits(ArrayLayers(s), desc.SourceArrayLayer, desc.ArrayLayerCount) || !RangeFits(ArrayLayers(d), desc.DestinationArrayLayer, desc.ArrayLayerCount)) {
        Context->Reject("ResolveTexture", "resolve format, samples, usage, or subresources are invalid");
        return;
    }
    if (std::max(1u, s.Width >> desc.SourceMipLevel) != std::max(1u, d.Width >> desc.DestinationMipLevel) || std::max(1u, s.Height >> desc.SourceMipLevel) != std::max(1u, d.Height >> desc.DestinationMipLevel)) {
        Context->Reject("ResolveTexture", "resolve extents do not match");
        return;
    }
#ifdef RADRAY_ENABLE_D3D12
    if (Context->D3D12Device) {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support{};
        support.Format = d3d12::MapType(s.Format);
        const auto device = Context->D3D12Device.Get();
        if (FAILED(device->Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) || !(support.Support1 & D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RESOLVE)) {
            Context->Reject("ResolveTexture", "D3D12 format does not support multisample resolve");
            return;
        }
    }
#endif
    auto converted = desc;
    converted.Source = src.Get();
    converted.Destination = dst.Get();
    Real()->ResolveTexture(converted);
    Track(desc.Source);
    Track(desc.Destination);
}

bool CommandBufferValidation::ValidateQueryQueue(std::string_view operation, std::optional<QueryPipelineStage> stage) const noexcept {
    if (Context->NativeDevice->GetBackend() == GpuBackend::D3D12 && Allocator->Queue->GetQueueType() == QueueType::Copy)
        return Context->Reject(operation, "D3D12 regular timestamp heaps require a direct or compute command list");
#ifdef RADRAY_ENABLE_VULKAN
    if (Context->VulkanDevice) {
        const auto* queue = static_cast<vulkan::CommandBufferVulkan*>(Real())->CmdPool->Queue;
        if (stage) {
            if (!queue->TimestampValidBits || !vulkan::ArePipelineStagesSupportedVulkan(vulkan::MapType(*stage), queue->QueueFlags))
                return Context->Reject(operation, "timestamp stage or timestamps are unsupported by this Vulkan queue family");
        } else if (!(queue->QueueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))) {
            return Context->Reject(operation, "Vulkan query reset/resolve requires a graphics or compute queue");
        }
    }
#else
    RADRAY_UNUSED(operation);
    RADRAY_UNUSED(stage);
#endif
    return true;
}

void CommandBufferValidation::ResetQueryPool(QueryPool* pool, uint32_t first, uint32_t count) noexcept {
    if (!Recording("ResetQueryPool") || !ValidateQueryQueue("ResetQueryPool")) return;
    const auto native = Lookup(*Context, pool, "ResetQueryPool");
    if (!native) return;
    if (!RangeFits(pool->GetCount(), first, count)) {
        Context->Reject("ResetQueryPool", "query range is invalid");
        return;
    }
    Real()->ResetQueryPool(native.Get(), first, count);
    Track(pool);
}

void CommandBufferValidation::WriteTimestamp(const QueryTimestampDescriptor& desc) noexcept {
    if (!Recording("WriteTimestamp", false)) return;
    const auto pool = Lookup(*Context, desc.Pool, "WriteTimestamp");
    if (!pool) return;
    if (uint64_t{desc.Index} + TimestampQueryWidth > desc.Pool->GetCount() || !ValidEnum(desc.Stage)) {
        Context->Reject("WriteTimestamp", "query index or stage is invalid");
        return;
    }
    if (!ValidateQueryQueue("WriteTimestamp", desc.Stage)) return;
    auto converted = desc;
    converted.Pool = pool.Get();
    Real()->WriteTimestamp(converted);
    Track(desc.Pool);
}

void CommandBufferValidation::ResolveQueryData(const QueryResolveDescriptor& desc) noexcept {
    if (!Recording("ResolveQueryData") || !ValidateQueryQueue("ResolveQueryData")) return;
    const auto pool = Lookup(*Context, desc.Pool, "ResolveQueryData");
    if (!pool) return;
    const auto dst = Lookup(*Context, desc.Destination, "ResolveQueryData");
    if (!dst) return;
    const auto buffer = desc.Destination->GetDesc();
    if (!RangeFits(desc.Pool->GetCount(), desc.FirstIndex, desc.Count) || desc.DestinationOffset % 8 || !buffer.Usage.HasFlag(BufferUse::CopyDestination) || !RangeFits(buffer.Size, desc.DestinationOffset, uint64_t(desc.Count) * sizeof(uint64_t))) {
        Context->Reject("ResolveQueryData", "query range, destination usage, or destination range is invalid");
        return;
    }
    auto converted = desc;
    converted.Pool = pool.Get();
    converted.Destination = dst.Get();
    Real()->ResolveQueryData(converted);
    Track(desc.Pool);
    Track(desc.Destination);
}

Nullable<unique_ptr<TextureView>> CreateValidatedTextureView(const shared_ptr<ValidationContext>& context, const TextureViewDescriptor& desc) noexcept {
    const auto texture = WrapperOf<TextureValidation>(*context, desc.Target, "CreateTextureView");
    if (!texture) return nullptr;
    const auto target = desc.Target->GetDesc();
    auto range = desc.Range;
    if ((desc.Dim == TextureDimension::Dim1D || desc.Dim == TextureDimension::Dim2D || desc.Dim == TextureDimension::Dim3D) && range.ArrayLayerCount == SubresourceRange::All) range.ArrayLayerCount = 1;
    if (!range.Aspects && desc.Usage == TextureViewUsage::Resource && IsDepthStencilFormat(target.Format)) range.Aspects = TextureAspect::Depth;
    if (!ValidEnum(desc.Dim) || desc.Dim == TextureDimension::UNKNOWN || !ValidEnum(desc.Format) || desc.Format == TextureFormat::UNKNOWN || !ValidEnum(desc.Usage) || desc.Usage == TextureViewUsage::UNKNOWN) {
        context->Reject("CreateTextureView", "invalid view enum");
        return nullptr;
    }
    const auto normalized = NormalizeSubresourceRange(target, range);
    const bool input = desc.Usage == TextureViewUsage::PixelLocal;
    if (!normalized || NativeDimension(desc.Dim) != NativeDimension(target.Dim) ||
        (input && !context->Caps.SupportsNativeTiledPass) ||
        (!input && desc.PixelLocalLayout != TextureLayout::Undefined)) {
        context->Reject("CreateTextureView", "invalid texture view dimension, format, usage, or range");
        return nullptr;
    }
    const auto count = normalized->ArrayLayerCount;
    const bool nonArrayView = desc.Dim == TextureDimension::Dim1D || desc.Dim == TextureDimension::Dim2D || desc.Dim == TextureDimension::Dim3D;
    const bool cubeView = desc.Dim == TextureDimension::Cube || desc.Dim == TextureDimension::CubeArray;
    if ((nonArrayView && count != 1) || (desc.Dim == TextureDimension::Dim3D && normalized->BaseArrayLayer) || (desc.Dim == TextureDimension::Cube && count != 6) || (desc.Dim == TextureDimension::CubeArray && (normalized->BaseArrayLayer % 6 || count % 6))) {
        context->Reject("CreateTextureView", "view dimension does not match its layer range");
        return nullptr;
    }
    if (context->NativeDevice->GetBackend() == GpuBackend::D3D12 && normalized->BaseArrayLayer && (nonArrayView || desc.Dim == TextureDimension::Cube)) {
        context->Reject("CreateTextureView", "D3D12 non-array views cannot select a nonzero base array layer");
        return nullptr;
    }
    if (context->NativeDevice->GetBackend() == GpuBackend::Vulkan && cubeView && target.Dim != TextureDimension::Cube && target.Dim != TextureDimension::CubeArray) {
        context->Reject("CreateTextureView", "Vulkan cube views require a cube-compatible texture dimension");
        return nullptr;
    }
    const auto usage = input                                          ? TextureUse::PixelLocal
                       : desc.Usage == TextureViewUsage::Resource     ? TextureUse::Resource
                       : desc.Usage == TextureViewUsage::RenderTarget ? TextureUse::RenderTarget
                       : desc.Usage == TextureViewUsage::DepthRead    ? TextureUse::DepthStencilRead
                       : IsDepthStencilViewUsage(desc.Usage)          ? TextureUse::DepthStencilWrite
                                                                      : TextureUse::UnorderedAccess;
    const bool depth = IsDepthStencilViewUsage(desc.Usage);
    const bool mixed = desc.Usage == TextureViewUsage::DepthReadStencilWrite || desc.Usage == TextureViewUsage::DepthWriteStencilRead;
    if (mixed && (!GetTextureFormatAspects(target.Format).HasFlag(TextureAspect::Stencil) || !target.Usage.HasFlag(TextureUse::DepthStencilRead) || !target.Usage.HasFlag(TextureUse::DepthStencilWrite))) {
        context->Reject("CreateTextureView", "mixed permissions require depth/stencil format and read/write usage");
        return nullptr;
    }
    if (!target.Usage.HasFlag(usage) || (depth && (!IsDepthStencilFormat(desc.Format) || normalized->Aspects != GetTextureFormatAspects(desc.Format))) || (desc.Usage == TextureViewUsage::Resource && normalized->Aspects.HasFlag(TextureAspect::Depth) && normalized->Aspects.HasFlag(TextureAspect::Stencil)) || (desc.Usage == TextureViewUsage::UnorderedAccess && (target.SampleCount != 1 || IsDepthStencilFormat(desc.Format)))) {
        context->Reject("CreateTextureView", "view usage or aspects are incompatible with the texture");
        return nullptr;
    }
    auto converted = desc;
    converted.Target = texture.Get()->Real();
    converted.Range = *normalized;
    std::string_view reason;
#ifdef RADRAY_ENABLE_D3D12
    if (context->D3D12Device) reason = d3d12::TextureViewError(*context->D3D12Device.Get(), converted);
#endif
#ifdef RADRAY_ENABLE_VULKAN
    if (context->VulkanDevice) reason = vulkan::TextureViewError(*context->VulkanDevice.Get(), converted);
#endif
    if (!reason.empty()) {
        context->Reject("CreateTextureView", reason);
        return nullptr;
    }
    auto result = context->NativeDevice->CreateTextureView(converted);
    if (!result) return nullptr;
    return make_unique<TextureViewValidation>(context, result.Release(), desc.Target);
}

class VulkanBinarySemaphoreValidation final : public ValidatedObject<VulkanBinarySemaphore> {
public:
    using ValidatedObject::ValidatedObject;
    void SetDebugName(std::string_view name) noexcept override { ForwardDebugName(name); }
};

class QueueValidation final : public ValidatedObject<CommandQueue> {
public:
    using ValidatedObject::ValidatedObject;
    QueueType GetQueueType() const noexcept override {
        if (!Ready("GetQueueType")) Context->Fatal("GetQueueType", "cannot query a destroyed queue");
        return Real()->GetQueueType();
    }
    uint32_t GetTimestampValidBits() const noexcept override {
        return Ready("GetTimestampValidBits") ? Real()->GetTimestampValidBits() : 0;
    }
    TimestampClockCalibrationResult GetTimestampClockCalibration() const noexcept override {
        if (!Ready("GetTimestampClockCalibration")) return {.Status = TimestampClockCalibrationStatus::InvalidQueue};
        return Real()->GetTimestampClockCalibration();
    }
    void Wait() noexcept override {
        if (!Ready("Wait")) return;
        Real()->Wait();
    }
    bool Submit(const CommandQueueSubmitDescriptor& desc) noexcept override {
        return SubmitValidated(desc, {}, nullptr);
    }

private:
    friend class VulkanExtensionValidation;
    bool SubmitValidated(const CommandQueueSubmitDescriptor& desc, const VulkanSubmitDescriptor& vulkan,
                         Nullable<VulkanExtension*> extension) noexcept {
        if (!Ready("Submit") || Context->NativeDevice->IsDeviceLost()) return false;
        const auto validWait = [&](PipelineStages stages) {
            if (!AreWaitStagesSupported(GetQueueType(), stages))
                return Context->Reject("Submit", "wait stages must be nonempty and supported by the queue");
#ifdef RADRAY_ENABLE_VULKAN
            if (Context->VulkanDevice &&
                !vulkan::ArePipelineStagesSupportedVulkan(vulkan::PipelineStagesToVulkan(stages), static_cast<vulkan::QueueVulkan*>(Real())->QueueFlags))
                return Context->Reject("Submit", "wait stages are unsupported by the Vulkan queue family");
#endif
            return true;
        };
        InlineVector<CommandBuffer*, 4> commands;
        for (auto* input : desc.CmdBuffers) {
            const auto wrapper = WrapperOf<CommandBufferValidation>(*Context, input, "Submit");
            if (!wrapper) return false;
            if (wrapper.Get()->State != CommandBufferValidation::RecordingState::Executable || wrapper.Get()->Allocator->Queue != this) {
                Context->Reject("Submit", "commands must be closed, current recordings from this queue");
                return false;
            }
            if (std::find(commands.begin(), commands.end(), wrapper.Get()->Real()) != commands.end()) {
                Context->Reject("Submit", "a command buffer occurs twice in the same submission");
                return false;
            }
            if (!wrapper.Get()->ReferencesLive()) return Context->Reject("Submit", "recorded object has been destroyed");
            commands.push_back(wrapper.Get()->Real());
        }
        InlineVector<FenceWaitDescriptor, 4> waits;
        for (const auto& wait : desc.WaitFences) {
            const auto native = Lookup(*Context, wait.Target, "Submit");
            if (!native || !validWait(wait.DstStages)) return false;
            waits.push_back({native.Get(), wait.Value, wait.DstStages});
        }
        InlineVector<FenceSignalDescriptor, 4> signals;
        for (const auto& signal : desc.SignalFences) {
            const auto native = Lookup(*Context, signal.Target, "Submit");
            if (!native) return false;
            if (signal.Value == std::numeric_limits<uint64_t>::max() || std::ranges::find(signals, native.Get(), &FenceSignalDescriptor::Target) != signals.end())
                return Context->Reject("Submit", "fence signal values must increase and signal each fence once");
            signals.push_back({native.Get(), signal.Value});
        }
        InlineVector<VulkanBinarySemaphoreWaitDescriptor, 4> nativeWaits;
        InlineVector<VulkanBinarySemaphore*, 4> nativeSignals;
        for (const auto& wait : vulkan.WaitSemaphores) {
            const auto sem = Lookup(*Context, wait.Target, "Submit");
            if (!sem || !validWait(wait.DstStages)) return false;
            if (std::ranges::find(nativeWaits, sem.Get(), &VulkanBinarySemaphoreWaitDescriptor::Target) != nativeWaits.end())
                return Context->Reject("Submit", "a binary semaphore can only be waited on once per submission");
            nativeWaits.push_back({sem.Get(), wait.DstStages});
        }
        for (auto* target : vulkan.SignalSemaphores) {
            const auto sem = Lookup(*Context, target, "Submit");
            if (!sem) return false;
            if (std::ranges::find(nativeSignals, sem.Get()) != nativeSignals.end())
                return Context->Reject("Submit", "a binary semaphore can only be signaled once per submission");
            nativeSignals.push_back(sem.Get());
        }
        auto converted = desc;
        converted.CmdBuffers = commands;
        converted.WaitFences = waits;
        converted.SignalFences = signals;
        InlineVector<FenceValidation*, 4> ordered;
        for (const auto& signal : desc.SignalFences) ordered.push_back(static_cast<FenceValidation*>(signal.Target));
        std::ranges::sort(ordered, {}, &ObjectRecord::ObjectId);
        InlineVector<std::unique_lock<std::mutex>, 4> locks;
        for (auto* fence : ordered) locks.emplace_back(fence->SignalMutex);
        for (const auto& signal : desc.SignalFences) {
            if (signal.Value <= static_cast<FenceValidation*>(signal.Target)->SignalFloor()) {
                locks.clear();
                return Context->Reject("Submit", "fence signal values must increase");
            }
        }
        const bool submitted = extension ? extension->Submit(Real(), converted, {nativeWaits, nativeSignals})
                                         : Real()->Submit(converted);
        if (!submitted) return false;
        for (const auto& signal : desc.SignalFences)
            static_cast<FenceValidation*>(signal.Target)->LastSignal = signal.Value;
        for (auto* input : desc.CmdBuffers) {
            auto* command = static_cast<CommandBufferValidation*>(input);
            command->State = CommandBufferValidation::RecordingState::Submitted;
            command->RecordedObjects.clear();
        }
        return true;
    }
};

class TiledPassExtensionValidation final : public TiledPassExtension {
public:
    TiledPassExtensionValidation(Device& owner, const ValidationContext& context) noexcept : _owner(owner), _context(context) {}

    Nullable<shared_ptr<const TiledPassLayout>> CreateTiledPassLayout(const TiledPassLayoutDesc& desc, std::string_view name) override {
        if (!_owner.IsValid() || _owner.IsDeviceLost()) return nullptr;
        if (!EnumContains(desc.Mode)) {
            _context.Reject("CreateTiledPassLayout", "unknown tiled pass mode");
            return nullptr;
        }
        // The native builder unwraps only for GPU work. The layout keeps the caller's device identity.
#ifdef RADRAY_ENABLE_VULKAN
        if (_owner.GetBackend() == GpuBackend::Vulkan && desc.Mode == TiledPassMode::Auto) {
            // This portable flag has no equivalent on a Vulkan color or resolve reference.
            for (const auto& stage : desc.Stages) {
                if (stage.DepthStencilResolve.ReadOnly || std::ranges::any_of(stage.Colors, &TiledAttachmentReference::ReadOnly) ||
                    std::ranges::any_of(stage.Resolves, &TiledAttachmentReference::ReadOnly)) {
                    _context.Reject("CreateTiledPassLayout", "color and resolve attachments must be writable");
                    return nullptr;
                }
            }
            return vulkan::CreateTiledLayoutVulkan(_owner, desc, name);
        }
#endif
        std::string_view reason;
        auto layout = CreateLoweredLayout(_owner, desc, name, &reason);
        if (!reason.empty()) _context.Reject("CreateTiledPassLayout", reason);
        return layout;
    }

private:
    Device& _owner;
    const ValidationContext& _context;
};

class VulkanExtensionValidation final : public VulkanExtension {
public:
    VulkanExtensionValidation(shared_ptr<ValidationContext> context, VulkanExtension* native)
        : _context(std::move(context)), _native(native) {}

    Nullable<IntrusivePtr<RenderPassReservation>> PrepareRenderPass(const RenderPassBeginDescriptor& desc) noexcept override {
        if (!_context->NativeDevice->IsValid() || _context->NativeDevice->IsDeviceLost()) return nullptr;
        InlineVector<RenderPassColorAttachment, 8> colors;
        auto converted = desc;
        if (!ConvertRenderScope(*_context, "PrepareRenderPass", converted, colors)) return nullptr;
        return _native->PrepareRenderPass(converted);
    }

    Nullable<unique_ptr<GraphicsCommandEncoder>> BeginRenderPass(
        CommandBuffer* command, const RenderPassBeginDescriptor& desc, RenderPassReservation& reservation) noexcept override {
        auto wrapper = WrapperOf<CommandBufferValidation>(*_context, command, "BeginRenderPass");
        if (!wrapper || _context->NativeDevice->IsDeviceLost()) return nullptr;
        return wrapper->BeginValidatedRenderPass(desc, [&](const auto& scope, [[maybe_unused]] const AttachmentSignature& signature) -> Nullable<unique_ptr<GraphicsCommandEncoder>> {
#ifdef RADRAY_ENABLE_VULKAN
            if (_context->VulkanDevice && !vulkan::MatchesReservation(*_context->VulkanDevice.Get(), reservation, scope, signature)) {
                _context->Reject("BeginRenderPass", "render pass reservation does not match the device cache or execution key");
                return nullptr;
            }
#endif
            return _native->BeginRenderPass(wrapper->Real(), scope, reservation);
        });
    }

    Nullable<unique_ptr<VulkanBinarySemaphore>> CreateBinarySemaphore() noexcept override {
        if (!_context->NativeDevice->IsValid()) {
            _context->Reject("CreateBinarySemaphore", "device is destroyed");
            return nullptr;
        }
        if (_context->NativeDevice->IsDeviceLost()) return nullptr;
        auto semaphore = _native->CreateBinarySemaphore();
        if (!semaphore) return nullptr;
        return make_unique<VulkanBinarySemaphoreValidation>(_context, semaphore.Release());
    }

    bool Submit(CommandQueue* queue, const CommandQueueSubmitDescriptor& desc, const VulkanSubmitDescriptor& vulkan) noexcept override {
        auto wrapper = WrapperOf<QueueValidation>(*_context, queue, "Submit");
        return wrapper && wrapper->SubmitValidated(desc, vulkan, _native);
    }

private:
    shared_ptr<ValidationContext> _context;
    VulkanExtension* _native;
};

class SwapChainValidation final : public ValidatedObject<SwapChain> {
public:
    SwapChainValidation(shared_ptr<ValidationContext> context, unique_ptr<SwapChain> native)
        : ValidatedObject(std::move(context), std::move(native)) {}
    mutable vector<unique_ptr<TextureValidation>> Images;
    uint64_t LastPresentId{};
    bool CanClearBackBufferCache(std::string_view operation) const noexcept {
        for (const auto& image : Images) {
            if (image && !image->CanDestroy()) {
                Context->Reject(operation, "a back buffer still has dependents");
                return false;
            }
        }
        return true;
    }
    bool ClearBackBufferCache(std::string_view operation) noexcept {
        if (!CanClearBackBufferCache(operation)) return false;
        Images.clear();
        return true;
    }
    void Destroy() noexcept override {
        if (ClearBackBufferCache("Destroy")) ValidatedObject::Destroy();
    }
    void SetDebugName(std::string_view name) noexcept override { ForwardDebugName(name); }
    uint32_t GetBackBufferCount() const noexcept override { return Real()->GetBackBufferCount(); }
    Nullable<Texture*> WrapBackBuffer(Texture* texture) const noexcept {
        for (const auto& image : Images) {
            if (image && image->Real() == texture)
                return image->IsValid() ? image.get() : nullptr;
        }
        auto wrapped = make_unique<TextureValidation>(Context, texture);
        if (!wrapped->IsValid()) return nullptr;
        auto* raw = wrapped.get();
        Images.push_back(std::move(wrapped));
        return raw;
    }
    Nullable<Texture*> GetCurrentBackBuffer() const noexcept override {
        if (!Ready("GetCurrentBackBuffer")) return nullptr;
        auto texture = Real()->GetCurrentBackBuffer();
        return texture ? WrapBackBuffer(texture.Get()) : nullptr;
    }
    SwapChainAcquireResult Acquire(const SwapChainAcquireDescriptor& desc) noexcept override {
        if (!Ready("Acquire")) return {.Status = SwapChainResultCode::InvalidArgument};
        if (Context->NativeDevice->IsDeviceLost()) return {.Status = SwapChainResultCode::DeviceLost};
        const auto isVulkan = Context->NativeDevice->GetBackend() == GpuBackend::Vulkan;
        if (isVulkan != bool(desc.VulkanAcquireSemaphore)) {
            Context->Reject("Acquire", "a binary acquire semaphore is required only on Vulkan");
            return {.Status = SwapChainResultCode::InvalidArgument};
        }
#ifdef RADRAY_ENABLE_VULKAN
        if (Context->VulkanDevice) {
            const auto* chain = static_cast<vulkan::SwapChainVulkan*>(Real());
            if (chain->IsRetired()) return {.Status = SwapChainResultCode::OutOfDate};
            if (chain->HasAcquiredImage()) {
                Context->Reject("Acquire", "present or release the current back buffer first");
                return {.Status = SwapChainResultCode::InvalidArgument};
            }
        }
#endif
        auto converted = desc;
        if (desc.VulkanAcquireSemaphore) {
            converted.VulkanAcquireSemaphore = Lookup(*Context, desc.VulkanAcquireSemaphore.Get(), "Acquire");
            if (!converted.VulkanAcquireSemaphore) return {.Status = SwapChainResultCode::InvalidArgument};
        }
        auto result = Real()->Acquire(converted);
        if (result.BackBuffer) result.BackBuffer = WrapBackBuffer(result.BackBuffer.Get());
        return result;
    }
    SwapChainPresentResult Present(const SwapChainPresentDescriptor& desc) noexcept override {
        if (!Ready("Present")) return {.Status = SwapChainResultCode::InvalidArgument};
        if (Context->NativeDevice->IsDeviceLost()) return {.Status = SwapChainResultCode::DeviceLost};
        const bool isVulkan = Context->NativeDevice->GetBackend() == GpuBackend::Vulkan;
        if ((isVulkan && desc.D3D12) || (!isVulkan && desc.Vulkan)) {
            Context->Reject("Present", "present options do not match the device backend");
            return {.Status = SwapChainResultCode::InvalidArgument};
        }
#ifdef RADRAY_ENABLE_VULKAN
        if (Context->VulkanDevice && !static_cast<vulkan::SwapChainVulkan*>(Real())->HasAcquiredImage()) {
            Context->Reject("Present", "no back buffer has been acquired");
            return {.Status = SwapChainResultCode::InvalidArgument};
        }
#endif
        const uint64_t id = desc.Vulkan ? desc.Vulkan->PresentId : 0;
        if (id && id <= LastPresentId) {
            Context->Reject("Present", "nonzero present IDs must increase for each swap chain");
            return {.Status = SwapChainResultCode::InvalidArgument};
        }
        auto converted = desc;
        if (converted.Vulkan && converted.Vulkan->WaitSemaphore) {
            converted.Vulkan->WaitSemaphore = Lookup(*Context, converted.Vulkan->WaitSemaphore.Get(), "Present");
            if (!converted.Vulkan->WaitSemaphore) return {.Status = SwapChainResultCode::InvalidArgument};
        }
        const auto result = Real()->Present(converted);
        if (id && (result.Status == SwapChainResultCode::Ok || result.Status == SwapChainResultCode::Suboptimal ||
                   result.Status == SwapChainResultCode::OutOfDate || result.Status == SwapChainResultCode::SurfaceLost))
            LastPresentId = id;
        return result;
    }
};

class SwapChainExtensionValidation final : public SwapChainExtension {
public:
    SwapChainExtensionValidation(shared_ptr<ValidationContext> context, SwapChainExtension* native)
        : _context(std::move(context)), _native(native) {}
    SwapChainSurfaceSupport QuerySurfaceSupport(CommandQueue* queue, const NativeSurfaceHandle& surface) const noexcept override {
        if (_context->NativeDevice->IsDeviceLost()) return {.Status = SwapChainResultCode::DeviceLost};
        const auto native = Lookup(*_context, queue, "QuerySurfaceSupport");
        if (!native) return {.Status = SwapChainResultCode::InvalidArgument};
        if (!surface.IsValid()) {
            _context->Reject("QuerySurfaceSupport", "invalid native surface handle");
            return {.Status = SwapChainResultCode::InvalidArgument};
        }
        return _native->QuerySurfaceSupport(native.Get(), surface);
    }
    SwapChainCreateResult CreateSwapChain(const SwapChainDescriptor& desc) noexcept override {
        if (_context->NativeDevice->IsDeviceLost()) return {.Status = SwapChainResultCode::DeviceLost};
        const auto queue = Lookup(*_context, desc.PresentQueue, "CreateSwapChain");
        if (!queue) return {.Status = SwapChainResultCode::InvalidArgument};
        const bool dx = _context->NativeDevice->GetBackend() == GpuBackend::D3D12;
        if (!IsSwapChainDescriptorValid(desc) || (dx && (desc.Vulkan || queue->GetQueueType() != QueueType::Direct)) ||
            (!dx && desc.D3D12)
#ifdef RADRAY_ENABLE_D3D12
            || (dx && (desc.BackBufferCount < 2 || desc.BackBufferCount > DXGI_MAX_SWAP_CHAIN_BUFFERS))
#endif
        ) {
            _context->Reject("CreateSwapChain", "invalid swapchain descriptor or presentation queue");
            return {.Status = SwapChainResultCode::InvalidArgument};
        }
        auto converted = desc;
        converted.PresentQueue = queue.Get();
        if (desc.Vulkan && desc.Vulkan->OldSwapChain) {
            const auto old = WrapperOf<SwapChainValidation>(*_context, desc.Vulkan->OldSwapChain.Get(), "CreateSwapChain");
            if (!old || !old->CanClearBackBufferCache("CreateSwapChain")) return {.Status = SwapChainResultCode::InvalidArgument};
#ifdef RADRAY_ENABLE_VULKAN
            if (_context->VulkanDevice) {
                const auto* chain = static_cast<vulkan::SwapChainVulkan*>(old->Real());
                if (chain->IsRetired() || chain->Desc.Surface != desc.Surface) {
                    _context->Reject("CreateSwapChain", "old swap chain is retired or belongs to another surface");
                    return {.Status = SwapChainResultCode::InvalidArgument};
                }
            }
#endif
            converted.Vulkan->OldSwapChain = old->Real();
        }
        auto result = _native->CreateSwapChain(converted);
        if (result.Value) result.Value = make_unique<SwapChainValidation>(_context, result.Value.Release());
        return result;
    }

private:
    shared_ptr<ValidationContext> _context;
    SwapChainExtension* _native;
};

class ExternalResourceValidation final : public ExternalResourceExtension {
public:
    ExternalResourceValidation(shared_ptr<ValidationContext> context, ExternalResourceExtension* native)
        : _context(std::move(context)), _native(native) {}
    bool AcquireOwnership(CommandBuffer* command, std::span<const ExternalResourceBarrier> barriers) noexcept override {
        return RecordOwnership(command, barriers, true);
    }
    bool ReleaseOwnership(CommandBuffer* command, std::span<const ExternalResourceBarrier> barriers) noexcept override {
        return RecordOwnership(command, barriers, false);
    }
    ExternalResult<ExternalDeviceIdentity> GetDeviceIdentity() const noexcept override { return _native->GetDeviceIdentity(); }
    ExternalSupport QueryBufferSupport(const BufferDescriptor& d, const ExternalResourceDescriptor& e) const noexcept override { return _native->QueryBufferSupport(d, e); }
    ExternalSupport QueryTextureSupport(const TextureDescriptor& d, const ExternalTextureDescriptor& e) const noexcept override { return _native->QueryTextureSupport(d, e); }
    ExternalSupport QueryFenceSupport(ExternalFenceHandleType t) const noexcept override { return _native->QueryFenceSupport(t); }
    ExternalResult<unique_ptr<Buffer>> CreateExportableBuffer(const BufferDescriptor& d, const ExternalResourceDescriptor& e) noexcept override {
        if (auto error = CheckBuffer("CreateExportableBuffer", d, e.HandleType)) return std::move(*error);
        return Wrap<BufferValidation>(_native->CreateExportableBuffer(d, e));
    }
    ExternalResult<unique_ptr<Buffer>> ImportBuffer(BorrowedExternalHandle h, const ExternalBufferInfo& i) noexcept override {
        if (auto error = CheckBuffer("ImportBuffer", i.Descriptor, i.HandleType)) return std::move(*error);
        return Wrap<BufferValidation>(_native->ImportBuffer(h, i));
    }
    ExternalResult<ExternalBufferExport> ExportBuffer(Buffer* object) noexcept override {
        const auto native = Lookup(*_context, object, "ExportBuffer");
        if (!native) return ExternalError{"Expected a live buffer from this device"};
        return _native->ExportBuffer(native.Get());
    }
    ExternalResult<unique_ptr<Texture>> CreateExportableTexture(const TextureDescriptor& d, const ExternalTextureDescriptor& e) noexcept override {
        if (auto error = CheckTexture("CreateExportableTexture", d, e.HandleType)) return std::move(*error);
        return Wrap<TextureValidation>(_native->CreateExportableTexture(d, e));
    }
    ExternalResult<unique_ptr<Texture>> ImportTexture(BorrowedExternalHandle h, const ExternalTextureInfo& i) noexcept override {
        if (auto error = CheckTexture("ImportTexture", i.Descriptor, i.HandleType)) return std::move(*error);
        return Wrap<TextureValidation>(_native->ImportTexture(h, i));
    }
    ExternalResult<ExternalTextureExport> ExportTexture(Texture* object) noexcept override {
        const auto native = Lookup(*_context, object, "ExportTexture");
        if (!native) return ExternalError{"Expected a live texture from this device"};
        return _native->ExportTexture(native.Get());
    }
    ExternalResult<unique_ptr<Fence>> CreateExportableFence(const ExternalFenceDescriptor& d) noexcept override {
        if (!ValidEnum(d.HandleType) || d.InitialValue == std::numeric_limits<uint64_t>::max()) return Reject("CreateExportableFence", "invalid external fence descriptor");
        return Wrap<FenceValidation>(_native->CreateExportableFence(d));
    }
    ExternalResult<unique_ptr<Fence>> ImportFence(BorrowedExternalHandle h, const ExternalFenceInfo& i) noexcept override {
        if (!ValidEnum(i.HandleType)) return Reject("ImportFence", "invalid external fence descriptor");
        return Wrap<FenceValidation>(_native->ImportFence(h, i));
    }
    ExternalResult<ExternalFenceExport> ExportFence(Fence* object) noexcept override {
        const auto native = Lookup(*_context, object, "ExportFence");
        if (!native) return ExternalError{"Expected a live fence from this device"};
        return _native->ExportFence(native.Get());
    }

private:
    template <class Wrapper, class T>
    ExternalResult<unique_ptr<T>> Wrap(ExternalResult<unique_ptr<T>> result) const {
        if (auto* error = std::get_if<ExternalError>(&result)) return std::move(*error);
        auto* object = std::get_if<unique_ptr<T>>(&result);
        if (!object || !*object) return ExternalError{"Native extension returned an empty object"};
        if constexpr (std::is_same_v<T, Fence>)
            return unique_ptr<T>{make_unique<Wrapper>(_context, std::move(*object), true)};
        else
            return unique_ptr<T>{make_unique<Wrapper>(_context, std::move(*object))};
    }

    ExternalError Reject(std::string_view operation, std::string_view reason) const noexcept {
        _context->Reject(operation, reason);
        return ExternalError{string{reason}};
    }

    std::optional<ExternalError> CheckBuffer(std::string_view operation, const BufferDescriptor& desc, ExternalMemoryHandleType type) const noexcept {
        if (!ValidEnum(type) || desc.Memory != MemoryType::DeviceLocal ||
            !IsValidBufferDescriptor(desc, _context->Caps.MaxBufferSize))
            return Reject(operation, "invalid external buffer descriptor or handle type");
        return std::nullopt;
    }

    std::optional<ExternalError> CheckTexture(std::string_view operation, const TextureDescriptor& desc, ExternalMemoryHandleType type) const noexcept {
        if (!ValidEnum(type) || desc.Hints.HasFlag(ResourceHint::Memoryless))
            return Reject(operation, "invalid handle type or memoryless external texture");
        const auto [valid, reason] = ValidateTextureDescriptor(
            desc, _context->Caps.MaxTexture1DDimension, _context->Caps.MaxTexture2DDimension,
            _context->Caps.MaxTexture3DDimension, _context->Caps.MaxTextureArrayLayers);
        if (!valid) return Reject(operation, reason);
        return std::nullopt;
    }

    bool RecordOwnership(CommandBuffer* command, std::span<const ExternalResourceBarrier> barriers, bool acquire) noexcept {
        if (barriers.empty()) return true;
        const auto operation = acquire ? "AcquireOwnership" : "ReleaseOwnership";
        const auto cmd = WrapperOf<CommandBufferValidation>(*_context, command, operation);
        if (!cmd || !cmd->Recording(operation) || _context->NativeDevice->IsDeviceLost()) return false;

        InlineVector<ExternalResourceBarrier, 8> converted;
        converted.reserve(barriers.size());
        for (const auto& barrier : barriers) {
            if (const auto* buffer = std::get_if<ExternalBufferBarrier>(&barrier)) {
                const auto native = Lookup(*_context, buffer->Target, operation);
                if (!native) return false;
                if (!BufferRangeFits(native->GetDesc().Size, buffer->Range)) return _context->Reject(operation, "invalid buffer range");
                converted.emplace_back(ExternalBufferBarrier{native.Get(), buffer->Range});
            } else if (const auto* texture = std::get_if<ExternalTextureBarrier>(&barrier)) {
                const auto native = Lookup(*_context, texture->Target, operation);
                if (!native) return false;
                const auto range = NormalizeExternalTextureRange(native->GetDesc(), texture->Range, _context->Caps.IndependentDepthStencilTransitions);
                if (!range) return _context->Reject(operation, "invalid texture subresource range or aspects");
                converted.emplace_back(ExternalTextureBarrier{native.Get(), *range});
            } else {
                return _context->Reject(operation, "invalid external barrier");
            }
        }
        const bool recorded = acquire ? _native->AcquireOwnership(cmd->Real(), converted) : _native->ReleaseOwnership(cmd->Real(), converted);
        if (!recorded) return false;
        for (const auto& barrier : barriers) {
            if (const auto* buffer = std::get_if<ExternalBufferBarrier>(&barrier)) cmd->Track(buffer->Target);
            if (const auto* texture = std::get_if<ExternalTextureBarrier>(&barrier)) cmd->Track(texture->Target);
        }
        return true;
    }

    shared_ptr<ValidationContext> _context;
    ExternalResourceExtension* _native;
};

class LowLatencyExtensionValidation final : public LowLatencyExtension {
public:
    LowLatencyExtensionValidation(shared_ptr<ValidationContext> context, LowLatencyExtension* native) noexcept;
    bool SetSleepMode(SwapChain* chain, const LatencySleepMode& mode) noexcept override;
    SwapChainResultCode Sleep(SwapChain* chain, std::optional<uint64_t> timeoutNs) noexcept override;
    void SetMarker(SwapChain* chain, uint64_t frameId, LatencyMarker marker) noexcept override;
    size_t GetTimings(SwapChain* chain, std::span<LatencyTimingSample> out) noexcept override;
    bool SetSleepMode(NativeLatencySwapChain chain, const LatencySleepMode& mode) noexcept override;
    SwapChainResultCode Sleep(NativeLatencySwapChain chain, std::optional<uint64_t> timeoutNs) noexcept override;
    void SetMarker(NativeLatencySwapChain chain, uint64_t frameId, LatencyMarker marker) noexcept override;
    size_t GetTimings(NativeLatencySwapChain chain, std::span<LatencyTimingSample> out) noexcept override;

private:
    Nullable<SwapChain*> Chain(SwapChain* chain) const noexcept;
    bool Ready(NativeLatencySwapChain chain) const noexcept;
    shared_ptr<ValidationContext> _context;
    LowLatencyExtension* _native;
};

LowLatencyExtensionValidation::LowLatencyExtensionValidation(shared_ptr<ValidationContext> context, LowLatencyExtension* native) noexcept
    : _context(std::move(context)), _native(native) {}
Nullable<SwapChain*> LowLatencyExtensionValidation::Chain(SwapChain* chain) const noexcept {
    if (!_context->NativeDevice->IsValid() || _context->NativeDevice->IsDeviceLost()) return nullptr;
    return Lookup(*_context, chain, "LowLatency");
}
bool LowLatencyExtensionValidation::SetSleepMode(SwapChain* chain, const LatencySleepMode& mode) noexcept {
    auto native = Chain(chain);
    return native && _native->SetSleepMode(native.Get(), mode);
}
SwapChainResultCode LowLatencyExtensionValidation::Sleep(SwapChain* chain, std::optional<uint64_t> timeoutNs) noexcept {
    if (_context->NativeDevice->IsDeviceLost()) return SwapChainResultCode::DeviceLost;
    auto native = Chain(chain);
    return native ? _native->Sleep(native.Get(), timeoutNs) : SwapChainResultCode::InvalidArgument;
}
void LowLatencyExtensionValidation::SetMarker(SwapChain* chain, uint64_t frameId, LatencyMarker marker) noexcept {
    auto native = Chain(chain);
    if (!native) return;
    if (!frameId || !EnumContains(marker)) {
        _context->Reject("SetMarker", "invalid latency frame ID or marker");
        return;
    }
    _native->SetMarker(native.Get(), frameId, marker);
}
size_t LowLatencyExtensionValidation::GetTimings(SwapChain* chain, std::span<LatencyTimingSample> out) noexcept {
    auto native = Chain(chain);
    return native && !out.empty() ? _native->GetTimings(native.Get(), out) : 0;
}

bool LowLatencyExtensionValidation::Ready(NativeLatencySwapChain chain) const noexcept {
    if (!_context->NativeDevice->IsValid() || _context->NativeDevice->IsDeviceLost()) return false;
    return chain.Handle || _context->NativeDevice->GetBackend() == GpuBackend::D3D12 || _context->Reject("LowLatency", "missing native swap chain");
}
bool LowLatencyExtensionValidation::SetSleepMode(NativeLatencySwapChain chain, const LatencySleepMode& mode) noexcept {
    return Ready(chain) && _native->SetSleepMode(chain, mode);
}
SwapChainResultCode LowLatencyExtensionValidation::Sleep(NativeLatencySwapChain chain, std::optional<uint64_t> timeoutNs) noexcept {
    if (_context->NativeDevice->IsDeviceLost()) return SwapChainResultCode::DeviceLost;
    return Ready(chain) ? _native->Sleep(chain, timeoutNs) : SwapChainResultCode::InvalidArgument;
}
void LowLatencyExtensionValidation::SetMarker(NativeLatencySwapChain chain, uint64_t frameId, LatencyMarker marker) noexcept {
    if (!Ready(chain)) return;
    if (!frameId || !EnumContains(marker)) {
        _context->Reject("SetMarker", "invalid latency frame ID or marker");
        return;
    }
    _native->SetMarker(chain, frameId, marker);
}
size_t LowLatencyExtensionValidation::GetTimings(NativeLatencySwapChain chain, std::span<LatencyTimingSample> out) noexcept {
    return Ready(chain) && !out.empty() ? _native->GetTimings(chain, out) : 0;
}

class DeviceValidation final : public Device {
public:
    void Report(std::string_view operation, std::string_view reason) const noexcept { _context->Reject(operation, reason); }
    Device* NativeDevice() const noexcept { return _context->NativeDevice.get(); }
    explicit DeviceValidation(shared_ptr<ValidationContext> context)
        : _context(std::move(context)), _capabilities(_context->NativeDevice->GetCapabilities()) {
        _capabilities.CanRetainParameterBindings = false;
#ifdef RADRAY_ENABLE_VULKAN
        _context->PublicDevice = this;
#endif
    }
    ~DeviceValidation() noexcept override {
        if (LiveChildren()) _context->Fatal("device destructor", "destroy all device objects before their device");
    }
    bool IsValid() const noexcept override { return _context->NativeDevice->IsValid(); }
    bool LiveChildren() const noexcept {
        std::lock_guard lock{_context->Mutex};
        return _context->LiveOwned != 0;
    }
    void Destroy() noexcept override {
        if (!IsValid()) return;
        if (LiveChildren()) {
            _context->Reject("Destroy", "device still has live owned objects");
            return;
        }
        _lowLatency.reset();
        _swapChainExtension.reset();
        _vulkanExtension.reset();
        _tiledPassExtension.reset();
        _externalResourceExtension.reset();
        _samplers.clear();
        _queues.clear();
        _context->NativeDevice->Destroy();
    }
    bool Ready(std::string_view operation) const noexcept { return IsValid() || _context->Reject(operation, "device is destroyed"); }
    bool IsDeviceLost() const noexcept override { return _context->NativeDevice->IsDeviceLost(); }
    GpuBackend GetBackend() noexcept override {
        if (!Ready("GetBackend")) _context->Fatal("GetBackend", "cannot query a destroyed device");
        return _context->NativeDevice->GetBackend();
    }
    Nullable<DeviceExtension*> QueryExtension(std::string_view name) noexcept override {
        if (!Ready("QueryExtension") || IsDeviceLost()) return nullptr;
        if (name == ExternalResourceExtension::ExtensionName())
            return GetWrappedExtension<ExternalResourceExtension>(_externalResourceExtension);
        if (name == LowLatencyExtension::ExtensionName()) return GetWrappedExtension<LowLatencyExtension>(_lowLatency);
        if (name == SwapChainExtension::ExtensionName())
            return GetWrappedExtension<SwapChainExtension>(_swapChainExtension);
        if (name == VulkanExtension::ExtensionName()) return GetWrappedExtension<VulkanExtension>(_vulkanExtension);
        if (name == TiledPassExtension::ExtensionName()) {
            std::lock_guard lock{_cacheMutex};
            if (!_tiledPassExtension && _context->NativeDevice->GetExtension<TiledPassExtension>())
                _tiledPassExtension = make_unique<TiledPassExtensionValidation>(*this, *_context);
            return _tiledPassExtension.get();
        }
        return _context->NativeDevice->QueryExtension(name);
    }
    CapabilityValue QueryCapability(std::string_view name) const noexcept override {
        if (!Ready("QueryCapability")) _context->Fatal("QueryCapability", "cannot query a destroyed device");
        return _context->NativeDevice->QueryCapability(name);
    }
    const GpuDeviceCapabilities& GetCapabilities() const noexcept override {
        if (!Ready("GetCapabilities")) _context->Fatal("GetCapabilities", "cannot query a destroyed device");
        return _capabilities;
    }
    GpuMemoryBudget QueryMemoryBudget() const noexcept override {
        return Ready("QueryMemoryBudget") ? _context->NativeDevice->QueryMemoryBudget() : GpuMemoryBudget{};
    }
    TextureSupport QueryTextureSupport(const TextureSupportQuery& query) const noexcept override {
        if (!Ready("QueryTextureSupport")) return {};
        if (!IsValidTextureSupportQuery(query)) {
            _context->Reject("QueryTextureSupport", "invalid texture support query");
            return {};
        }
        return _context->NativeDevice->QueryTextureSupport(query);
    }
    AttachmentResolveSupport QueryAttachmentResolveSupport(TextureFormat format, uint32_t samples) const noexcept override {
        if (!Ready("QueryAttachmentResolveSupport") || !ValidEnum(format) || format == TextureFormat::UNKNOWN || samples <= 1 || (samples & (samples - 1))) return {};
        return _context->NativeDevice->QueryAttachmentResolveSupport(format, samples);
    }
    Nullable<CommandQueue*> GetCommandQueue(QueueType type, uint32_t slot) noexcept override {
        if (!Ready("GetCommandQueue")) return nullptr;
        if (!ValidEnum(type) || type == QueueType::MAX_COUNT) {
            _context->Reject("GetCommandQueue", "invalid queue type");
            return nullptr;
        }
        const auto native = _context->NativeDevice->GetCommandQueue(type, slot);
        if (!native) return nullptr;
        std::lock_guard lock{_cacheMutex};
        const auto found = _queues.find(native.Get());
        if (found != _queues.end()) return found->second.get();
        auto wrapper = make_unique<QueueValidation>(_context, native.Get());
        auto* result = wrapper.get();
        _queues.emplace(native.Get(), std::move(wrapper));
        return result;
    }
    Nullable<unique_ptr<CommandAllocator>> CreateCommandAllocator(CommandQueue* queue) noexcept override {
        if (!Ready("CreateCommandAllocator")) return nullptr;
        const auto native = Lookup(*_context, queue, "CreateCommandAllocator");
        if (!native) return nullptr;
        auto result = _context->NativeDevice->CreateCommandAllocator(native.Get());
        if (!result) return nullptr;
        return make_unique<CommandAllocatorValidation>(_context, result.Release(), queue);
    }
    Nullable<unique_ptr<CommandBuffer>> CreateCommandBuffer(CommandAllocator* allocator) noexcept override {
        if (!Ready("CreateCommandBuffer")) return nullptr;
        const auto wrapper = WrapperOf<CommandAllocatorValidation>(*_context, allocator, "CreateCommandBuffer");
        if (!wrapper) return nullptr;
        auto result = _context->NativeDevice->CreateCommandBuffer(wrapper.Get()->Real());
        if (!result) return nullptr;
        return make_unique<CommandBufferValidation>(_context, result.Release(), wrapper.Get());
    }
    Nullable<unique_ptr<Fence>> CreateFence() noexcept override {
        if (!Ready("CreateFence")) return nullptr;
        auto result = _context->NativeDevice->CreateFence();
        if (!result) return nullptr;
        return make_unique<FenceValidation>(_context, result.Release());
    }
    Nullable<unique_ptr<QueryPool>> CreateQueryPool(const QueryPoolDescriptor& desc) noexcept override {
        if (!Ready("CreateQueryPool")) return nullptr;
        if (!desc.Count || desc.Type != QueryType::Timestamp || !_context->Caps.TimestampQueries) {
            _context->Reject("CreateQueryPool", "invalid or unsupported query pool descriptor");
            return nullptr;
        }
        auto result = _context->NativeDevice->CreateQueryPool(desc);
        if (!result) return nullptr;
        return make_unique<QueryPoolValidation>(_context, result.Release());
    }
    Nullable<unique_ptr<Buffer>> CreateBuffer(const BufferDescriptor& desc) noexcept override {
        if (!Ready("CreateBuffer")) return nullptr;
        if (!IsValidBufferDescriptor(desc, _context->Caps.MaxBufferSize)) {
            _context->Reject("CreateBuffer", "invalid buffer size, memory, usage or hints");
            return nullptr;
        }
        auto result = _context->NativeDevice->CreateBuffer(desc);
        if (!result) return nullptr;
        return make_unique<BufferValidation>(_context, result.Release());
    }
    Nullable<unique_ptr<Texture>> CreateTexture(const TextureDescriptor& desc) noexcept override {
        if (!Ready("CreateTexture")) return nullptr;
        const auto [valid, reason] = ValidateTextureDescriptor(
            desc, _context->Caps.MaxTexture1DDimension, _context->Caps.MaxTexture2DDimension,
            _context->Caps.MaxTexture3DDimension, _context->Caps.MaxTextureArrayLayers);
        const auto finalResult = valid ? ValidateTextureSupportLimits(desc, _context->NativeDevice->QueryTextureSupport({desc.Dim, desc.Format, desc.Usage}))
                                       : std::pair<bool, string>{false, reason};
        if (!finalResult.first) {
            _context->Reject("CreateTexture", finalResult.second);
            return nullptr;
        }
        auto result = _context->NativeDevice->CreateTexture(desc);
        if (!result) return nullptr;
        return make_unique<TextureValidation>(_context, result.Release());
    }
    Nullable<unique_ptr<TextureView>> CreateTextureView(const TextureViewDescriptor& desc) noexcept override {
        return Ready("CreateTextureView") ? CreateValidatedTextureView(_context, desc) : nullptr;
    }
    Nullable<unique_ptr<Shader>> CreateShader(const ShaderDescriptor& desc) noexcept override {
        if (!Ready("CreateShader")) return nullptr;
        const auto expected = GetBackend() == GpuBackend::D3D12 ? ShaderBlobCategory::DXIL : ShaderBlobCategory::SPIRV;
        if (desc.Source.empty() || desc.Category != expected || !IsValidShaderStages(desc.Stages) || (expected == ShaderBlobCategory::SPIRV && desc.Source.size() % 4)) {
            _context->Reject("CreateShader", "shader source, target, stages, or SPIR-V size is invalid");
            return nullptr;
        }
        auto result = _context->NativeDevice->CreateShader(desc);
        if (!result) return nullptr;
        return make_unique<ShaderValidation>(_context, result.Release());
    }
    Nullable<unique_ptr<BindingGroupLayout>> CreateBindingGroupLayout(const BindingGroupLayoutDescriptor& desc) noexcept override {
        if (!Ready("CreateBindingGroupLayout")) return nullptr;
        const bool dx = GetBackend() == GpuBackend::D3D12;
        unordered_set<uint32_t> ids;
        std::optional<uint32_t> vkSet;
        std::optional<uint32_t> variableVkBinding;
        uint32_t maxVkBinding = 0;
        bool hasVariableCount = false;
        uint32_t variableMaxCount = 0;
        for (const auto& binding : desc.Bindings) {
            if (!ids.insert(binding.BindingId).second || !IsValidBindingMapping(binding, GetBackend())) {
                _context->Reject("CreateBindingGroupLayout", "duplicate ID or invalid binding mapping");
                return nullptr;
            }
            const bool partiallyBound = binding.Flags.HasFlag(BindingFlag::PartiallyBound);
            const bool variableCount = binding.Flags.HasFlag(BindingFlag::VariableCount);
            if ((partiallyBound || variableCount) && !_context->Caps.DescriptorIndexing) {
                _context->Reject("CreateBindingGroupLayout", "bindless descriptor flags require DescriptorIndexing");
                return nullptr;
            }
            if (variableCount) {
                if (hasVariableCount) {
                    _context->Reject("CreateBindingGroupLayout", "group supports at most one variable-count binding");
                    return nullptr;
                }
                hasVariableCount = true;
                variableMaxCount = binding.Count;
                if (!dx) variableVkBinding = binding.Vulkan->Binding;
            }
            if (!dx) {
#ifdef RADRAY_ENABLE_VULKAN
                if (binding.Vulkan->InputAttachmentIndex && _context->VulkanDevice &&
                    *binding.Vulkan->InputAttachmentIndex >= _context->VulkanDevice->Properties.limits.maxPerStageDescriptorInputAttachments) {
                    _context->Reject("CreateBindingGroupLayout", "input attachment index exceeds the device limit");
                    return nullptr;
                }
#endif
                if (vkSet && *vkSet != binding.Vulkan->Set) {
                    _context->Reject("CreateBindingGroupLayout", "group must occupy one Vulkan set");
                    return nullptr;
                }
                vkSet = binding.Vulkan->Set;
                maxVkBinding = std::max(maxVkBinding, binding.Vulkan->Binding);
            }
            if (binding.ImmutableSampler && !ValidateSampler(*binding.ImmutableSampler)) return nullptr;
        }
        if (variableVkBinding && *variableVkBinding != maxVkBinding) {
            _context->Reject("CreateBindingGroupLayout", "Vulkan variable-count binding must have the highest binding number in its set");
            return nullptr;
        }
        // Native coordinates must be unambiguous inside a group. This is creation validity, not cross-layout compatibility.
        for (size_t i = 0; i < desc.Bindings.size(); ++i)
            for (size_t j = 0; j < i; ++j) {
                const auto& a = desc.Bindings[i];
                const auto& b = desc.Bindings[j];
                if (BindingMappingsOverlap(a, b, GetBackend())) {
                    _context->Reject("CreateBindingGroupLayout", "native binding locations overlap");
                    return nullptr;
                }
            }
        auto native = _context->NativeDevice->CreateBindingGroupLayout(desc);
        if (!native) return nullptr;
        auto result = make_unique<BindingGroupLayoutValidation>(_context, native.Release());
        result->Descriptors.assign(desc.Bindings.begin(), desc.Bindings.end());
        result->HasVariableCount = hasVariableCount;
        result->VariableMaxCount = variableMaxCount;
        for (const auto& binding : desc.Bindings) result->Bindings.push_back({binding.BindingId, binding.Count, binding.Kind, binding.Flags,
                                                                              dx ? binding.D3D12->Placement == D3D12BufferPlacement::RootDescriptor : binding.Vulkan->Placement == VulkanBufferDescriptorPlacement::Dynamic,
                                                                              binding.ImmutableSampler.has_value(), dx ? std::nullopt : binding.Vulkan->InputAttachmentIndex});
        return result;
    }
    Nullable<unique_ptr<PipelineLayout>> CreatePipelineLayout(const PipelineLayoutDescriptor& desc) noexcept override {
        if (!Ready("CreatePipelineLayout")) return nullptr;
        vector<PipelineLayoutGroupDescriptor> converted;
        vector<BindingGroupLayoutValidation*> dependencies;
        unordered_set<uint32_t> slots, pushIds;
        const bool dx = GetBackend() == GpuBackend::D3D12;
        for (const auto& group : desc.Groups) {
            const auto layout = WrapperOf<BindingGroupLayoutValidation>(*_context, group.Layout, "CreatePipelineLayout");
            if (!layout) return nullptr;
            if (!slots.insert(group.GroupSlot).second) {
                _context->Reject("CreatePipelineLayout", "duplicate group slot");
                return nullptr;
            }
            converted.push_back({group.GroupSlot, layout.Get()->Real()});
            dependencies.push_back(layout.Get());
        }
        for (const auto& push : desc.PushConstants) {
            if (!pushIds.insert(push.PushId).second || !IsValidPushConstantRange(push, GetBackend()) ||
                (!dx && uint64_t{push.Vulkan->Offset} + push.Size > _context->Caps.MaxPushConstantBytes)) {
                _context->Reject("CreatePipelineLayout", "invalid push constant ID, mapping, stages or range");
                return nullptr;
            }
        }
        if (!dx && desc.PushConstants.size() > 1) {
            _context->Reject("CreatePipelineLayout", "Vulkan supports one push block");
            return nullptr;
        }
#ifdef RADRAY_ENABLE_VULKAN
        if (_context->VulkanDevice) {
            if (const auto reason = vulkan::ValidateLayoutLimits(*_context->VulkanDevice.Get(), desc)) {
                _context->Reject("CreatePipelineLayout", *reason);
                return nullptr;
            }
        }
#endif
#ifdef RADRAY_ENABLE_D3D12
        if (dx && !d3d12::ValidRootMappings(desc)) {
            _context->Reject("CreatePipelineLayout", "overlapping root signature registers or push constants");
            return nullptr;
        }
#endif
        auto native = _context->NativeDevice->CreatePipelineLayout({converted, desc.PushConstants});
        if (!native) return nullptr;
        auto result = make_unique<PipelineLayoutValidation>(_context, native.Release());
        result->Groups.assign(desc.Groups.begin(), desc.Groups.end());
        result->Pushes.assign(desc.PushConstants.begin(), desc.PushConstants.end());
        for (auto* dependency : dependencies) result->AddDependency(dependency);
        return result;
    }
    Nullable<unique_ptr<ShaderParameterSet>> CreateShaderParameterSet(const ShaderParameterSetDescriptor& desc) noexcept override {
        if (!Ready("CreateShaderParameterSet")) return nullptr;
        const auto layout = WrapperOf<BindingGroupLayoutValidation>(*_context, desc.Layout, "CreateShaderParameterSet");
        if (!layout) return nullptr;
        if (layout->HasVariableCount) {
            if (desc.VariableDescriptorCount == 0 || desc.VariableDescriptorCount > layout->VariableMaxCount) {
                _context->Reject("CreateShaderParameterSet", "variable descriptor count must be in [1, binding upper bound]");
                return nullptr;
            }
        } else if (desc.VariableDescriptorCount != 0) {
            _context->Reject("CreateShaderParameterSet", "variable descriptor count requires a variable-count binding");
            return nullptr;
        }
        auto native = _context->NativeDevice->CreateShaderParameterSet({layout.Get()->Real(), desc.VariableDescriptorCount});
        if (!native) return nullptr;
        return make_unique<ShaderParameterSetValidation>(_context, native.Release(), layout.Get(), desc.VariableDescriptorCount);
    }
    Nullable<unique_ptr<PipelineCache>> CreatePipelineCache(std::span<const byte> initialData) noexcept override {
        if (!Ready("CreatePipelineCache")) return nullptr;
        auto cache = _context->NativeDevice->CreatePipelineCache(initialData);
        if (!cache) return nullptr;
        return make_unique<PipelineCacheValidation>(_context, cache.Release());
    }

    Nullable<unique_ptr<GraphicsPipelineState>> CreateGraphicsPipelineState(const GraphicsPipelineStateDescriptor& desc) noexcept override {
#ifdef RADRAY_ENABLE_VULKAN
        return CreateGraphicsPipelineState(desc, nullptr);
    }

    Nullable<unique_ptr<GraphicsPipelineState>> CreateGraphicsPipelineState(
        const GraphicsPipelineStateDescriptor& desc, Nullable<const vulkan::SubpassTargetVulkan*> subpass) noexcept {
        if (subpass && (!_context->VulkanDevice || !subpass->Layout || &subpass->Layout->GetOwner() != this)) {
            _context->Reject("CreateGraphicsPipelineState", "Vulkan subpasses require a Vulkan device");
            return nullptr;
        }
        const bool allowUnusedTargets = bool(subpass);
#else
        constexpr bool allowUnusedTargets = false;
#endif
        if (!Ready("CreateGraphicsPipelineState")) return nullptr;
        const auto layout = WrapperOf<PipelineLayoutValidation>(*_context, desc.PipelineLayout, "CreateGraphicsPipelineState");
        if (!layout) return nullptr;
#ifdef RADRAY_ENABLE_VULKAN
        if (_context->VulkanDevice && !vulkan::FitsVertexInputLimits(*_context->VulkanDevice.Get(), desc.VertexInput)) {
            _context->Reject("CreateGraphicsPipelineState", "vertex input exceeds Vulkan attribute or binding limits");
            return nullptr;
        }
#endif
#ifdef RADRAY_ENABLE_D3D12
        if (GetBackend() == GpuBackend::D3D12 && !d3d12::FitsVertexInputLimits(desc.VertexInput)) {
            _context->Reject("CreateGraphicsPipelineState", "vertex input exceeds D3D12 element or stride limits");
            return nullptr;
        }
#endif
        for (const auto& attribute : desc.VertexInput.Attributes)
            if (!ValidEnum(attribute.Format)) {
                _context->Reject("CreateGraphicsPipelineState", "invalid vertex attribute format");
                return nullptr;
            }
        for (const auto& buffer : desc.VertexInput.Buffers)
            if (!ValidEnum(buffer.StepMode)) {
                _context->Reject("CreateGraphicsPipelineState", "invalid vertex step mode");
                return nullptr;
            }
        if (!desc.VS || !ValidateVertexInputState(desc.VertexInput) || !ValidEnum(desc.Primitive.Topology) || !ValidEnum(desc.Primitive.Cull) || !ValidEnum(desc.Primitive.FaceClockwise) || !ValidEnum(desc.Primitive.Poly) || (desc.Primitive.StripIndexFormat && (desc.Primitive.Topology != PrimitiveTopology::TriangleStrip && desc.Primitive.Topology != PrimitiveTopology::LineStrip)) || desc.ColorTargets.size() > _context->Caps.MaxColorAttachments || (!std::has_single_bit(desc.MultiSample.Count) || desc.MultiSample.Count > 64)) {
            _context->Reject("CreateGraphicsPipelineState", "invalid vertex input, primitive, attachment count, or sample count");
            return nullptr;
        }
        if (!ValidEnum(desc.Primitive.LineRasterization)) {
            _context->Reject("CreateGraphicsPipelineState", "invalid line rasterization mode");
            return nullptr;
        }
        if (GetBackend() == GpuBackend::D3D12 && desc.Primitive.LineRasterization == LineRasterizationMode::RectangularNarrow && !_context->Caps.NarrowQuadrilateralLines) {
            _context->Reject("CreateGraphicsPipelineState", "narrow quadrilateral line rasterization is unsupported");
            return nullptr;
        }
        if (desc.Primitive.StripIndexFormat && !ValidEnum(*desc.Primitive.StripIndexFormat)) {
            _context->Reject("CreateGraphicsPipelineState", "invalid strip index format");
            return nullptr;
        }
        if (GetBackend() == GpuBackend::D3D12 && desc.Primitive.Poly == PolygonMode::Point) {
            _context->Reject("CreateGraphicsPipelineState", "D3D12 does not support point polygon mode");
            return nullptr;
        }
        for (const auto& target : desc.ColorTargets) {
            if (target.Blend) {
                const auto valid = [](const BlendComponent& component) { return ValidEnum(component.Src) && ValidEnum(component.Dst) && ValidEnum(component.Op); };
                if (!valid(target.Blend->Color) || !valid(target.Blend->Alpha)) {
                    _context->Reject("CreateGraphicsPipelineState", "invalid blend state");
                    return nullptr;
                }
            }
        }
        if (desc.DepthStencil) {
            const auto& state = *desc.DepthStencil;
            if (!ValidEnum(state.Format) || !ValidEnum(state.DepthCompare) || !std::isfinite(state.DepthBias.Clamp) || !std::isfinite(state.DepthBias.SlopScale)) {
                _context->Reject("CreateGraphicsPipelineState", "invalid depth state");
                return nullptr;
            }
            if (state.Stencil) {
                const auto valid = [](const StencilFaceState& face) { return ValidEnum(face.Compare) && ValidEnum(face.FailOp) && ValidEnum(face.DepthFailOp) && ValidEnum(face.PassOp); };
                if (!GetTextureFormatAspects(state.Format).HasFlag(TextureAspect::Stencil) || !valid(state.Stencil->Front) || !valid(state.Stencil->Back) || (state.Stencil->ReadMask | state.Stencil->WriteMask) > 255) {
                    _context->Reject("CreateGraphicsPipelineState", "invalid stencil format, operations, or mask");
                    return nullptr;
                }
            }
        }
        auto converted = desc;
        converted.PipelineLayout = layout.Get()->Real();
        if (desc.Cache) {
            converted.Cache = Lookup(*_context, desc.Cache.Get(), "CreateGraphicsPipelineState");
            if (!converted.Cache) return nullptr;
        }
        const auto shaderEntry = [&](std::optional<ShaderEntry>& entry, ShaderStage stage) {
            if (!entry) return true;
            const auto native = Lookup(*_context, entry->Target, "CreateGraphicsPipelineState");
            if (!native) return false;
            if (entry->EntryPoint.empty() || !entry->Target->GetStages().HasFlag(stage)) return _context->Reject("CreateGraphicsPipelineState", "shader entry has an empty name or incompatible stage");
            entry->Target = native.Get();
            return true;
        };
        if (!shaderEntry(converted.VS, ShaderStage::Vertex) || !shaderEntry(converted.PS, ShaderStage::Pixel)) return nullptr;
        for (const auto& buffer : desc.VertexInput.Buffers)
            if (buffer.Binding >= _context->Caps.MaxVertexInputBindings) {
                _context->Reject("CreateGraphicsPipelineState", "vertex input slot exceeds device limits");
                return nullptr;
            }
        for (const auto& target : desc.ColorTargets)
            if (!ValidEnum(target.Format) || (target.Format == TextureFormat::UNKNOWN && !allowUnusedTargets) || IsDepthStencilFormat(target.Format) || (target.WriteMask.value() & ~uint32_t(ColorWrite::All))) {
                _context->Reject("CreateGraphicsPipelineState", "invalid color target format or write mask");
                return nullptr;
            }
        if (desc.DepthStencil && !IsDepthStencilFormat(desc.DepthStencil->Format)) {
            _context->Reject("CreateGraphicsPipelineState", "depth attachment requires a depth format");
            return nullptr;
        }
        Nullable<unique_ptr<GraphicsPipelineState>> result = nullptr;
#ifdef RADRAY_ENABLE_VULKAN
        if (auto native = _context->VulkanDevice) {
            if (!vulkan::ValidateSubpassPipelineVulkan(converted, subpass, *native.Get())) {
                _context->Reject("CreateGraphicsPipelineState", "input bindings or attachment signature do not match the selected Vulkan subpass");
                return nullptr;
            }
            std::string_view unsupported;
            result = native->CreateGraphicsPipelineState(converted, subpass, &unsupported);
            if (!unsupported.empty()) _context->Reject("CreateGraphicsPipelineState", unsupported);
        } else
#endif
        {
            result = _context->NativeDevice->CreateGraphicsPipelineState(converted);
        }
        if (!result) return nullptr;
        auto pipeline = make_unique<GraphicsPipelineValidation>(_context, result.Release(), layout.Get(), desc);
#ifdef RADRAY_ENABLE_VULKAN
        if (subpass) pipeline->Target = *subpass.Get();
#endif
        return pipeline;
    }
    Nullable<unique_ptr<ComputePipelineState>> CreateComputePipelineState(const ComputePipelineStateDescriptor& desc) noexcept override {
        if (!Ready("CreateComputePipelineState")) return nullptr;
        const auto layout = WrapperOf<PipelineLayoutValidation>(*_context, desc.PipelineLayout, "CreateComputePipelineState");
        if (!layout) return nullptr;
        const auto shader = Lookup(*_context, desc.CS.Target, "CreateComputePipelineState");
        if (!shader) return nullptr;
        if (desc.CS.EntryPoint.empty() || !desc.CS.Target->GetStages().HasFlag(ShaderStage::Compute)) {
            _context->Reject("CreateComputePipelineState", "compute shader name or stage is invalid");
            return nullptr;
        }
        auto converted = desc;
        converted.PipelineLayout = layout.Get()->Real();
        converted.CS.Target = shader.Get();
        if (desc.Cache) {
            converted.Cache = Lookup(*_context, desc.Cache.Get(), "CreateComputePipelineState");
            if (!converted.Cache) return nullptr;
        }
        auto result = _context->NativeDevice->CreateComputePipelineState(converted);
        if (!result) return nullptr;
        return make_unique<ComputePipelineValidation>(_context, result.Release(), layout.Get());
    }
    bool ValidateSampler(const SamplerDescriptor& desc) const noexcept {
        if (!IsValidSamplerDescriptor(desc))
            return _context->Reject("CreateSampler", "invalid sampler modes, LOD range or unnormalized coordinates");
        const auto& caps = _context->Caps;
        if (desc.MipLodBias < caps.MinSamplerLodBias || desc.MipLodBias > caps.MaxSamplerLodBias ||
            (desc.AnisotropyClamp > 1 && (!caps.SamplerAnisotropy || desc.AnisotropyClamp > caps.MaxSamplerAnisotropy)) ||
            (desc.AnisotropyClamp > 1 && desc.MipmapFilter == FilterMode::Nearest && !caps.SamplerAnisotropyPointMip) ||
            (desc.Reduction != SamplerReductionMode::WeightedAverage && !caps.SamplerFilterMinmax) ||
            (desc.UnnormalizedCoordinates && !caps.SamplerUnnormalizedCoordinates) ||
            ((static_cast<uint32_t>(desc.BorderColor) & 1u) && !caps.SamplerIntegerBorderColor) ||
            ((desc.AddressS == AddressMode::MirrorClampToEdge || desc.AddressT == AddressMode::MirrorClampToEdge || desc.AddressR == AddressMode::MirrorClampToEdge) && !caps.SamplerMirrorClampToEdge))
            return _context->Reject("CreateSampler", "sampler exceeds backend device capabilities");

        return true;
    }
    Nullable<unique_ptr<Sampler>> CreateSampler(const SamplerDescriptor& desc) noexcept override {
        if (!Ready("CreateSampler") || !ValidateSampler(desc)) return nullptr;
        auto result = _context->NativeDevice->CreateSampler(desc);
        if (!result) return nullptr;
        return make_unique<SamplerValidation>(_context, result.Release());
    }
    Nullable<Sampler*> GetOrCreateSampler(const SamplerDescriptor& desc) noexcept override {
        if (!Ready("GetOrCreateSampler") || !ValidateSampler(desc)) return nullptr;
        std::lock_guard lock{_cacheMutex};
        const auto native = _context->NativeDevice->GetOrCreateSampler(desc);
        if (!native) return nullptr;
        const auto found = _samplers.find(native.Get());
        if (found != _samplers.end()) return found->second.get();
        auto result = make_unique<SamplerValidation>(_context, native.Get());
        auto* pointer = result.get();
        _samplers.emplace(native.Get(), std::move(result));
        return pointer;
    }

private:
    template <class Interface, class Wrapper>
    Nullable<DeviceExtension*> GetWrappedExtension(unique_ptr<Wrapper>& cached) noexcept {
        std::lock_guard lock{_cacheMutex};
        if (!cached) {
            auto native = _context->NativeDevice->GetExtension<Interface>();
            if (!native) return nullptr;
            cached = make_unique<Wrapper>(_context, native.Get());
        }
        return cached.get();
    }

    shared_ptr<ValidationContext> _context;
    GpuDeviceCapabilities _capabilities;
    std::mutex _cacheMutex;
    unique_ptr<ExternalResourceValidation> _externalResourceExtension;
    unique_ptr<LowLatencyExtensionValidation> _lowLatency;
    unique_ptr<SwapChainExtensionValidation> _swapChainExtension;
    unique_ptr<VulkanExtensionValidation> _vulkanExtension;
    unique_ptr<TiledPassExtensionValidation> _tiledPassExtension;
    unordered_map<CommandQueue*, unique_ptr<QueueValidation>> _queues;
    unordered_map<Sampler*, unique_ptr<SamplerValidation>> _samplers;
};

}  // namespace

Nullable<GpuObject*> UnwrapValidationObject(GpuObject* object) noexcept {
    if (!object) return nullptr;
    if (auto* device = dynamic_cast<DeviceValidation*>(object))
        return device->IsValid() ? device->NativeDevice() : nullptr;
    // ObjectRecord is a sibling base shared by all validation wrappers.
    if (auto* record = dynamic_cast<ObjectRecord*>(object))
        return record->Ready("UnwrapValidationObject") ? record->Native : nullptr;
    return object;
}

bool ReleaseValidationSwapChainBackBuffers(SwapChain* chain, std::string_view operation) noexcept {
    if (!chain || typeid(*chain) != typeid(SwapChainValidation)) return true;
    auto* validated = static_cast<SwapChainValidation*>(chain);
    return validated->Ready(operation) && validated->ClearBackBufferCache(operation);
}

Nullable<shared_ptr<Device>> CreateValidationDevice(shared_ptr<Device> device, const GpuValidationOptions& options) {
    auto context = make_shared<ValidationContext>();
#ifdef RADRAY_ENABLE_D3D12
    context->D3D12Device = dynamic_cast<d3d12::DeviceD3D12*>(device.get());
#endif
#ifdef RADRAY_ENABLE_VULKAN
    context->VulkanDevice = dynamic_cast<vulkan::DeviceVulkan*>(device.get());
#endif
    context->NativeDevice = std::move(device);
    if (context->NativeDevice) {
        context->Caps = ReadValidationCaps(*context->NativeDevice);
    }
    context->Options = options;
    return make_shared<DeviceValidation>(std::move(context));
}

#ifdef RADRAY_ENABLE_VULKAN
bool ReportRenderPassError(Device& device, std::string_view operation, std::string_view reason) noexcept {
    auto* wrapper = dynamic_cast<DeviceValidation*>(&device);
    if (!wrapper) return false;
    wrapper->Report(operation, reason);
    return true;
}

Nullable<unique_ptr<GraphicsPipelineState>> CreateValidationSubpassPipeline(
    Device& device, const GraphicsPipelineStateDescriptor& desc, const vulkan::SubpassTargetVulkan& target) noexcept {
    if (auto* wrapped = dynamic_cast<DeviceValidation*>(&device)) return wrapped->CreateGraphicsPipelineState(desc, &target);
    return nullptr;
}

Nullable<unique_ptr<GraphicsCommandEncoder>> BeginValidationRenderPass(
    CommandBuffer& command, const RenderPassBeginDescriptor& desc, const vulkan::RenderPassInstanceVulkan& instance) noexcept {
    if (auto* wrapped = dynamic_cast<CommandBufferValidation*>(&command)) return wrapped->BeginRenderPass(desc, instance);
    return nullptr;
}

bool IsValidationSubpassValid(GraphicsCommandEncoder& encoder, std::optional<uint32_t> index) noexcept {
    const auto* wrapped = dynamic_cast<GraphicsEncoderValidation*>(&encoder);
    return wrapped && wrapped->Open && !wrapped->StageFailed && wrapped->Target.Layout && (!index || wrapped->Target.Index == *index);
}

bool RecordValidationSubpassCommand(GraphicsCommandEncoder& encoder, Nullable<const vulkan::SubpassDependencyVulkan*> barrier) noexcept {
    auto* wrapped = dynamic_cast<GraphicsEncoderValidation*>(&encoder);
    const auto operation = barrier ? "SubpassBarrier" : "NextSubpass";
    if (!wrapped || wrapped->StageFailed || !wrapped->Active(operation)) return false;
    auto& target = wrapped->Target;
    if (!target.Layout) return wrapped->Context->Reject(operation, "no active Vulkan subpass");
    auto* native = static_cast<vulkan::SimulateCommandEncoderVulkan*>(wrapped->Real());
    if (barrier) {
        if (barrier->Source != target.Index || barrier->Destination != target.Index || !target.Layout->CoversDependency(*barrier.Get()))
            return wrapped->CheckStage(wrapped->Context->Reject(operation, "barrier exceeds the active self-dependency"));
        return wrapped->CheckStage(native->SubpassBarrier(*barrier.Get()));
    }
    if (target.Index + 1 >= target.Layout->GetDesc().Subpasses.size())
        return wrapped->CheckStage(wrapped->Context->Reject(operation, "no next Vulkan subpass"));
    if (!wrapped->CheckStage(native->NextSubpass())) return false;
    ++target.Index;
    wrapped->EnterSubpass();
    return true;
}
#endif

}  // namespace radray::gpu::detail
