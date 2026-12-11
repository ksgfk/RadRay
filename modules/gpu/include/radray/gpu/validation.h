#pragma once

#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>

#include <radray/types.h>
#include <radray/gpu/types.h>

namespace radray::gpu {

bool ValidBarrierScope(PipelineStages stages, AccessFlags access, PipelineStages queueStages = SupportedStages(QueueType::Direct)) noexcept;
bool BufferAccessMatchesUsage(AccessFlags access, BufferUses usage) noexcept;
// A native render pass may have changed the layout after the last access.
bool TextureSyncMatchesUsage(TextureSyncState state, TextureUses usage, bool source = false) noexcept;

// Attachment and resolve views must belong to the recording device.
std::optional<AttachmentSignature> ValidateRenderScope(const RenderPassBeginDescriptor& desc, Device& device) noexcept;
bool ValidateVertexInputState(const VertexInputState& state) noexcept;
std::pair<bool, std::string_view> ValidateTextureUploadRegion(const TextureDescriptor& destination, const TextureRegion2D& target);
std::pair<bool, std::string_view> ValidateBufferTextureCopyRegion(
    const BufferDescriptor& source, const TextureDescriptor& destination,
    const BufferTextureCopyRegion& r, const DeviceLimits& limits);
std::pair<bool, std::string_view> ValidateTextureReadbackRegion(const TextureDescriptor& source, const TextureRegion2D& region);
std::pair<bool, std::string_view> ValidateTextureReadbackRegion(
    const TextureDescriptor& source, const BufferDescriptor& destination,
    const TextureBufferCopyRegion& region, const DeviceLimits& limits);
// Backends validate any additional native usage before checking allocation limits.
bool AreTexturePropertiesCompatible(const TextureSupportQuery& query) noexcept;
// Checks the limits of a specific format/usage combination, including transient attachments.
std::pair<bool, string> ValidateTextureSupportLimits(const TextureDescriptor& desc, const TextureSupport& support);
std::pair<bool, string> ValidateTextureAllocation(
    const TextureDescriptor& desc, const GpuDeviceCapabilities& capabilities, const TextureSupport& support);
bool IsValidTextureSupportQuery(const TextureSupportQuery& query) noexcept;
bool BufferRangeFits(uint64_t bufferSize, BufferRange range) noexcept;
bool IsValidBufferDescriptor(const BufferDescriptor& desc, const DeviceLimits& limits) noexcept;
bool IsBufferMemoryUsageValid(const BufferDescriptor& desc) noexcept;

// Checks the RHI descriptor before querying ordinary or external image support.
std::pair<bool, string> ValidateTextureDescriptor(const TextureDescriptor& desc, const DeviceLimits& limits);
std::pair<bool, string> ValidateTextureDescriptor(
    const TextureDescriptor& desc, const GpuDeviceCapabilities& capabilities, const TextureSupport& support);
std::pair<bool, string> ValidateTextureDescriptor(const TextureDescriptor& desc, const Device& device);

}  // namespace radray::gpu
