#include "dxc_metadata.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

#include <radray/gpu/types.h>
#include <radray/hash.h>
#include <radray/logger.h>
#include <radray/platform.h>
#include <radray/shader/shader_compiler_contract.h>
#include <radray/types.h>

#ifdef RADRAY_PLATFORM_WINDOWS
// dxcapi.h expects the Win32 COM declarations to be available.
#include <radray/win32_headers.h>  // IWYU pragma: keep
#include <objidl.h>                // IWYU pragma: keep
#endif
#include <dxc/dxcapi_radrayext.h>
#include <dxc/radray_records.h>
#include <dxc/radray_metadata.h>

namespace radray::shader::detail {
namespace {

namespace md = metadata;

static_assert(kRadRayDxcAbiVersion == kShaderCompilerAbiVersion);
static_assert(kRadRayDxcMetadataSchemaVersion == kShaderMetadataSchemaVersion);
static_assert(kRadRayDxcDiscoveryWireMagic == kShaderDiscoveryWireMagic && kRadRayDxcDiscoveryWireSchemaVersion == kShaderDiscoveryWireSchemaVersion);
static_assert(kRadRayDxcShaderWireMagic == kShaderWireMagic && kRadRayDxcShaderWireSchemaVersion == kShaderWireSchemaVersion);
static_assert(kRadRayDxcContractWireMagic == kShaderContractWireMagic && kRadRayDxcContractWireSchemaVersion == kShaderContractWireSchemaVersion);
static_assert(md::HeaderSize == WireMetadataEnvelope{}.HeaderSize);
static_assert(md::Unknown == kShaderNoType && md::Unknown == kShaderNoSampler);
static_assert(static_cast<uint32_t>(md::BindingKind::InputAttachment) == 11);

struct Lane {
    md::Reader Reader;
    WireMetadataEnvelope Envelope;
    uint32_t BytesOffset;
};

WireBlobRange Absolute(const Lane& lane, md::Range range) noexcept {
    return {lane.BytesOffset + range.Offset, range.Size};
}

bool OpenLane(std::span<const byte> blob, Lane& lane) noexcept {
    if (blob.size() > std::numeric_limits<uint32_t>::max()) return false;
    const auto* data = reinterpret_cast<const uint8_t*>(blob.data());
    auto& reader = lane.Reader;
    if (!reader.Open({data, static_cast<uint32_t>(blob.size())}) || !reader.VerifyDigests()) return false;
    const auto& info = reader.Info();
    const bool dxil = info.Target == static_cast<uint32_t>(ShaderTarget::DXIL);
    // RHI programs contain at most one module per graphics stage or one compute
    // module. A stage mask cannot represent library or per-entry policies.
    if (info.ToolchainIdentity != kShaderToolchainIdentity || !info.StageMask || (info.StageMask & ~7u) ||
        ((info.StageMask & 4u) && info.StageMask != 4u) || (info.Flags & md::FullReflection) ||
        (dxil && (info.Flags & md::Imported)) || reader.Count<md::Entry>() != static_cast<uint32_t>(std::popcount(info.StageMask)) ||
        reader.Count<md::Module>() != reader.Count<md::Entry>()) return false;

    // Reader::Open checked the directory, strides and all referenced ranges. SDK ranges
    // are relative to their pool, while the public artifact view uses absolute offsets.
    const auto section = [data](md::Section id) {
        const auto* entry = data + md::HeaderSize + static_cast<uint32_t>(id) * md::DirectoryStride;
        return WireBlobRange{md::ReadU32(entry + 4), md::ReadU32(entry + 8) * md::ReadU32(entry + 12)};
    };
    lane.BytesOffset = section(md::Section::Bytes).Offset;
    auto& out = lane.Envelope;
    out.TotalSize = info.TotalSize;
    out.Target = static_cast<uint8_t>(info.Target);
    out.StageMask = static_cast<uint8_t>(info.StageMask);
    out.Flags = static_cast<uint16_t>(info.Flags);
    out.EntryRecords = section(md::Section::Entry);
    out.BindingRecords = section(md::Section::Binding);
    out.TypeRecords = section(md::Section::Type);
    out.RootConstantRecords = section(md::Section::Push);
    out.VertexInputRecords = section(md::Section::Signature);
    out.SamplerRecords = section(md::Section::Sampler);
    out.Bytecode = section(md::Section::Bytecode);
    out.ToolchainIdentity = info.ToolchainIdentity;
    out.Contract = std::bit_cast<Hash128>(info.Contract);
    out.BytecodeDigest = std::bit_cast<Hash128>(info.BytecodeDigest);
    out.BasePipelineLayoutDigest = std::bit_cast<Hash128>(info.BasePipelineLayoutDigest);
    out.GpuArtifact = std::bit_cast<Hash128>(info.GpuArtifact);

    uint32_t modules = 0;
    std::optional<std::string_view> signature;
    for (uint32_t i = 0; i < reader.Count<md::Entry>(); ++i) {
        md::Entry entry;
        if (!reader.Get(i, entry) || !entry.Name.Size || (modules & (1u << entry.ModuleIndex))) return false;
        modules |= 1u << entry.ModuleIndex;
        md::Root root;
        if (entry.RootIndex != md::Unknown &&
            (!reader.Get(entry.RootIndex, root) || root.Local || dxil != (root.Serialized.Size != 0))) return false;
        auto serialized = reader.String(root.Serialized);
        if (signature && *signature != serialized) return false;
        signature = serialized;
        if (!serialized.empty()) out.RootSignature = Absolute(lane, root.Serialized);
    }
    return true;
}

std::optional<uint32_t> GetEntry(const Lane& lane, uint32_t index, ShaderArtifactEntryRecord& out) noexcept {
    md::Entry entry;
    md::Module module;
    if (!lane.Reader.Get(index, entry) || !lane.Reader.Get(entry.ModuleIndex, module)) return std::nullopt;
    out.Name = Absolute(lane, entry.Name);
    out.Stage = static_cast<uint8_t>(entry.Stage);
    out.InterfaceOffset = module.BytecodeOffset;
    out.InterfaceSize = module.BytecodeSize;
    return entry.ModuleIndex;
}

// Only constants have a CPU payload in the RHI. Other SDK type trees describe native
// signatures, storage elements and pointers and remain available in the original blob.
ShaderArtifactTypeRecord ConvertType(const Lane& lane, const md::Type& t, uint32_t nested) noexcept {
    // Vulkan lowers HLSL bool fields to uint32. The SDK retains the source kind
    // alongside the physical layout for compiled shaders, unlike bare SPIR-V.
    const auto scalar = t.SourceScalarKind == static_cast<uint32_t>(md::Scalar::Bool) &&
                                t.ScalarKind == static_cast<uint32_t>(md::Scalar::Uint) && t.BitWidth == 32
                            ? t.SourceScalarKind
                            : t.ScalarKind;
    return {.Name = Absolute(lane, t.Name),
            .Kind = t.Kind,
            .ElementCount = t.ElementCount,
            .Offset = t.Offset,
            .Size = t.Size,
            .Stride = t.Stride,
            .Flags = t.Flags,
            .TypeIndex = nested,
            .ScalarKind = scalar,
            .RowCount = t.RowCount,
            .ColumnCount = t.ColumnCount,
            .ElementKind = t.ElementKind,
            .ElementSize = t.ElementSize,
            .MatrixStride = t.MatrixStride};
}

using FieldKey = std::pair<std::string_view, array<uint32_t, 13>>;

FieldKey TypeKey(const Lane& lane, const ShaderArtifactTypeRecord& t) noexcept {
    return {lane.Reader.String({t.Name.Offset - lane.BytesOffset, t.Name.Size}),
            {t.Kind, t.ElementCount, t.Offset, t.Size, t.Stride, t.Flags, t.TypeIndex, t.ScalarKind,
             t.RowCount, t.ColumnCount, t.ElementKind, t.ElementSize, t.MatrixStride}};
}

// Resolve the reachable roots bottom-up, independently of table order. Two modules
// may publish the same cbuffer with distinct type indices. Compare every field after
// resolving nested types, and reject cycles without descending the caller's stack.
bool ProjectTypes(const Lane& lane, ArtifactRecords records) {
    const auto& reader = lane.Reader;
    const auto hasType = [](const auto& r) { return r.TypeIndex != md::Unknown; };
    if (!std::ranges::any_of(records.Bindings, hasType) && !std::ranges::any_of(records.RootConstants, hasType)) return true;
    const uint32_t count = reader.Count<md::Type>();
    vector<md::Type> types(count);
    vector<vector<uint32_t>> children(count);
    for (uint32_t i = 0; i < count; ++i) {
        auto& type = types[i];
        if (!reader.Get(i, type)) return false;
        if (type.ParentIndex != md::Unknown) children[type.ParentIndex].push_back(i);
    }
    vector<uint32_t> pending;
    vector<bool> reachable(count);
    vector<vector<uint32_t>> dependents(count);
    vector<uint32_t> unresolved(count);
    vector<uint32_t> ready;
    const auto mark = [&](uint32_t index) {
        if (index != md::Unknown && !reachable[index]) {
            reachable[index] = true;
            pending.push_back(index);
        }
    };
    for (const auto& b : records.Bindings) mark(b.TypeIndex);
    for (const auto& p : records.RootConstants) mark(p.TypeIndex);
    for (size_t i = 0; i < pending.size(); ++i) {
        auto index = pending[i];
        const auto& root = types[index];
        if (root.Kind != static_cast<uint32_t>(md::TypeKind::Struct) ||
            root.ParentIndex != md::Unknown || root.TypeIndex != md::Unknown) return false;
        auto& members = children[index];
        for (auto child : members) {
            const auto& field = types[child];
            if (!children[child].empty() || field.Dimensions.Size > 3 ||
                (field.ScalarKind && field.BitWidth != 32)) return false;
            if (field.TypeIndex != md::Unknown) {
                mark(field.TypeIndex);
                dependents[field.TypeIndex].push_back(index);
                ++unresolved[index];
            }
        }
        if (!unresolved[index]) ready.push_back(index);
        std::ranges::sort(members, {}, [&](uint32_t child) { return types[child].Offset; });
    }
    vector<uint32_t> remap(count, md::Unknown);
    map<vector<FieldKey>, uint32_t> interned;
    for (size_t i = 0; i < ready.size(); ++i) {
        const auto index = ready[i];
        auto& output = records.Types;
        const auto first = static_cast<uint32_t>(output.size());
        output.push_back(ConvertType(lane, types[index], md::Unknown));
        for (auto child : children[index]) {
            const auto& field = types[child];
            output.push_back(ConvertType(lane, field, field.TypeIndex == md::Unknown ? md::Unknown : remap[field.TypeIndex]));
            output.back().ParentIndex = first;
        }
        vector<FieldKey> key;
        key.reserve(output.size() - first);
        for (size_t j = first; j < output.size(); ++j) key.push_back(TypeKey(lane, output[j]));
        const auto [it, inserted] = interned.emplace(std::move(key), first);
        remap[index] = it->second;
        if (!inserted) output.resize(first);
        for (auto parent : dependents[index]) {
            if (!--unresolved[parent]) ready.push_back(parent);
        }
    }
    if (ready.size() != pending.size()) return false;
    for (auto& b : records.Bindings)
        if (b.TypeIndex != md::Unknown) b.TypeIndex = remap[b.TypeIndex];
    for (auto& p : records.RootConstants)
        if (p.TypeIndex != md::Unknown) p.TypeIndex = remap[p.TypeIndex];
    return true;
}

uint32_t InternSampler(const md::Sampler& s, vector<ShaderArtifactSamplerRecord>& samplers) {
    ShaderArtifactSamplerRecord state{
        s.MagFilter, s.MinFilter, s.MipmapMode, s.AddressModeU, s.AddressModeV, s.AddressModeW,
        s.MipLodBias, s.AnisotropyEnable, s.MaxAnisotropy, s.CompareEnable, s.CompareOp,
        s.MinLod, s.MaxLod, s.BorderColor, s.ReductionMode, s.Flags};
    auto it = std::ranges::find(samplers, state);
    auto index = static_cast<uint32_t>(it - samplers.begin());
    if (it == samplers.end()) samplers.push_back(state);
    return index;
}

string ProjectResources(const Lane& lane, ArtifactRecords records) {
    const auto& reader = lane.Reader;
    const bool dxil = lane.Envelope.Target == static_cast<uint8_t>(ShaderTarget::DXIL);
    vector<uint32_t> bindings(reader.Count<md::Binding>());
    vector<uint32_t> pushes(reader.Count<md::Push>());
    vector<uint32_t> samplers(bindings.size(), md::Unknown);
    for (uint32_t i = 0; i < reader.Count<md::Use>(); ++i) {
        md::Use use;
        md::Entry entry;
        if (!reader.Get(i, use) || !reader.Get(use.EntryIndex, entry)) return "invalid shader entry use";
        const auto bit = 1u << entry.Stage;
        if (use.BindingIndex != md::Unknown) {
            if (bindings[use.BindingIndex] & bit) return "duplicate binding use for a shader entry";
            bindings[use.BindingIndex] |= bit;
            samplers[use.BindingIndex] = use.SamplerIndex;
        } else if (use.PushIndex != md::Unknown) {
            if (pushes[use.PushIndex] & bit) return "duplicate push use for a shader entry";
            pushes[use.PushIndex] |= bit;
        }
    }
    for (uint32_t i = 0; i < bindings.size(); ++i) {
        md::Binding b;
        if (!reader.Get(i, b) || b.StageMask != bindings[i] || b.SamplerIndex != samplers[i])
            return "binding does not match its per-entry uses";
        const auto kind = DecodeBindingKind(b.Type);
        if (!kind || !b.Count || b.Binding >= md::NotApplicable || b.Group >= md::NotApplicable)
            return radray::format("unsupported binding '{}' (kind {}, count {})", reader.String(b.Name), b.Type, b.Count);
        if (dxil && b.RegisterKind != static_cast<uint32_t>(gpu::GetBindingRegisterClass(*kind)))
            return "DXIL register class does not match its binding kind";
        auto& binding = records.Bindings.emplace_back();
        binding.Name = Absolute(lane, b.Name);
        binding.Group = b.Group;
        binding.Binding = b.Binding;
        binding.Type = b.Type;
        binding.Count = b.Count;
        binding.StageMask = bindings[i];
        binding.Placement = b.Placement;
        if (*kind == gpu::BindingKind::CBuffer) {
            if (b.TypeIndex == md::Unknown || b.BufferByteSize >= md::NotApplicable) return "incomplete cbuffer layout";
            binding.TypeIndex = b.TypeIndex;
            binding.BufferByteSize = b.BufferByteSize;
        }
        if (b.Type == static_cast<uint32_t>(md::BindingKind::InputAttachment)) {
            if (dxil || b.InputAttachmentIndex >= md::NotApplicable || b.InputScalarKind < 1 ||
                b.InputScalarKind > 3 || b.MultisampledInput > 1) return "invalid Vulkan input attachment";
            binding.InputAttachmentIndex = b.InputAttachmentIndex;
            binding.InputScalarKind = static_cast<ShaderScalarKind>(b.InputScalarKind);
            binding.MultisampledInput = b.MultisampledInput != 0;
        }
        if (b.SamplerIndex != md::Unknown) {
            md::Sampler state;
            if (*kind != gpu::BindingKind::Sampler || !reader.Get(b.SamplerIndex, state))
                return "invalid static sampler reference";
            // D3D12 consumes the serialized carrier. Vulkan needs the translated state.
            if (!dxil) binding.SamplerIndex = InternSampler(state, records.Samplers);
        }
    }
    for (uint32_t i = 0; i < pushes.size(); ++i) {
        md::Push p;
        if (!reader.Get(i, p) || p.StageMask != pushes[i] ||
            (dxil && (p.Register >= md::NotApplicable || p.RegisterSpace >= md::NotApplicable)))
            return "invalid root constant or push block use";
        records.RootConstants.push_back({Absolute(lane, p.Name), p.RegisterSpace, p.Register,
                                         p.Offset, p.Size, pushes[i], p.Flags, p.TypeIndex});
    }
    return {};
}

auto ResourceLayout(const ShaderArtifactBindingRecord& b) noexcept {
    return std::tie(b.Group, b.Binding, b.Type, b.Count, b.Placement, b.SamplerIndex, b.TypeIndex,
                    b.BufferByteSize, b.InputAttachmentIndex, b.InputScalarKind, b.MultisampledInput);
}

auto ResourceLayout(const ShaderArtifactRootConstantRecord& p) noexcept {
    return std::tie(p.RegisterSpace, p.Register, p.Offset, p.Size, p.Flags, p.TypeIndex);
}

// The RHI binding kind alone does not distinguish a 2D image from a 3D image,
// or two structured buffers with different element strides. Compare native
// shapes within a lane without comparing module-local IDs or actual accesses.
bool SameBindingShape(const md::Reader& reader, uint32_t lhs, uint32_t rhs) noexcept {
    md::Binding a, b;
    if (!reader.Get(lhs, a) || !reader.Get(rhs, b)) return false;
    const auto shape = [](const md::Binding& r) {
        return std::tie(r.RegisterKind, r.Dimension, r.Arrayed, r.Multisampled, r.SampleCount,
                        r.Depth, r.ImageFormat, r.Sampled, r.ScalarKind, r.BitWidth, r.Components,
                        r.ElementStride, r.Comparison, r.Dimensions.Size);
    };
    if (shape(a) != shape(b)) return false;
    for (uint32_t i = 0; i < a.Dimensions.Size; ++i) {
        uint32_t x, y;
        if (!reader.Word(a.Dimensions, i, x) || !reader.Word(b.Dimensions, i, y) || x != y) return false;
    }
    return true;
}

// A declaration shared across modules becomes one RHI slot only if its coordinates,
// payload, and all placement data agree. Never merge a duplicate within one stage.
template <typename T>
string MergeStages(const Lane& lane, vector<T>& resources) {
    map<std::string_view, uint32_t> byName;
    for (uint32_t i = 0; i < resources.size(); ++i) {
        auto& record = resources[i];
        const auto name = lane.Reader.String({record.Name.Offset - lane.BytesOffset, record.Name.Size});
        const auto [it, inserted] = byName.emplace(name, i);
        if (inserted) continue;
        auto& old = resources[it->second];
        if ((old.StageMask & record.StageMask) || ResourceLayout(old) != ResourceLayout(record))
            return radray::format("incompatible declarations of '{}' in shader modules", name);
        if constexpr (std::is_same_v<T, ShaderArtifactBindingRecord>) {
            if (!SameBindingShape(lane.Reader, it->second, i))
                return radray::format("incompatible native shapes of '{}' in shader modules", name);
        }
        old.StageMask |= record.StageMask;
        record.StageMask = 0;
    }
    std::erase_if(resources, [](const auto& record) { return record.StageMask == 0; });
    return {};
}

}  // namespace

bool ReadDxcEnvelope(std::span<const byte> blob, WireMetadataEnvelope& output) noexcept {
    Lane lane{};
    if (!OpenLane(blob, lane)) return false;
    output = lane.Envelope;
    return true;
}

string ReadDxcArtifact(std::span<const byte> blob, ArtifactRecords records) {
    Lane lane{};
    if (!OpenLane(blob, lane)) return "invalid schema 12 metadata, toolchain, entry topology, or digest";
    records.Envelope = lane.Envelope;
    const auto& reader = lane.Reader;
    for (uint32_t i = 0; i < reader.Count<md::Entry>(); ++i) {
        if (!GetEntry(lane, i, records.Entries.emplace_back())) return "invalid shader entry";
    }
    for (uint32_t i = 0; i < reader.Count<md::Signature>(); ++i) {
        md::Signature sig;
        if (!reader.Get(i, sig)) return "invalid shader signature";
        if (sig.Direction != static_cast<uint32_t>(md::Direction::Input) ||
            sig.BuiltIn != md::NotApplicable ||
            records.Entries[sig.EntryIndex].Stage != static_cast<uint8_t>(ShaderStage::Vertex)) continue;
        if (sig.Location >= md::NotApplicable || sig.SemanticIndex >= md::NotApplicable || sig.BitWidth != 32)
            return "unsupported vertex input location, semantic index, or precision";
        records.VertexInputs.push_back({Absolute(lane, sig.Semantic), sig.SemanticIndex, sig.Location,
                                        sig.ScalarKind, sig.ComponentCount});
    }
    if (auto error = ProjectResources(lane, records); !error.empty()) return error;
    if (!ProjectTypes(lane, records)) return "unsupported or cyclic constant type layout";
    if (auto error = MergeStages(lane, records.Bindings); !error.empty()) return error;
    if (auto error = MergeStages(lane, records.RootConstants); !error.empty()) return error;
    if (records.RootConstants.size() > 1 && lane.Envelope.Target == static_cast<uint8_t>(ShaderTarget::SPIRV))
        return "multiple active Vulkan push blocks are unsupported";
    return {};
}

string ReadDxcLane(std::span<const byte> blob, std::span<const byte> bytecode,
                   const ContractHash& contract, ShaderContractOrigin origin, CompileTargetLane& lane) {
    Lane data{};
    if (!OpenLane(blob, data)) return "invalid schema 12 metadata, toolchain, entry topology, or digest";
    const auto& header = data.Envelope;
    const bool imported = (header.Flags & md::Imported) != 0;
    if (header.Target != static_cast<uint8_t>(lane.Target) || imported != (origin == ShaderContractOrigin::SpirvImport) ||
        header.Contract != contract) return "unexpected compiler target, contract, or import policy";
    if (!std::ranges::equal(bytecode, blob.subspan(header.Bytecode.Offset, header.Bytecode.Size)))
        return "compiler bytecode differs from metadata";
    lane.Stages.resize(data.Reader.Count<md::Module>());
    for (uint32_t i = 0; i < data.Reader.Count<md::Entry>(); ++i) {
        ShaderArtifactEntryRecord entry;
        auto module = GetEntry(data, i, entry);
        if (!module) return "invalid shader stage or module";
        const auto* name = reinterpret_cast<const char*>(blob.data() + entry.Name.Offset);
        const auto code = bytecode.subspan(entry.InterfaceOffset, entry.InterfaceSize);
        lane.Stages[*module] = {static_cast<ShaderStage>(entry.Stage), string{name, entry.Name.Size},
                                vector<byte>{code.begin(), code.end()}};
    }
    lane.Bytecode.assign(bytecode.begin(), bytecode.end());
    lane.Metadata.assign(blob.begin(), blob.end());
    lane.Envelope = header;
    return {};
}

}  // namespace radray::shader::detail
