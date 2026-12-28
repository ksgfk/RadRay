#include <radray/runtime/mapped_buffer_pages.h>

#include <algorithm>
#include <limits>

#include <radray/gpu/capabilities.h>
#include <radray/gpu/validation.h>
#include <radray/profiler.h>
#include <radray/runtime/gpu_resource.h>

namespace radray::detail {

MappedBufferPages::MappedBufferPages(gpu::Device& device, uint64_t pageSize, gpu::BufferUses usage, IdlePagePolicy idlePagePolicy) noexcept
    : _device(device),
      _maxBufferSize(device.GetCapability(gpu::capabilities::MaxBufferSize)),
      _pageSize(pageSize),
      _usage(usage),
      _idlePagePolicy(idlePagePolicy) {}

void MappedBufferPages::BeginFrame() noexcept {
    _deviceUploadExhausted = false;
    for (auto& page : _pages) {
        page.IdleFrames = (page.Cursor || page.IsBasePage) ? 0 : static_cast<uint8_t>(page.IdleFrames + 1);
        page.Cursor = page.DirtyBegin = page.DirtyEnd = 0;
        page.Reads = {};
    }
#ifdef RADRAY_ENABLE_PROFILER
    const auto oldSize = _pages.size();
#endif
    std::erase_if(_pages, [](const Page& page) { return page.IdleFrames >= 8; });
    RADRAY_PROFILE_COUNTER_ADD(_pageEvictions, oldSize - _pages.size());
    RADRAY_PROFILE_PLOT("RadRay.MappedBufferPages.Pages", static_cast<int64_t>(_pages.size()));
    RADRAY_PROFILE_PLOT("RadRay.MappedBufferPages.CapacityBytes", static_cast<int64_t>(GetCapacity()));
    RADRAY_PROFILE_PLOT("RadRay.MappedBufferPages.UsedBytes", static_cast<int64_t>(GetUsedBytes()));
    RADRAY_PROFILE_PLOT("RadRay.MappedBufferPages.PageCreates", static_cast<int64_t>(_pageCreates));
    RADRAY_PROFILE_PLOT("RadRay.MappedBufferPages.PageEvictions", static_cast<int64_t>(_pageEvictions));
    RADRAY_PROFILE_PLOT("RadRay.MappedBufferPages.Allocations", static_cast<int64_t>(_allocationCount));
}

void MappedBufferPages::Clear() noexcept {
    _pages.clear();
    RADRAY_PROFILE_PLOT("RadRay.MappedBufferPages.Pages", int64_t{0});
    RADRAY_PROFILE_PLOT("RadRay.MappedBufferPages.CapacityBytes", int64_t{0});
    RADRAY_PROFILE_PLOT("RadRay.MappedBufferPages.UsedBytes", int64_t{0});
}

std::optional<UploadAllocation> MappedBufferPages::AllocateInDomain(gpu::MemoryType memory, uint64_t size, uint64_t alignment,
                                                                    uint64_t reservedSize, gpu::BufferSyncState reads) {
    RADRAY_PROFILE_SCOPE_N("RadRay.MappedBufferPages.Allocate");
    if (!size) return UploadAllocation{};
    using enum gpu::AccessFlag;
    constexpr auto allowed = CopyRead | VertexRead | IndexRead | ConstantRead | ShaderRead | IndirectRead;
    if (!alignment || reservedSize < size || reservedSize > std::numeric_limits<size_t>::max() ||
        !reads.Access || (reads.Access & ~allowed) || !gpu::ValidBarrierScope(reads.Stages, reads.Access) ||
        !gpu::BufferAccessMatchesUsage(reads.Access, _usage)) return std::nullopt;
    const auto allocate = [&](Page& page) -> std::optional<UploadAllocation> {
        const auto padding = (alignment - page.Cursor % alignment) % alignment;
        const auto capacity = page.Capacity;
        if (padding > capacity - page.Cursor || reservedSize > capacity - page.Cursor - padding) return std::nullopt;
        const auto offset = page.Cursor + padding;
        if (!page.Cursor) page.DirtyBegin = offset;
        page.Cursor = offset + reservedSize;
        page.DirtyEnd = offset + size;
        page.Reads = gpu::MergeReadOnlyBufferSync(page.Reads, reads);
        return UploadAllocation{page.Buffer.get(), page.Data + offset, offset, size, reservedSize};
    };
    bool hasBasePage = false;
    for (auto& page : _pages) {
        if (page.Memory != memory) continue;
        if (auto result = allocate(page)) {
            RADRAY_PROFILE_COUNTER_INC(_allocationCount);
            RADRAY_PROFILE_PLOT("RadRay.MappedBufferPages.Allocations", static_cast<int64_t>(_allocationCount));
            RADRAY_PROFILE_PLOT("RadRay.MappedBufferPages.UsedBytes", static_cast<int64_t>(GetUsedBytes()));
            return result;
        }
        hasBasePage |= page.IsBasePage;
    }
    const auto maximum = _maxBufferSize;
    if (maximum && reservedSize > maximum) return std::nullopt;
    const auto standardCapacity = maximum ? std::min(_pageSize, maximum) : _pageSize;
    const auto capacity = std::max(standardCapacity, reservedSize);
    if (!capacity || capacity > std::numeric_limits<size_t>::max()) return std::nullopt;
    if (memory == gpu::MemoryType::DeviceUpload && (_deviceUploadExhausted || !CanAllocateDeviceUpload(_device, capacity))) {
        _deviceUploadExhausted = true;
        return std::nullopt;
    }
    auto buffer = _device.CreateBuffer({.Size = capacity, .Memory = memory, .Usage = _usage});
    if (!buffer) return std::nullopt;
    auto* data = static_cast<byte*>(buffer->GetMappedData().Get());
    if (!data) return std::nullopt;
    const bool isBasePage = _idlePagePolicy == IdlePagePolicy::KeepOneStandardPagePerMemoryType && !hasBasePage && capacity == standardCapacity;
    _pages.push_back({buffer.Release(), data, capacity, memory, isBasePage});
    RADRAY_PROFILE_COUNTER_INC(_pageCreates);
    auto result = allocate(_pages.back());
    if (result) RADRAY_PROFILE_COUNTER_INC(_allocationCount);
    RADRAY_PROFILE_PLOT("RadRay.MappedBufferPages.PageCreates", static_cast<int64_t>(_pageCreates));
    RADRAY_PROFILE_PLOT("RadRay.MappedBufferPages.Pages", static_cast<int64_t>(_pages.size()));
    RADRAY_PROFILE_PLOT("RadRay.MappedBufferPages.CapacityBytes", static_cast<int64_t>(GetCapacity()));
    RADRAY_PROFILE_PLOT("RadRay.MappedBufferPages.UsedBytes", static_cast<int64_t>(GetUsedBytes()));
    RADRAY_PROFILE_PLOT("RadRay.MappedBufferPages.Allocations", static_cast<int64_t>(_allocationCount));
    return result;
}

bool MappedBufferPages::Flush() noexcept {
    RADRAY_PROFILE_SCOPE_N("RadRay.MappedBufferPages.Flush");
    for (auto& page : _pages) {
        if (page.DirtyEnd > page.Capacity) return false;
        if (page.DirtyEnd > page.DirtyBegin && !page.Buffer->FlushMappedRange({page.DirtyBegin, page.DirtyEnd - page.DirtyBegin})) return false;
    }
    return true;
}

void MappedBufferPages::CommitSubmittedStates() noexcept {
    for (auto& page : _pages) {
        if (page.Cursor) page.SubmittedState = page.Reads;
    }
}

gpu::Device& MappedBufferPages::GetDevice() const noexcept { return _device; }

uint64_t MappedBufferPages::GetUsedBytes() const noexcept {
    uint64_t used = 0;
    for (const auto& page : _pages) used += page.Cursor;
    return used;
}

uint64_t MappedBufferPages::GetCapacity() const noexcept {
    uint64_t result = 0;
    for (const auto& page : _pages) result += page.Capacity;
    return result;
}

}  // namespace radray::detail
