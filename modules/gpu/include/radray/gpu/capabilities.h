#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string_view>
#include <type_traits>

#include <radray/gpu/types.h>
#include <radray/types.h>

namespace radray::gpu {

namespace capabilities {

inline constexpr CapabilityKey<bool> LowLatency{"radray.gpu.cap.low_latency", false};

// --- Buffer / Texture / Copy / Host 尺寸与对齐 (14) ---
inline constexpr CapabilityKey<uint64_t> MaxBufferSize{"radray.gpu.cap.max_buffer_size", 0};
inline constexpr CapabilityKey<uint64_t> MaxUniformBufferRange{"radray.gpu.cap.max_uniform_buffer_range", 0};
inline constexpr CapabilityKey<uint64_t> MaxStorageBufferRange{"radray.gpu.cap.max_storage_buffer_range", 0};
inline constexpr CapabilityKey<uint64_t> BufferCopyOffsetAlignment{"radray.gpu.cap.buffer_copy_offset_alignment", 1};
inline constexpr CapabilityKey<uint64_t> TextureDataPlacementAlignment{"radray.gpu.cap.texture_data_placement_alignment", 1};
inline constexpr CapabilityKey<uint32_t> TextureDataPitchAlignment{"radray.gpu.cap.texture_data_pitch_alignment", 1};
inline constexpr CapabilityKey<uint64_t> CBufferOffsetAlignment{"radray.gpu.cap.cbuffer_offset_alignment", 1};
inline constexpr CapabilityKey<uint64_t> StorageBufferOffsetAlignment{"radray.gpu.cap.storage_buffer_offset_alignment", 1};
inline constexpr CapabilityKey<uint64_t> TexelBufferOffsetAlignment{"radray.gpu.cap.texel_buffer_offset_alignment", 1};
inline constexpr CapabilityKey<uint64_t> HostCoherentAtomSize{"radray.gpu.cap.host_coherent_atom_size", 1};
inline constexpr CapabilityKey<uint32_t> MaxTexture1DDimension{"radray.gpu.cap.max_texture_1d_dimension", 0};
inline constexpr CapabilityKey<uint32_t> MaxTexture2DDimension{"radray.gpu.cap.max_texture_2d_dimension", 0};
inline constexpr CapabilityKey<uint32_t> MaxTexture3DDimension{"radray.gpu.cap.max_texture_3d_dimension", 0};
inline constexpr CapabilityKey<uint32_t> MaxTextureArrayLayers{"radray.gpu.cap.max_texture_array_layers", 0};

// --- Binding & Sampler (11) ---
inline constexpr CapabilityKey<uint32_t> MaxPushConstantBytes{"radray.gpu.cap.max_push_constant_bytes", 0};
inline constexpr CapabilityKey<bool> DescriptorIndexing{"radray.gpu.cap.descriptor_indexing", false};
inline constexpr CapabilityKey<float> MaxSamplerAnisotropy{"radray.gpu.cap.max_sampler_anisotropy", 1.0f};
inline constexpr CapabilityKey<float> MinSamplerLodBias{"radray.gpu.cap.min_sampler_lod_bias", 0.0f};
inline constexpr CapabilityKey<float> MaxSamplerLodBias{"radray.gpu.cap.max_sampler_lod_bias", 0.0f};
inline constexpr CapabilityKey<bool> SamplerAnisotropy{"radray.gpu.cap.sampler_anisotropy", false};
inline constexpr CapabilityKey<bool> SamplerAnisotropyPointMip{"radray.gpu.cap.sampler_anisotropy_point_mip", false};
inline constexpr CapabilityKey<bool> SamplerMirrorClampToEdge{"radray.gpu.cap.sampler_mirror_clamp_to_edge", false};
inline constexpr CapabilityKey<bool> SamplerFilterMinmax{"radray.gpu.cap.sampler_filter_minmax", false};
inline constexpr CapabilityKey<bool> SamplerUnnormalizedCoordinates{"radray.gpu.cap.sampler_unnormalized_coordinates", false};
inline constexpr CapabilityKey<bool> SamplerIntegerBorderColor{"radray.gpu.cap.sampler_integer_border_color", false};

// --- Graphics, Raster & Resolve (8) ---
inline constexpr CapabilityKey<uint32_t> MaxColorAttachments{"radray.gpu.cap.max_color_attachments", 0};
inline constexpr CapabilityKey<uint32_t> MaxVertexInputBindings{"radray.gpu.cap.max_vertex_input_bindings", 0};
inline constexpr CapabilityKey<uint32_t> MaxMultiviewViewCount{"radray.gpu.cap.max_multiview_view_count", 0};
inline constexpr CapabilityKey<ResolveModes> DepthResolveModes{"radray.gpu.cap.depth_resolve_modes", {}};
inline constexpr CapabilityKey<ResolveModes> StencilResolveModes{"radray.gpu.cap.stencil_resolve_modes", {}};
inline constexpr CapabilityKey<bool> SampleRateShading{"radray.gpu.cap.sample_rate_shading", false};
inline constexpr CapabilityKey<bool> IsLayeredRenderingFromVertexShaderSupported{"radray.gpu.cap.layered_rendering_from_vertex_shader", false};
inline constexpr CapabilityKey<bool> NarrowQuadrilateralLines{"radray.gpu.cap.narrow_quadrilateral_lines", false};

// --- Shader & Subgroup (18) ---
inline constexpr CapabilityKey<uint32_t> MaxShaderModel{"radray.gpu.cap.max_shader_model", 0};
inline constexpr CapabilityKey<ShaderStages> UavWriteStages{"radray.gpu.cap.uav_write_stages", ShaderStage::UNKNOWN};
inline constexpr CapabilityKey<bool> ShaderDemoteToHelperInvocation{"radray.gpu.cap.shader_demote_to_helper_invocation", false};
inline constexpr CapabilityKey<bool> ShaderFloat16{"radray.gpu.cap.shader_float16", false};
inline constexpr CapabilityKey<bool> ShaderInt16{"radray.gpu.cap.shader_int16", false};
inline constexpr CapabilityKey<bool> ShaderInt8{"radray.gpu.cap.shader_int8", false};
inline constexpr CapabilityKey<bool> ShaderInt64{"radray.gpu.cap.shader_int64", false};
inline constexpr CapabilityKey<bool> StorageBuffer16BitAccess{"radray.gpu.cap.storage_buffer_16bit_access", false};
inline constexpr CapabilityKey<bool> StorageBuffer8BitAccess{"radray.gpu.cap.storage_buffer_8bit_access", false};
inline constexpr CapabilityKey<bool> ShaderBufferInt64Atomics{"radray.gpu.cap.shader_buffer_int64_atomics", false};
inline constexpr CapabilityKey<bool> ShaderSharedInt64Atomics{"radray.gpu.cap.shader_shared_int64_atomics", false};
inline constexpr CapabilityKey<uint32_t> MinWaveLaneCount{"radray.gpu.cap.min_wave_lane_count", 0};
inline constexpr CapabilityKey<uint32_t> MaxWaveLaneCount{"radray.gpu.cap.max_wave_lane_count", 0};
inline constexpr CapabilityKey<bool> SubgroupBasic{"radray.gpu.cap.subgroup_basic", false};
inline constexpr CapabilityKey<bool> SubgroupVote{"radray.gpu.cap.subgroup_vote", false};
inline constexpr CapabilityKey<bool> SubgroupArithmetic{"radray.gpu.cap.subgroup_arithmetic", false};
inline constexpr CapabilityKey<bool> SubgroupBallot{"radray.gpu.cap.subgroup_ballot", false};
inline constexpr CapabilityKey<bool> SubgroupShuffle{"radray.gpu.cap.subgroup_shuffle", false};

// --- Indirect, Barriers & Queries (8) ---
inline constexpr CapabilityKey<uint32_t> MaxDrawIndirectCount{"radray.gpu.cap.max_draw_indirect_count", 0};
inline constexpr CapabilityKey<bool> IndirectDraw{"radray.gpu.cap.indirect_draw", false};
inline constexpr CapabilityKey<bool> IndirectDrawCount{"radray.gpu.cap.indirect_draw_count", false};
inline constexpr CapabilityKey<bool> IndirectFirstInstance{"radray.gpu.cap.indirect_first_instance", false};
inline constexpr CapabilityKey<bool> IndirectDispatch{"radray.gpu.cap.indirect_dispatch", false};
inline constexpr CapabilityKey<bool> SubresourceBarriers{"radray.gpu.cap.subresource_barriers", false};
inline constexpr CapabilityKey<bool> IndependentDepthStencilTransitions{"radray.gpu.cap.independent_depth_stencil_transitions", false};
inline constexpr CapabilityKey<bool> TimestampQueries{"radray.gpu.cap.timestamp_queries", false};

}  // namespace capabilities

/// 字段级键值表（供后端对外响应 QueryCapability 及 FakeDevice 单测覆写单个字段使用）
class CapabilityTable {
public:
    CapabilityTable() noexcept;
    ~CapabilityTable() noexcept;
    CapabilityTable(const CapabilityTable&);
    CapabilityTable& operator=(const CapabilityTable&);
    CapabilityTable(CapabilityTable&&) noexcept;
    CapabilityTable& operator=(CapabilityTable&&) noexcept;

    void Set(std::string_view name, CapabilityValue value);

    template <typename T>
    void Set(CapabilityKey<T> key, std::type_identity_t<T> value) {
        Set(key.Name, CapabilityValue::From<T>(value));
    }

    [[nodiscard]] CapabilityValue Query(std::string_view name) const noexcept;

    template <typename T>
    [[nodiscard]] T Get(CapabilityKey<T> key) const noexcept {
        return Query(key.Name).template ValueOr<T>(key.DefaultValue);
    }

private:
    struct TransparentHash {
        using is_transparent = void;
        size_t operator()(std::string_view value) const noexcept;
    };
    unordered_map<string, CapabilityValue, TransparentHash, std::equal_to<>> _entries;
};

}  // namespace radray::gpu
