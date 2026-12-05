#include <radray/runtime/geometry_buffer_pool.h>

#include <radray/runtime/rdg.h>

#include <algorithm>
#include <limits>
#include <utility>

#include <radray/logger.h>
#include <radray/profiler.h>
#include <radray/runtime/mesh_draw_command.h>

namespace radray {
namespace {

struct GeometryPage {
    GeometryPage(IntrusivePtr<GpuBuffer> buffer, uint32_t capacity)
        : Buffer(std::move(buffer)), Allocator(capacity) {}
    IntrusivePtr<GpuBuffer> Buffer;
    BestFitAllocator Allocator;
    VertexInput Input;
};

struct GeometryPoolStorage {
    GeometryPoolStorage(gpu::Device& device, uint32_t stride, uint32_t capacity, uint32_t maximum,
                        gpu::BufferUses usage, GpuBufferMemory memory, std::string_view name)
        : Device(device), Stride(stride), PageCapacity(capacity), MaxPageCapacity(maximum ? maximum : capacity),
          Usage(usage), Memory(memory), Name(name) {}

    uint32_t TargetPageCapacity(uint32_t slot) const noexcept {
        if (PageCapacity == MaxPageCapacity) return PageCapacity;
        // Any nonzero uint32_t capacity reaches the limit within 32 doublings.
        if (slot >= 32) return MaxPageCapacity;
        return static_cast<uint32_t>(std::min<uint64_t>(uint64_t{PageCapacity} << slot, MaxPageCapacity));
    }
    ~GeometryPoolStorage() noexcept {
#if RADRAY_IS_DEBUG
        for (const auto& page : Pages) {
            if (page) RADRAY_ASSERT(page->Allocator.GetFreeCount() == page->Allocator.GetCapacity());
        }
        ValidateTotals();
        RADRAY_ASSERT(TotalFreeElements == TotalCapacityElements);
#endif
    }
#if RADRAY_IS_DEBUG
    void ValidateTotals() const noexcept {
        uint32_t pages = 0;
        uint64_t capacity = 0, free = 0;
        for (const auto& page : Pages) {
            if (!page) continue;
            ++pages;
            capacity += page->Allocator.GetCapacity();
            free += page->Allocator.GetFreeCount();
        }
        RADRAY_ASSERT(pages == CommittedPageCount && capacity == TotalCapacityElements && free == TotalFreeElements);
    }
#endif
    gpu::Device& Device;
    uint32_t Stride;
    uint32_t PageCapacity;
    uint32_t MaxPageCapacity;
    gpu::BufferUses Usage;
    GpuBufferMemory Memory;
    string Name;
    vector<unique_ptr<GeometryPage>> Pages;
    uint32_t CommittedPageCount{0};
    uint64_t TotalCapacityElements{0};
    uint64_t TotalFreeElements{0};
};

bool ValidAdditionalUsage(gpu::BufferUses usage, GpuBufferMemory memory) noexcept {
    constexpr auto kDeviceUsage = gpu::BufferUse::Common | gpu::BufferUse::CopySource | gpu::BufferUse::CopyDestination |
                                  gpu::BufferUse::Vertex | gpu::BufferUse::Index | gpu::BufferUse::CBuffer |
                                  gpu::BufferUse::Resource | gpu::BufferUse::UnorderedAccess | gpu::BufferUse::Indirect;
    if (memory != GpuBufferMemory::DeviceLocal && (usage & (gpu::BufferUse::CopyDestination | gpu::BufferUse::Common | gpu::BufferUse::UnorderedAccess))) return false;
    return !(usage & ~kDeviceUsage);
}

Nullable<unique_ptr<GeometryPage>> CreateCommittedPage(const GeometryPoolStorage& storage, uint32_t slot, uint32_t capacity, Nullable<const VertexInput*> input) {
    const uint64_t bytes = uint64_t{capacity} * storage.Stride;
    if (input && bytes > std::numeric_limits<uint32_t>::max()) return nullptr;
    auto buffer = GpuBuffer::Create(storage.Device, {.Size = bytes, .Usage = storage.Usage, .Memory = storage.Memory});
    if (!buffer) return nullptr;
    buffer->GetBuffer()->SetDebugName(radray::format("{}[{}]", storage.Name, slot));
    auto page = make_unique<GeometryPage>(buffer.Release(), capacity);
    if (input) {
        page->Input = *input;
        const auto vertex = std::find_if(input->Layouts.begin(), input->Layouts.end(), [](const auto& layout) { return layout.StepMode == gpu::VertexStepMode::Vertex; });
        page->Input.Streams = {{page->Buffer->GetBuffer(), 0, bytes, vertex->Binding}};
        if (!ValidateVertexInput(page->Input, true)) return nullptr;
    }
    return page;
}

uint64_t EffectiveBufferByteLimit(const GeometryPoolStorage& storage) noexcept {
    uint64_t byteLimit = storage.Device.GetCapabilities().Limits.MaxBufferSize;
    if (!byteLimit) byteLimit = std::numeric_limits<uint64_t>::max();
    return std::min<uint64_t>(byteLimit, std::numeric_limits<uint32_t>::max());
}

std::optional<VertexInput> BuildPageVertexInput(const VertexInput& base, gpu::Buffer* buffer, uint64_t bytes) {
    VertexInput resolved = base;
    const auto vertex = std::find_if(base.Layouts.begin(), base.Layouts.end(),
                                     [](const auto& layout) { return layout.StepMode == gpu::VertexStepMode::Vertex; });
    if (vertex == base.Layouts.end()) return std::nullopt;
    resolved.Streams = {{buffer, 0, bytes, vertex->Binding}};
    if (!ValidateVertexInput(resolved, true)) return std::nullopt;
    return resolved;
}

void RecordRelocation(
    std::optional<GeometryBufferRelocation>& relocation,
    IntrusivePtr<GpuBuffer> oldBuffer,
    const IntrusivePtr<GpuBuffer>& newBuffer,
    uint64_t copyBytes) noexcept {
    if (relocation && relocation->Destination == oldBuffer) {
        relocation->Destination = newBuffer;
    } else {
        relocation = GeometryBufferRelocation{std::move(oldBuffer), newBuffer, copyBytes};
    }
}

std::optional<BestFitAllocator::Allocation> TryPage(GeometryPoolStorage& storage, uint32_t id, uint32_t count) {
    if (!count || id >= storage.Pages.size() || !storage.Pages[id]) return std::nullopt;
    auto allocation = storage.Pages[id]->Allocator.Allocate(count);
    if (allocation) storage.TotalFreeElements -= count;
    return allocation;
}

std::optional<std::pair<uint32_t, BestFitAllocator::Allocation>> AllocateRange(GeometryPoolStorage& storage, uint32_t count, Nullable<const VertexInput*> input) {
    if (!count) return std::nullopt;
    size_t slot = storage.Pages.size();
    for (size_t i = 0; i < storage.Pages.size(); ++i) {
        const auto& page = storage.Pages[i];
        if (!page) {
            if (slot == storage.Pages.size()) slot = i;
            continue;
        }
        if (const auto allocation = page->Allocator.Allocate(count)) {
            RADRAY_ASSERT(storage.TotalFreeElements >= count);
            storage.TotalFreeElements -= count;
            return std::pair{static_cast<uint32_t>(i), *allocation};
        }
    }
    if (slot >= std::numeric_limits<uint32_t>::max()) return std::nullopt;
    const auto index = static_cast<uint32_t>(slot);
    const uint64_t byteLimit = EffectiveBufferByteLimit(storage);
    const auto capacity = static_cast<uint32_t>(std::min<uint64_t>(std::max(storage.TargetPageCapacity(index), count), byteLimit / storage.Stride));
    if (capacity < count) return std::nullopt;
    auto page = CreateCommittedPage(storage, index, capacity, input);
    if (!page) return std::nullopt;
    const auto allocation = page->Allocator.Allocate(count);
    RADRAY_ASSERT(allocation.has_value());
    if (slot == storage.Pages.size())
        storage.Pages.push_back(page.Release());
    else
        storage.Pages[slot] = page.Release();
    ++storage.CommittedPageCount;
    storage.TotalCapacityElements += capacity;
    storage.TotalFreeElements += capacity - count;
    return std::pair{index, *allocation};
}

std::optional<std::pair<uint32_t, BestFitAllocator::Allocation>> AllocateOrGrowSinglePageRange(
    GeometryPoolStorage& storage,
    uint32_t count,
    Nullable<const VertexInput*> input,
    std::optional<GeometryBufferRelocation>& relocation) {
    if (!count) return std::nullopt;
    if (storage.Pages.size() == 1 && storage.Pages[0]) {
        auto& page = *storage.Pages[0];
        if (const auto allocation = page.Allocator.Allocate(count)) {
            RADRAY_ASSERT(storage.TotalFreeElements >= count);
            storage.TotalFreeElements -= count;
            return std::pair{0u, *allocation};
        }
        if (storage.Usage.HasFlag(gpu::BufferUse::CopySource)) {
            const uint64_t byteLimit = EffectiveBufferByteLimit(storage);
            const auto maxCap = static_cast<uint32_t>(std::min<uint64_t>(storage.MaxPageCapacity, byteLimit / storage.Stride));
            const uint32_t oldCap = page.Allocator.GetCapacity();
            const uint32_t extent = page.Allocator.GetAllocatedExtent();
            const uint64_t minNeeded = uint64_t{extent} + count;
            if (minNeeded <= maxCap && oldCap < maxCap) {
                uint64_t target = std::max<uint64_t>(oldCap, 1);
                while (target < minNeeded && target < maxCap) {
                    target = std::min<uint64_t>(target * 2, maxCap);
                }
                const auto newCap = static_cast<uint32_t>(target);
                if (newCap > oldCap) {
                    const uint64_t bytes = uint64_t{newCap} * storage.Stride;
                    auto buffer = GpuBuffer::Create(storage.Device, {.Size = bytes, .Usage = storage.Usage, .Memory = storage.Memory});
                    if (buffer) {
                        std::optional<VertexInput> resolvedInput;
                        if (input) {
                            resolvedInput = BuildPageVertexInput(*input, buffer->GetBuffer(), bytes);
                            if (!resolvedInput) return AllocateRange(storage, count, input);
                        }
                        buffer->GetBuffer()->SetDebugName(radray::format("{}[0]", storage.Name));
                        const uint64_t copyBytes = uint64_t{extent} * storage.Stride;
                        auto oldBuffer = std::exchange(page.Buffer, buffer.Release());
                        if (resolvedInput) page.Input = std::move(*resolvedInput);
                        page.Allocator.Expand(newCap);
                        const uint64_t delta = newCap - oldCap;
                        storage.TotalCapacityElements += delta;
                        storage.TotalFreeElements += delta;
                        const auto allocation = page.Allocator.Allocate(count);
                        RADRAY_ASSERT(allocation.has_value());
                        storage.TotalFreeElements -= count;
                        RecordRelocation(relocation, std::move(oldBuffer), page.Buffer, copyBytes);
                        return std::pair{0u, *allocation};
                    }
                }
            }
        }
    }
    return AllocateRange(storage, count, input);
}

bool ShrinkSinglePageRange(
    GeometryPoolStorage& storage,
    Nullable<const VertexInput*> input,
    std::optional<GeometryBufferRelocation>& relocation) {
    if (storage.Pages.size() != 1 || !storage.Pages[0] || !storage.Usage.HasFlag(gpu::BufferUse::CopySource)) return false;
    auto& page = *storage.Pages[0];
    const uint32_t oldCap = page.Allocator.GetCapacity();
    const uint32_t extent = page.Allocator.GetAllocatedExtent();
    if (oldCap <= storage.PageCapacity || extent == 0 || extent > oldCap / 4) return false;
    uint64_t target = storage.PageCapacity;
    while (target < uint64_t{extent} * 2 && target < oldCap) target *= 2;
    if (target >= oldCap) return false;
    const auto newCap = static_cast<uint32_t>(target);
    const uint64_t bytes = uint64_t{newCap} * storage.Stride;
    auto buffer = GpuBuffer::Create(storage.Device, {.Size = bytes, .Usage = storage.Usage, .Memory = storage.Memory});
    if (!buffer) return false;
    std::optional<VertexInput> resolvedInput;
    if (input) {
        resolvedInput = BuildPageVertexInput(*input, buffer->GetBuffer(), bytes);
        if (!resolvedInput) return false;
    }
    if (!page.Allocator.Shrink(newCap)) return false;
    buffer->GetBuffer()->SetDebugName(radray::format("{}[0]", storage.Name));
    const uint64_t copyBytes = uint64_t{extent} * storage.Stride;
    auto oldBuffer = std::exchange(page.Buffer, buffer.Release());
    if (resolvedInput) page.Input = std::move(*resolvedInput);
    const uint64_t delta = oldCap - newCap;
    RADRAY_ASSERT(storage.TotalCapacityElements >= delta && storage.TotalFreeElements >= delta);
    storage.TotalCapacityElements -= delta;
    storage.TotalFreeElements -= delta;
    RecordRelocation(relocation, std::move(oldBuffer), page.Buffer, copyBytes);
    return true;
}

uint32_t TrimPages(GeometryPoolStorage& storage) noexcept {
    const auto before = storage.CommittedPageCount;
    for (auto& page : storage.Pages) {
        if (!page || page->Allocator.GetFreeCount() != page->Allocator.GetCapacity()) continue;
        const auto capacity = page->Allocator.GetCapacity();
        storage.TotalFreeElements -= capacity;
        storage.TotalCapacityElements -= capacity;
        --storage.CommittedPageCount;
        page.reset();
    }
    while (!storage.Pages.empty() && !storage.Pages.back()) storage.Pages.pop_back();
    return before - storage.CommittedPageCount;
}

uint64_t FreeBytes(const GeometryPoolStorage& storage) noexcept {
#if RADRAY_IS_DEBUG
    storage.ValidateTotals();
#endif
    return storage.TotalFreeElements * storage.Stride;
}

void AddReadAccess(const GeometryPoolStorage& storage, RDGBuilder& graph, RDGRasterPassBuilder& pass, gpu::BufferStates state) {
    for (const auto& page : storage.Pages) {
        if (!page) continue;
        pass.ReadBuffer(ImportPersistentOwned(graph, page->Buffer), state);
    }
}

}  // namespace

class VertexBufferPool::Impl : public GeometryPoolStorage {
public:
    Impl(gpu::Device& device, const VertexBufferPoolDescriptor& desc)
        : GeometryPoolStorage(device, desc.VertexStride, desc.PageVertexCapacity, desc.MaxPageVertexCapacity,
                              gpu::BufferUse::Vertex | desc.AdditionalUsage, desc.Memory, desc.DebugNamePrefix),
          Input{{desc.Layouts.begin(), desc.Layouts.end()}, {desc.Attributes.begin(), desc.Attributes.end()}, {}} {}
    VertexInput Input;
};

class IndexBufferPool::Impl : public GeometryPoolStorage {
public:
    Impl(gpu::Device& device, const IndexBufferPoolDescriptor& desc)
        : GeometryPoolStorage(device, desc.IndexStride, desc.PageIndexCapacity, desc.MaxPageIndexCapacity,
                              gpu::BufferUse::Index | desc.AdditionalUsage, desc.Memory, desc.DebugNamePrefix) {}
};

Nullable<unique_ptr<VertexBufferPool>> VertexBufferPool::Create(gpu::Device& device, const VertexBufferPoolDescriptor& desc) {
    if (desc.MaxPageVertexCapacity && desc.MaxPageVertexCapacity < desc.PageVertexCapacity) {
        RADRAY_ERR_LOG("VertexBufferPool: MaxPageVertexCapacity is smaller than PageVertexCapacity");
        return nullptr;
    }
    uint32_t vertices = 0, instances = 0;
    if (!desc.VertexStride || !desc.PageVertexCapacity || uint64_t{desc.VertexStride} * desc.PageVertexCapacity > std::numeric_limits<uint32_t>::max() || !ValidAdditionalUsage(desc.AdditionalUsage, desc.Memory)) return nullptr;
    for (const auto& layout : desc.Layouts) {
        if (layout.StepMode == gpu::VertexStepMode::Vertex) {
            if (layout.Binding != desc.VertexStreamBinding || layout.ArrayStride != desc.VertexStride) return nullptr;
            ++vertices;
        } else if (layout.StepMode == gpu::VertexStepMode::Instance) {
            ++instances;
        } else {
            return nullptr;
        }
    }
    if (vertices != 1 || instances > 1) return nullptr;
    auto impl = make_unique<Impl>(device, desc);
    if (!ValidateVertexInputLayout(impl->Input)) return nullptr;
    return unique_ptr<VertexBufferPool>{new VertexBufferPool{std::move(impl)}};
}

VertexBufferPool::VertexBufferPool(unique_ptr<Impl> impl) noexcept : _impl(std::move(impl)) {}
VertexBufferPool::~VertexBufferPool() noexcept = default;

std::optional<VertexBufferSubAllocation> VertexBufferPool::Allocate(uint32_t vertexCount) {
    RADRAY_PROFILE_SCOPE_N("RadRay.VertexBufferPool.Allocate");
    const auto range = AllocateRange(*_impl, vertexCount, &_impl->Input);
    if (!range) return std::nullopt;
    return VertexBufferSubAllocation{*this, range->first, range->second};
}

std::optional<VertexBufferSubAllocation> VertexBufferPool::TryAllocateInPage(uint32_t page, uint32_t count) {
    const auto allocation = TryPage(*_impl, page, count);
    if (!allocation) return std::nullopt;
    return VertexBufferSubAllocation{*this, page, *allocation};
}

std::optional<VertexBufferSubAllocation> VertexBufferPool::AllocateOrGrowSinglePage(
    uint32_t vertexCount,
    std::optional<GeometryBufferRelocation>& relocation) {
    RADRAY_PROFILE_SCOPE_N("RadRay.VertexBufferPool.Allocate");
    const auto range = AllocateOrGrowSinglePageRange(*_impl, vertexCount, &_impl->Input, relocation);
    if (!range) return std::nullopt;
    return VertexBufferSubAllocation{*this, range->first, range->second};
}

bool VertexBufferPool::TryShrinkSinglePage(std::optional<GeometryBufferRelocation>& relocation) {
    RADRAY_PROFILE_SCOPE_N("RadRay.VertexBufferPool.Shrink");
    return ShrinkSinglePageRange(*_impl, &_impl->Input, relocation);
}

uint32_t VertexBufferPool::GetPageSlots() const noexcept { return static_cast<uint32_t>(_impl->Pages.size()); }
uint32_t VertexBufferPool::GetPageCapacityVertices(uint32_t page) const noexcept {
    return page < _impl->Pages.size() && _impl->Pages[page] ? _impl->Pages[page]->Allocator.GetCapacity() : 0;
}
uint32_t VertexBufferPool::GetPageUsedVertices(uint32_t page) const noexcept {
    return page < _impl->Pages.size() && _impl->Pages[page] ? GetPageCapacityVertices(page) - _impl->Pages[page]->Allocator.GetFreeCount() : 0;
}
uint32_t VertexBufferPool::GetPageCount() const noexcept { return _impl->CommittedPageCount; }
uint64_t VertexBufferPool::GetCapacityBytes() const noexcept { return _impl->TotalCapacityElements * _impl->Stride; }
uint64_t VertexBufferPool::GetAllocatedBytes() const noexcept { return (_impl->TotalCapacityElements - _impl->TotalFreeElements) * _impl->Stride; }
uint32_t VertexBufferPool::TrimEmptyPages() noexcept { return TrimPages(*_impl); }
uint64_t VertexBufferPool::GetFreeBytes() const noexcept { return FreeBytes(*_impl); }
void VertexBufferPool::AddPassReadAccess(RDGBuilder& graph, RDGRasterPassBuilder& pass, gpu::BufferStates state) const { AddReadAccess(*_impl, graph, pass, state); }

Nullable<unique_ptr<IndexBufferPool>> IndexBufferPool::Create(gpu::Device& device, const IndexBufferPoolDescriptor& desc) {
    if (desc.MaxPageIndexCapacity && desc.MaxPageIndexCapacity < desc.PageIndexCapacity) {
        RADRAY_ERR_LOG("IndexBufferPool: MaxPageIndexCapacity is smaller than PageIndexCapacity");
        return nullptr;
    }
    if ((desc.IndexStride != 2 && desc.IndexStride != 4) || !desc.PageIndexCapacity || !ValidAdditionalUsage(desc.AdditionalUsage, desc.Memory)) return nullptr;
    return unique_ptr<IndexBufferPool>{new IndexBufferPool{make_unique<Impl>(device, desc)}};
}

IndexBufferPool::IndexBufferPool(unique_ptr<Impl> impl) noexcept : _impl(std::move(impl)) {}
IndexBufferPool::~IndexBufferPool() noexcept = default;

std::optional<IndexBufferSubAllocation> IndexBufferPool::Allocate(uint32_t indexCount) {
    RADRAY_PROFILE_SCOPE_N("RadRay.IndexBufferPool.Allocate");
    const auto range = AllocateRange(*_impl, indexCount, nullptr);
    if (!range) return std::nullopt;
    return IndexBufferSubAllocation{*this, range->first, range->second};
}

std::optional<IndexBufferSubAllocation> IndexBufferPool::TryAllocateInPage(uint32_t page, uint32_t count) {
    const auto allocation = TryPage(*_impl, page, count);
    if (!allocation) return std::nullopt;
    return IndexBufferSubAllocation{*this, page, *allocation};
}

std::optional<IndexBufferSubAllocation> IndexBufferPool::AllocateOrGrowSinglePage(
    uint32_t indexCount,
    std::optional<GeometryBufferRelocation>& relocation) {
    RADRAY_PROFILE_SCOPE_N("RadRay.IndexBufferPool.Allocate");
    const auto range = AllocateOrGrowSinglePageRange(*_impl, indexCount, nullptr, relocation);
    if (!range) return std::nullopt;
    return IndexBufferSubAllocation{*this, range->first, range->second};
}

bool IndexBufferPool::TryShrinkSinglePage(std::optional<GeometryBufferRelocation>& relocation) {
    RADRAY_PROFILE_SCOPE_N("RadRay.IndexBufferPool.Shrink");
    return ShrinkSinglePageRange(*_impl, nullptr, relocation);
}

uint32_t IndexBufferPool::GetPageCount() const noexcept { return _impl->CommittedPageCount; }
uint64_t IndexBufferPool::GetCapacityBytes() const noexcept { return _impl->TotalCapacityElements * _impl->Stride; }
uint64_t IndexBufferPool::GetAllocatedBytes() const noexcept { return (_impl->TotalCapacityElements - _impl->TotalFreeElements) * _impl->Stride; }
uint32_t IndexBufferPool::TrimEmptyPages() noexcept { return TrimPages(*_impl); }
uint64_t IndexBufferPool::GetFreeBytes() const noexcept { return FreeBytes(*_impl); }
void IndexBufferPool::AddPassReadAccess(RDGBuilder& graph, RDGRasterPassBuilder& pass, gpu::BufferStates state) const { AddReadAccess(*_impl, graph, pass, state); }

VertexBufferSubAllocation::VertexBufferSubAllocation(VertexBufferPool& pool, uint32_t page, BestFitAllocator::Allocation allocation) noexcept
    : _pool(&pool), _page(page), _allocation(allocation) {}
VertexBufferSubAllocation::~VertexBufferSubAllocation() noexcept { Reset(); }
VertexBufferSubAllocation::VertexBufferSubAllocation(VertexBufferSubAllocation&& other) noexcept
    : _pool(std::exchange(other._pool, nullptr)), _page(other._page), _allocation(other._allocation) {}
VertexBufferSubAllocation& VertexBufferSubAllocation::operator=(VertexBufferSubAllocation&& other) noexcept {
    if (this != &other) {
        Reset();
        _pool = std::exchange(other._pool, nullptr);
        _page = other._page;
        _allocation = other._allocation;
    }
    return *this;
}
void VertexBufferSubAllocation::Reset() noexcept {
    if (_pool) {
        _pool->_impl->Pages[_page]->Allocator.Destroy(_allocation);
        _pool->_impl->TotalFreeElements += _allocation.Count;
    }
    _pool = nullptr;
    _page = 0;
    _allocation = {};
}
uint32_t VertexBufferSubAllocation::GetPageIndex() const noexcept { return _pool ? _page : 0u; }
VertexBufferSubAllocation::operator bool() const noexcept { return bool{_pool}; }
const VertexInput& VertexBufferSubAllocation::GetVertexInput() const noexcept { return _pool->_impl->Pages[_page]->Input; }
gpu::Buffer* VertexBufferSubAllocation::GetBuffer() const noexcept { return _pool->_impl->Pages[_page]->Buffer->GetBuffer(); }
IntrusivePtr<GpuBuffer> VertexBufferSubAllocation::GetGpuBuffer() const noexcept { return _pool->_impl->Pages[_page]->Buffer; }
uint32_t VertexBufferSubAllocation::GetVertexStride() const noexcept { return _pool->_impl->Stride; }
uint32_t VertexBufferSubAllocation::GetFirstVertex() const noexcept { return _allocation.Offset; }
uint32_t VertexBufferSubAllocation::GetVertexCount() const noexcept { return _allocation.Count; }
uint64_t VertexBufferSubAllocation::GetByteOffset() const noexcept { return uint64_t{_allocation.Offset} * GetVertexStride(); }
uint64_t VertexBufferSubAllocation::GetByteSize() const noexcept { return uint64_t{_allocation.Count} * GetVertexStride(); }

IndexBufferSubAllocation::IndexBufferSubAllocation(IndexBufferPool& pool, uint32_t page, BestFitAllocator::Allocation allocation) noexcept
    : _pool(&pool), _page(page), _allocation(allocation) {}
IndexBufferSubAllocation::~IndexBufferSubAllocation() noexcept { Reset(); }
IndexBufferSubAllocation::IndexBufferSubAllocation(IndexBufferSubAllocation&& other) noexcept
    : _pool(std::exchange(other._pool, nullptr)), _page(other._page), _allocation(other._allocation) {}
IndexBufferSubAllocation& IndexBufferSubAllocation::operator=(IndexBufferSubAllocation&& other) noexcept {
    if (this != &other) {
        Reset();
        _pool = std::exchange(other._pool, nullptr);
        _page = other._page;
        _allocation = other._allocation;
    }
    return *this;
}
void IndexBufferSubAllocation::Reset() noexcept {
    if (_pool) {
        _pool->_impl->Pages[_page]->Allocator.Destroy(_allocation);
        _pool->_impl->TotalFreeElements += _allocation.Count;
    }
    _pool = nullptr;
    _page = 0;
    _allocation = {};
}
uint32_t IndexBufferSubAllocation::GetPageIndex() const noexcept { return _pool ? _page : 0u; }
IndexBufferSubAllocation::operator bool() const noexcept { return bool{_pool}; }
gpu::Buffer* IndexBufferSubAllocation::GetBuffer() const noexcept { return _pool->_impl->Pages[_page]->Buffer->GetBuffer(); }
IntrusivePtr<GpuBuffer> IndexBufferSubAllocation::GetGpuBuffer() const noexcept { return _pool->_impl->Pages[_page]->Buffer; }
uint32_t IndexBufferSubAllocation::GetIndexStride() const noexcept { return _pool->_impl->Stride; }
uint32_t IndexBufferSubAllocation::GetFirstIndex() const noexcept { return _allocation.Offset; }
uint32_t IndexBufferSubAllocation::GetIndexCount() const noexcept { return _allocation.Count; }
uint64_t IndexBufferSubAllocation::GetByteOffset() const noexcept { return uint64_t{_allocation.Offset} * GetIndexStride(); }
uint64_t IndexBufferSubAllocation::GetByteSize() const noexcept { return uint64_t{_allocation.Count} * GetIndexStride(); }
gpu::IndexBufferView IndexBufferSubAllocation::GetIndexBufferView() const noexcept { return {GetBuffer(), 0, GetIndexStride()}; }

}  // namespace radray
