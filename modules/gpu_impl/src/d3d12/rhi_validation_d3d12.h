#pragma once

#include <string_view>

#include <radray/gpu/types.h>

namespace radray::gpu::d3d12 {

class DeviceD3D12;
class BindingGroupLayoutD3D12;
class CmdListD3D12;

bool SupportsBarrier(const CmdListD3D12& command, const BarrierBufferDescriptor& barrier) noexcept;
bool SupportsBarrier(const CmdListD3D12& command, const BarrierTextureDescriptor& barrier) noexcept;
bool FitsVertexInputLimits(const VertexInputState& input) noexcept;
std::string_view TextureViewError(const DeviceD3D12& device, const TextureViewDescriptor& desc) noexcept;
bool SupportsTexelBuffer(const DeviceD3D12& device, TextureFormat format, BindingKind kind) noexcept;
bool CompatibleGroups(const BindingGroupLayoutD3D12& destination, const BindingGroupLayoutD3D12& source) noexcept;
bool ValidRootMappings(const PipelineLayoutDescriptor& layout);

}  // namespace radray::gpu::d3d12
