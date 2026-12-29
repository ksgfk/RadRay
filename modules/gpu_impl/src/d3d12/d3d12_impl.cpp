#include <radray/gpu_impl/backend/d3d12_impl.h>
#include <radray/gpu_impl/backend/d3d12_helper.h>

#include <radray/platform.h>
#include <radray/utility.h>
#include <radray/gpu_impl/factory.h>
#include <radray/gpu/capabilities.h>
#include <radray/gpu/tiled_pass.h>
#include <radray/gpu/types.h>
#include <radray/gpu/validation.h>

#include <radray/logger.h>
#include "external_resource_d3d12.h"
#include <radray/gpu/low_latency.h>
#ifdef RADRAY_ENABLE_NVAPI
#include "low_latency_d3d12.h"
#endif
#include <radray/gpu_impl/backend/swap_chain_d3d12.h>
#include <radray/profiler.h>
#include "d3d12_diagnostics.h"

#include <bit>
#include <chrono>
#include <cstring>
#include <algorithm>
#include <limits>
#include <directx/d3dx12_pipeline_state_stream.h>
#include <dxgidebug.h>

#include <radray/basic_math.h>
#include <radray/memory.h>
#include <radray/scope_guard.h>
#include <radray/text_encoding.h>
#ifdef RADRAY_ENABLE_PROFILER
#include <tracy/TracyD3D12.hpp>
#endif

// 章节索引。跳转: Grep "^// ==" 本文件。
//
//   == 命令签名与验证消息 ==
//   == 适配器枚举与选择 ==
//   == 描述符堆 ==
//   == 描述符分配器 ==
//   == DXGIFactory 与 DeviceD3D12 生命周期 ==
//   == CreateDevice ==
//   == Device: queue / cmdbuffer / fence / query / swapchain / buffer ==
//   == Device: texture 与 texture view ==
//   == Device: render pass / framebuffer / shader ==
//   == 根签名映射与构建 ==
//   == Device: pipeline layout 与 parameter set ==
//   == parameter 描述符写入 ==
//   == Device: PSO / sampler / fence ==
//   == CmdQueue / Fence / CmdList 与 barrier ==
//   == CmdList: 拷贝与 query ==
//   == 编码器与 SwapChain ==
//   == 各对象类实现 ==

namespace radray::gpu::d3d12 {

namespace {

void* AllocateMemory(size_t size, size_t alignment, void*) noexcept {
    return AlignedAlloc(alignment, size);
}

void FreeMemory(void* ptr, void*) noexcept {
    AlignedFree(ptr);
}

D3D12MA::ALLOCATION_CALLBACKS MakeAllocationCallbacks() noexcept {
    return {AllocateMemory, FreeMemory, nullptr};
}

}  // namespace

bool DeviceD3D12::IsDeviceLost() const noexcept {
    return DeviceLost.load();
}

bool DeviceD3D12::MarkDeviceLost(HRESULT result, std::string_view operation) noexcept {
    if (IsDeviceLost()) return true;
    if (SUCCEEDED(result)) return false;
    const HRESULT reason = Device->GetDeviceRemovedReason();
    if (reason == S_OK && result != DXGI_ERROR_DEVICE_REMOVED && result != DXGI_ERROR_DEVICE_RESET &&
        result != DXGI_ERROR_DEVICE_HUNG && result != DXGI_ERROR_DRIVER_INTERNAL_ERROR) return false;
    if (!DeviceLost.exchange(true)) {
        detail::FlushDiagnostics(Diagnostics);
        ComPtr<ID3D12DeviceRemovedExtendedData> dred;
        D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT breadcrumbs{};
        D3D12_DRED_PAGE_FAULT_OUTPUT fault{};
        if (SUCCEEDED(Device.As(&dred))) {
            dred->GetAutoBreadcrumbsOutput(&breadcrumbs);
            dred->GetPageFaultAllocationOutput(&fault);
        }
        const auto* node = breadcrumbs.pHeadAutoBreadcrumbNode;
        RADRAY_ERR_LOG("{}: device lost, HRESULT {:#x}, removal reason {:#x}, DRED page fault {:#x}, last breadcrumb {}/{}",
                       operation, static_cast<uint32_t>(result), static_cast<uint32_t>(reason), fault.PageFaultVA,
                       node && node->pLastBreadcrumbValue ? *node->pLastBreadcrumbValue : 0u, node ? node->BreadcrumbCount : 0u);
    }
    return true;
}

static bool _CheckD3D12Result(DeviceD3D12* device, HRESULT hr, std::string_view operation) noexcept {
    if (SUCCEEDED(hr)) return true;
    if (device->MarkDeviceLost(hr, operation)) return false;
    detail::FlushDiagnostics(device->Diagnostics);
    RADRAY_ABORT("{} failed: {} {:#x}", operation, GetErrorName(hr), static_cast<uint32_t>(hr));
}

// == 命令签名与验证消息 ==

static ComPtr<ID3D12CommandSignature> _CreateIndirectCommandSignature(
    ID3D12Device* device,
    D3D12_INDIRECT_ARGUMENT_TYPE type,
    uint32_t byteStride) noexcept {
    D3D12_INDIRECT_ARGUMENT_DESC argument{};
    argument.Type = type;
    D3D12_COMMAND_SIGNATURE_DESC desc{};
    desc.ByteStride = byteStride;
    desc.NumArgumentDescs = 1;
    desc.pArgumentDescs = &argument;
    ComPtr<ID3D12CommandSignature> result;
    if (HRESULT hr = device->CreateCommandSignature(&desc, nullptr, IID_PPV_ARGS(result.GetAddressOf()));
        FAILED(hr)) {
        RADRAY_ERR_LOG("ID3D12Device::CreateCommandSignature failed: {} {}", GetErrorName(hr), hr);
        return nullptr;
    }
    return result;
}

// == 适配器枚举与选择 ==

struct AdapterInfoD3D12 {
    ComPtr<IDXGIAdapter1> Adapter;
    DXGI_ADAPTER_DESC1 Desc;
    DXGIAdapterInfo PublicInfo;
};

static string _GetAdapterName(const DXGI_ADAPTER_DESC1& desc) {
    wstring name{desc.Description};
    return ToMultiByte(name).value_or("???");
}

static bool _IsD3D12Supported(IDXGIAdapter1* adapter) noexcept {
    return SUCCEEDED(::D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, _uuidof(ID3D12Device), nullptr));
}

static DXGIAdapterInfo _MakeAdapterInfo(const DXGI_ADAPTER_DESC1& desc, uint32_t index, bool isD3D12Supported) {
    DXGIAdapterInfo info{};
    info.Index = index;
    info.Name = _GetAdapterName(desc);
    info.Type = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0 ? PhysicalDeviceType::Cpu : PhysicalDeviceType::Other;
    info.VendorId = desc.VendorId;
    info.DeviceId = desc.DeviceId;
    info.DedicatedVideoMemoryBytes = desc.DedicatedVideoMemory;
    info.DedicatedSystemMemoryBytes = desc.DedicatedSystemMemory;
    info.SharedSystemMemoryBytes = desc.SharedSystemMemory;
    info.IsSoftware = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
    info.IsD3D12Supported = isD3D12Supported;
    return info;
}

static vector<AdapterInfoD3D12> _EnumerateAdapterInfos(IDXGIFactory4* factory, bool logAdapters) noexcept {
    vector<AdapterInfoD3D12> result;
    if (factory == nullptr) {
        RADRAY_ERR_LOG("DXGIFactory is null");
        return result;
    }

    for (uint32_t index = 0;; ++index) {
        ComPtr<IDXGIAdapter1> adapter;
        HRESULT hr = factory->EnumAdapters1(index, adapter.GetAddressOf());
        if (hr == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        if (FAILED(hr)) {
            RADRAY_ERR_LOG("IDXGIFactory4::EnumAdapters1 failed: index={} {} {}", index, GetErrorName(hr), hr);
            break;
        }

        DXGI_ADAPTER_DESC1 desc{};
        if (HRESULT descHr = adapter->GetDesc1(&desc); FAILED(descHr)) {
            RADRAY_WARN_LOG("IDXGIAdapter1::GetDesc1 failed: index={} {} {}", index, GetErrorName(descHr), descHr);
            continue;
        }

        const bool d3d12Supported = _IsD3D12Supported(adapter.Get());
        auto publicInfo = _MakeAdapterInfo(desc, index, d3d12Supported);
        if (logAdapters && !publicInfo.IsSoftware) {
            RADRAY_INFO_LOG("d3d12 find adapter: {}", publicInfo.Name);
        }
        result.emplace_back(AdapterInfoD3D12{std::move(adapter), desc, std::move(publicInfo)});
    }
    return result;
}

static std::optional<uint32_t> _FindAdapterIndexByLuid(std::span<const AdapterInfoD3D12> adapters, LUID luid) noexcept {
    for (const auto& adapter : adapters) {
        if (adapter.Desc.AdapterLuid.HighPart == luid.HighPart && adapter.Desc.AdapterLuid.LowPart == luid.LowPart) {
            return adapter.PublicInfo.Index;
        }
    }
    return std::nullopt;
}

static std::optional<uint32_t> _SelectHighPerformanceAdapterIndex(IDXGIFactory4* factory, std::span<const AdapterInfoD3D12> adapters) noexcept {
    if (adapters.empty()) {
        return std::nullopt;
    }

    ComPtr<IDXGIFactory6> factory6;
    if (SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(factory6.GetAddressOf())))) {
        ComPtr<IDXGIAdapter1> adapter;
        for (uint32_t adapterIndex = 0;; ++adapterIndex) {
            if (FAILED(factory6->EnumAdapterByGpuPreference(adapterIndex, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(adapter.ReleaseAndGetAddressOf())))) break;
            DXGI_ADAPTER_DESC1 desc{};
            if (FAILED(adapter->GetDesc1(&desc))) {
                continue;
            }
            if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0 || !_IsD3D12Supported(adapter.Get())) {
                continue;
            }
            auto index = _FindAdapterIndexByLuid(adapters, desc.AdapterLuid);
            if (index.has_value()) {
                return index.value();
            }
        }
    }

    for (const auto& adapter : adapters) {
        if (!adapter.PublicInfo.IsSoftware && adapter.PublicInfo.IsD3D12Supported) {
            return adapter.PublicInfo.Index;
        }
    }
    return std::nullopt;
}

// == 描述符堆 ==

DescriptorHeap::DescriptorHeap(
    DeviceD3D12* device,
    D3D12_DESCRIPTOR_HEAP_DESC desc) noexcept
    : _device(device->Device.Get()) {
    if (HRESULT hr = _device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(_heap.GetAddressOf()));
        FAILED(hr)) {
        detail::FlushDiagnostics(device->Diagnostics);
        RADRAY_ABORT("ID3D12Device::CreateDescriptorHeap failed: {} {}", GetErrorName(hr), hr);
    }
    _desc = _heap->GetDesc();
    _cpuStart = _heap->GetCPUDescriptorHandleForHeapStart();
    _gpuStart = IsShaderVisible() ? _heap->GetGPUDescriptorHandleForHeapStart() : D3D12_GPU_DESCRIPTOR_HANDLE{0};
    _incrementSize = _device->GetDescriptorHandleIncrementSize(_desc.Type);
    RADRAY_DEBUG_LOG(
        "create DescriptorHeap. Type={}, IsShaderVisible={}, IncrementSize={}, Length={}, all={}(bytes)",
        _desc.Type,
        IsShaderVisible(),
        _incrementSize,
        _desc.NumDescriptors,
        UINT64(_desc.NumDescriptors) * _incrementSize);
}

ID3D12DescriptorHeap* DescriptorHeap::Get() const noexcept {
    return _heap.Get();
}

D3D12_DESCRIPTOR_HEAP_TYPE DescriptorHeap::GetHeapType() const noexcept {
    return _desc.Type;
}

UINT DescriptorHeap::GetLength() const noexcept {
    return _desc.NumDescriptors;
}

bool DescriptorHeap::IsShaderVisible() const noexcept {
    return (_desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) == D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
}

D3D12_GPU_DESCRIPTOR_HANDLE DescriptorHeap::HandleGpu(UINT index) const noexcept {
    return {_gpuStart.ptr + UINT64(index) * UINT64(_incrementSize)};
}

D3D12_CPU_DESCRIPTOR_HANDLE DescriptorHeap::HandleCpu(UINT index) const noexcept {
    return {_cpuStart.ptr + UINT64(index) * UINT64(_incrementSize)};
}

void DescriptorHeap::Create(ID3D12Resource* resource, const D3D12_UNORDERED_ACCESS_VIEW_DESC& desc, UINT index) noexcept {
    _device->CreateUnorderedAccessView(resource, nullptr, &desc, HandleCpu(index));
}

void DescriptorHeap::Create(ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC& desc, UINT index) noexcept {
    _device->CreateShaderResourceView(resource, &desc, HandleCpu(index));
}

void DescriptorHeap::Create(const D3D12_CONSTANT_BUFFER_VIEW_DESC& desc, UINT index) noexcept {
    _device->CreateConstantBufferView(&desc, HandleCpu(index));
}

void DescriptorHeap::Create(ID3D12Resource* resource, const D3D12_RENDER_TARGET_VIEW_DESC& desc, UINT index) noexcept {
    _device->CreateRenderTargetView(resource, &desc, HandleCpu(index));
}

void DescriptorHeap::Create(ID3D12Resource* resource, const D3D12_DEPTH_STENCIL_VIEW_DESC& desc, UINT index) noexcept {
    _device->CreateDepthStencilView(resource, &desc, HandleCpu(index));
}

void DescriptorHeap::Create(const D3D12_SAMPLER_DESC& desc, UINT index) noexcept {
    _device->CreateSampler(&desc, HandleCpu(index));
}

void DescriptorHeap::CopyTo(UINT start, UINT count, DescriptorHeap* dst, UINT dstStart) noexcept {
    _device->CopyDescriptorsSimple(
        count,
        dst->HandleCpu(dstStart),
        HandleCpu(start),
        _desc.Type);
}

D3D12_GPU_DESCRIPTOR_HANDLE DescriptorHeapView::HandleGpu() const noexcept {
    return Heap->HandleGpu(Start);
}

D3D12_CPU_DESCRIPTOR_HANDLE DescriptorHeapView::HandleCpu() const noexcept {
    return Heap->HandleCpu(Start);
}

bool DescriptorHeapView::IsValid() const noexcept {
    return Heap != nullptr;
}

// == 描述符分配器 ==

CpuDescriptorAllocator::CpuDescriptorAllocator(
    DeviceD3D12* device,
    D3D12_DESCRIPTOR_HEAP_TYPE type,
    UINT basicSize,
    UINT keepFreePages) noexcept
    : _device(device),
      _type(type),
      _basicSize(basicSize),
      _freePageKeepCount(keepFreePages) {}

CpuDescriptorAllocator::Page::Page(
    unique_ptr<DescriptorHeap> heap,
    ComPtr<D3D12MA::VirtualBlock> allocator,
    size_t capacity) noexcept
    : Heap(std::move(heap)),
      Allocator(std::move(allocator)),
      Capacity(capacity) {}

std::optional<CpuDescriptorAllocator::Allocation> CpuDescriptorAllocator::Allocate(UINT count) noexcept {
    std::lock_guard lock{_mutex};
    if (count == 0) {
        return std::nullopt;
    }
    const size_t request = static_cast<size_t>(count);
    D3D12MA::VIRTUAL_ALLOCATION_DESC allocDesc{};
    allocDesc.Size = static_cast<UINT64>(request);
    allocDesc.Alignment = 1;
    if (!_pages.empty()) {
        const size_t n = _pages.size();
        const size_t start = (_hint < n) ? _hint : 0;
        for (size_t step = 0; step < n; step++) {
            const size_t pageIndex = (start + step) % n;
            Page& page = *_pages[pageIndex];
            if (page.Capacity - page.Used < request) {
                continue;
            }
            D3D12MA::VirtualAllocation vAlloc{};
            UINT64 offset = 0;
            if (FAILED(page.Allocator->Allocate(&allocDesc, &vAlloc, &offset))) {
                continue;
            }
            if (offset > static_cast<UINT64>(std::numeric_limits<UINT>::max())) {
                page.Allocator->FreeAllocation(vAlloc);
                continue;
            }
            page.Used += request;
            RADRAY_PROFILE_COUNTER_INC(_allocations);
            RADRAY_PROFILE_PLOT("RadRay.D3D12.CpuDescriptors.Allocations", static_cast<int64_t>(_allocations));
#ifdef RADRAY_ENABLE_PROFILER
            uint64_t live = 0, capacity = 0;
            for (const auto& item : _pages) {
                live += item->Used;
                capacity += item->Capacity;
            }
            RADRAY_PROFILE_PLOT("RadRay.D3D12.CpuDescriptors.Live", static_cast<int64_t>(live));
            RADRAY_PROFILE_PLOT("RadRay.D3D12.CpuDescriptors.Pages", static_cast<int64_t>(_pages.size()));
            RADRAY_PROFILE_PLOT("RadRay.D3D12.CpuDescriptors.Capacity", static_cast<int64_t>(capacity));
#endif
            _hint = pageIndex;
            return std::make_optional(Allocation{
                .Heap = page.Heap.get(),
                .Start = static_cast<UINT>(offset),
                .Length = count,
                .PagePtr = _pages[pageIndex].get(),
                .Offset = static_cast<size_t>(offset),
                .VirtualAlloc = vAlloc,
            });
        }
    }
    const size_t desired = std::max<size_t>(static_cast<size_t>(_basicSize), request);
    const size_t pageCapacity = std::bit_ceil(desired);
    if (pageCapacity > static_cast<size_t>(std::numeric_limits<UINT>::max())) {
        return std::nullopt;
    }
    auto heap = make_unique<DescriptorHeap>(
        _device,
        D3D12_DESCRIPTOR_HEAP_DESC{
            _type,
            static_cast<UINT>(pageCapacity),
            D3D12_DESCRIPTOR_HEAP_FLAG_NONE,
            0});
    D3D12MA::VIRTUAL_BLOCK_DESC blockDesc{};
    blockDesc.Size = static_cast<UINT64>(pageCapacity);
    blockDesc.Flags = D3D12MA::VIRTUAL_BLOCK_FLAG_NONE;
    const auto allocationCallbacks = MakeAllocationCallbacks();
    blockDesc.pAllocationCallbacks = &allocationCallbacks;
    ComPtr<D3D12MA::VirtualBlock> block;
    if (FAILED(D3D12MA::CreateVirtualBlock(&blockDesc, block.GetAddressOf()))) {
        return std::nullopt;
    }
    auto newPage = make_unique<Page>(std::move(heap), std::move(block), pageCapacity);
    Page* newPagePtr = newPage.get();
    _pages.emplace_back(std::move(newPage));
    const size_t pageIndex = _pages.size() - 1;
    _hint = pageIndex;
    Page& page = *_pages.back();
    D3D12MA::VirtualAllocation vAlloc{};
    UINT64 offset = 0;
    if (FAILED(page.Allocator->Allocate(&allocDesc, &vAlloc, &offset)) ||
        offset > static_cast<UINT64>(std::numeric_limits<UINT>::max())) {
        if (vAlloc.AllocHandle != 0) {
            page.Allocator->FreeAllocation(vAlloc);
        }
        _pages.pop_back();
        return std::nullopt;
    }
    page.Used += request;
    RADRAY_PROFILE_COUNTER_INC(_allocations);
    RADRAY_PROFILE_COUNTER_INC(_pageCreates);
    RADRAY_PROFILE_PLOT("RadRay.D3D12.CpuDescriptors.Allocations", static_cast<int64_t>(_allocations));
    RADRAY_PROFILE_PLOT("RadRay.D3D12.CpuDescriptors.PageCreates", static_cast<int64_t>(_pageCreates));
#ifdef RADRAY_ENABLE_PROFILER
    uint64_t live = 0, capacity = 0;
    for (const auto& item : _pages) {
        live += item->Used;
        capacity += item->Capacity;
    }
    RADRAY_PROFILE_PLOT("RadRay.D3D12.CpuDescriptors.Live", static_cast<int64_t>(live));
    RADRAY_PROFILE_PLOT("RadRay.D3D12.CpuDescriptors.Pages", static_cast<int64_t>(_pages.size()));
    RADRAY_PROFILE_PLOT("RadRay.D3D12.CpuDescriptors.Capacity", static_cast<int64_t>(capacity));
#endif
    return std::make_optional(Allocation{
        .Heap = page.Heap.get(),
        .Start = static_cast<UINT>(offset),
        .Length = count,
        .PagePtr = newPagePtr,
        .Offset = static_cast<size_t>(offset),
        .VirtualAlloc = vAlloc,
    });
}

void CpuDescriptorAllocator::Destroy(CpuDescriptorAllocator::Allocation view) noexcept {
    std::lock_guard lock{_mutex};
    if (view.PagePtr == nullptr) {
        return;
    }
    auto* page = view.PagePtr;
    RADRAY_ASSERT(page->Heap.get() == view.Heap);
    page->Allocator->FreeAllocation(view.VirtualAlloc);
    page->Used -= static_cast<size_t>(view.Length);
#ifdef RADRAY_ENABLE_PROFILER
    uint64_t live = 0;
    for (const auto& item : _pages) {
        live += item->Used;
    }
    RADRAY_PROFILE_PLOT("RadRay.D3D12.CpuDescriptors.Live", static_cast<int64_t>(live));
#endif
    if (page->Used == 0) {
        TryReleaseFreePages();
    }
}

void CpuDescriptorAllocator::TryReleaseFreePages() noexcept {
    if (_freePageKeepCount == std::numeric_limits<uint32_t>::max()) {
        return;
    }
    size_t freeCount = 0;
    for (const auto& page : _pages) {
        freeCount += (page->Used == 0) ? 1 : 0;
    }
    while (freeCount > static_cast<size_t>(_freePageKeepCount) && !_pages.empty()) {
        size_t victim = _pages.size();
        for (size_t i = _pages.size(); i-- > 0;) {
            if (_pages[i]->Used == 0) {
                victim = i;
                break;
            }
        }
        if (victim == _pages.size()) {
            return;
        }
        const size_t last = _pages.size() - 1;
        if (victim != last) {
            std::swap(_pages[victim], _pages[last]);
            if (_hint == last) {
                _hint = victim;
            }
        }
        _pages.pop_back();
        RADRAY_PROFILE_COUNTER_INC(_pageReleases);
        RADRAY_PROFILE_PLOT("RadRay.D3D12.CpuDescriptors.PageReleases", static_cast<int64_t>(_pageReleases));
        RADRAY_PROFILE_PLOT("RadRay.D3D12.CpuDescriptors.Pages", static_cast<int64_t>(_pages.size()));
#ifdef RADRAY_ENABLE_PROFILER
        size_t capacity = 0;
        for (const auto& page : _pages) {
            capacity += page->Capacity;
        }
        RADRAY_PROFILE_PLOT("RadRay.D3D12.CpuDescriptors.Capacity", static_cast<int64_t>(capacity));
#endif
        if (_hint >= _pages.size()) {
            _hint = 0;
        }
        --freeCount;
    }
}

GpuDescriptorAllocator::GpuDescriptorAllocator(
    DeviceD3D12* device,
    D3D12_DESCRIPTOR_HEAP_TYPE type,
    UINT size) noexcept
    : _device(device),
      _allocator(size)
#ifdef RADRAY_ENABLE_PROFILER
      ,
      _capacity(size)
#endif
{
    _heap = make_unique<DescriptorHeap>(
        _device,
        D3D12_DESCRIPTOR_HEAP_DESC{
            type,
            static_cast<UINT>(size),
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,
            0});
}

std::optional<GpuDescriptorAllocator::Allocation> GpuDescriptorAllocator::Allocate(UINT count) noexcept {
    std::lock_guard lock{_mutex};
    const auto allocation = _allocator.Allocate(count);
    if (!allocation.has_value()) {
        return std::nullopt;
    }
    const auto& v = allocation.value();
#ifdef RADRAY_ENABLE_PROFILER
    _liveDescriptors += count;
    if (_liveDescriptors > _peakDescriptors) {
        _peakDescriptors = _liveDescriptors;
        if (_heap->GetHeapType() == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
            RADRAY_PROFILE_PLOT("RadRay.D3D12.SamplerHeap.PeakDescriptors", static_cast<int64_t>(_peakDescriptors));
        } else {
            RADRAY_PROFILE_PLOT("RadRay.D3D12.ResourceHeap.PeakDescriptors", static_cast<int64_t>(_peakDescriptors));
        }
    }
    if (_heap->GetHeapType() == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
        RADRAY_PROFILE_PLOT("RadRay.D3D12.SamplerHeap.LiveDescriptors", static_cast<int64_t>(_liveDescriptors));
        RADRAY_PROFILE_PLOT("RadRay.D3D12.SamplerHeap.Capacity", static_cast<int64_t>(_capacity));
    } else {
        RADRAY_PROFILE_PLOT("RadRay.D3D12.ResourceHeap.LiveDescriptors", static_cast<int64_t>(_liveDescriptors));
        RADRAY_PROFILE_PLOT("RadRay.D3D12.ResourceHeap.Capacity", static_cast<int64_t>(_capacity));
    }
#endif
    return std::make_optional(GpuDescriptorAllocator::Allocation{_heap.get(), static_cast<UINT>(v.Start), count, v});
}

void GpuDescriptorAllocator::Destroy(GpuDescriptorAllocator::Allocation allocation) noexcept {
    std::lock_guard lock{_mutex};
    _allocator.Destroy(allocation.ParentAllocation);
#ifdef RADRAY_ENABLE_PROFILER
    RADRAY_ASSERT(_liveDescriptors >= allocation.Length);
    _liveDescriptors -= allocation.Length;
    if (_heap->GetHeapType() == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
        RADRAY_PROFILE_PLOT("RadRay.D3D12.SamplerHeap.LiveDescriptors", static_cast<int64_t>(_liveDescriptors));
    } else {
        RADRAY_PROFILE_PLOT("RadRay.D3D12.ResourceHeap.LiveDescriptors", static_cast<int64_t>(_liveDescriptors));
    }
#endif
}

// == DXGIFactory 与 DeviceD3D12 生命周期 ==

DXGIFactoryImpl::DXGIFactoryImpl(
    ComPtr<IDXGIFactory4> factory,
    DXGIFactoryDescriptor desc,
    shared_ptr<detail::DiagnosticSession> diagnostics) noexcept
    : Factory(std::move(factory)),
      Desc(std::move(desc)),
      ValidationEnabled(diagnostics != nullptr),
      Diagnostics(std::move(diagnostics)) {}

DXGIFactoryImpl::~DXGIFactoryImpl() noexcept {
    DestroyImpl();
}

bool DXGIFactoryImpl::IsValid() const noexcept {
    return Factory != nullptr;
}

void DXGIFactoryImpl::Destroy() noexcept {
    DestroyImpl();
}

void DXGIFactoryImpl::DestroyImpl() noexcept {
    {
        detail::DiagnosticTopologyScope change{Diagnostics};
        Factory = nullptr;
    }
    Diagnostics.reset();
    ValidationEnabled = false;
    Desc.LogCallback = nullptr;
    Desc.LogUserData = nullptr;
    Desc.DiagnosticContext.reset();
}

vector<DXGIAdapterInfo> DXGIFactoryImpl::GetAdapters() const noexcept {
    vector<DXGIAdapterInfo> result;
    auto adapters = _EnumerateAdapterInfos(Factory.Get(), false);
    result.reserve(adapters.size());
    for (const auto& adapter : adapters) {
        result.emplace_back(adapter.PublicInfo);
    }
    return result;
}

std::optional<uint32_t> DXGIFactoryImpl::SelectHighPerformanceAdapter() const noexcept {
    auto adapters = _EnumerateAdapterInfos(Factory.Get(), false);
    return _SelectHighPerformanceAdapterIndex(Factory.Get(), adapters);
}

Nullable<unique_ptr<DXGIFactory>> CreateDXGIFactory(const DXGIFactoryDescriptor& desc) {
    uint32_t dxgiFactoryFlags = 0;
    shared_ptr<detail::DiagnosticSession> diagnostics;
    if (desc.IsEnableDebugLayer) {
        if (!desc.DiagnosticContext) {
            RADRAY_ERR_LOG("D3D12 validation requires an explicit DXGIDiagnosticContext");
            return nullptr;
        }
        ComPtr<ID3D12Debug> debugController;
        HRESULT status = ::D3D12GetDebugInterface(IID_PPV_ARGS(&debugController));
        if (FAILED(status)) {
            RADRAY_ERR_LOG("D3D12GetDebugInterface failed: {:#x}", static_cast<uint32_t>(status));
            return nullptr;
        }
        debugController->EnableDebugLayer();
        if (desc.IsEnableGpuBasedValid) {
            ComPtr<ID3D12Debug1> debug1;
            status = debugController.As(&debug1);
            if (FAILED(status)) {
                RADRAY_ERR_LOG("ID3D12Debug1 query failed: {:#x}", static_cast<uint32_t>(status));
                return nullptr;
            }
            debug1->SetEnableGPUBasedValidation(true);
        }
        auto session = detail::CreateDiagnosticSession(desc);
        if (!session) return nullptr;
        diagnostics = session.Release();
        dxgiFactoryFlags |= DXGI_CREATE_FACTORY_DEBUG;
    }
    ComPtr<IDXGIFactory4> factory;
    auto releaseFactory = MakeScopeGuard([&] {
        if (!factory) return;
        detail::DiagnosticTopologyScope change{diagnostics};
        factory.Reset();
    });
    HRESULT status;
    {
        detail::DiagnosticTopologyScope change{diagnostics};
        status = ::CreateDXGIFactory2(dxgiFactoryFlags, IID_PPV_ARGS(factory.GetAddressOf()));
    }
    if (FAILED(status)) {
        RADRAY_ERR_LOG("CreateDXGIFactory2 failed: {} {:#x}", GetErrorName(status), static_cast<uint32_t>(status));
        return nullptr;
    }
    if (diagnostics && (!detail::FlushDiagnostics(diagnostics) || !detail::IsDiagnosticHealthy(diagnostics))) return nullptr;
    return make_unique<DXGIFactoryImpl>(factory, desc, std::move(diagnostics));
}

DeviceD3D12::DeviceD3D12(
    ComPtr<ID3D12Device> device,
    ComPtr<IDXGIFactory4> dxgiFactory,
    ComPtr<IDXGIAdapter1> dxgiAdapter,
    ComPtr<D3D12MA::Allocator> mainAlloc,
    shared_ptr<detail::DiagnosticSession> diagnostics,
    shared_ptr<detail::DiagnosticChannel> diagnosticChannel) noexcept
    : Device(std::move(device)),
      DxgiFactory(std::move(dxgiFactory)),
      DxgiAdapter(std::move(dxgiAdapter)),
      MainAlloc(std::move(mainAlloc)),
      SamplerCache(this),
      IsDebugLayerEnabled(diagnostics != nullptr),
#if RADRAY_IS_DEBUG
      EmitDebugGroups(true),
#else
      EmitDebugGroups(diagnostics != nullptr || GetModuleHandleW(L"WinPixGpuCapturer.dll") != nullptr),
#endif
      Diagnostics(std::move(diagnostics)),
      DiagnosticChannel(std::move(diagnosticChannel)) {
    DrawIndirectSignature = _CreateIndirectCommandSignature(
        Device.Get(), D3D12_INDIRECT_ARGUMENT_TYPE_DRAW, sizeof(DrawIndirectArguments));
    DrawIndexedIndirectSignature = _CreateIndirectCommandSignature(
        Device.Get(), D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED, sizeof(DrawIndexedIndirectArguments));
    DispatchIndirectSignature = _CreateIndirectCommandSignature(
        Device.Get(), D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH, sizeof(DispatchIndirectArguments));
    CpuResAlloc = make_unique<CpuDescriptorAllocator>(this, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 512, 1);
    CpuRtvAlloc = make_unique<CpuDescriptorAllocator>(this, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 128, 1);
    CpuDsvAlloc = make_unique<CpuDescriptorAllocator>(this, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 128, 1);
    CpuSamplerAlloc = make_unique<CpuDescriptorAllocator>(this, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 128, 1);
    GpuResHeap = make_unique<GpuDescriptorAllocator>(this, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_1);
    GpuSamplerHeap = make_unique<GpuDescriptorAllocator>(this, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE);
    Features.Init(Device.Get());
}

DeviceD3D12::~DeviceD3D12() noexcept {
    DestroyImpl();
}

bool DeviceD3D12::IsValid() const noexcept {
    return Device != nullptr && DxgiAdapter != nullptr && DxgiFactory != nullptr;
}

void DeviceD3D12::Destroy() noexcept {
    DestroyImpl();
}

void DeviceD3D12::DestroyImpl() noexcept {
    if (!Device) return;
    _swapChainExtension.reset();
    _externalResourceExtension.reset();
    for (auto& queues : Queues) queues.clear();
    SamplerCache.Clear();
    SamplerTables.clear();
    GpuResHeap = nullptr;
    GpuSamplerHeap = nullptr;
    CpuResAlloc = nullptr;
    CpuRtvAlloc = nullptr;
    CpuDsvAlloc = nullptr;
    CpuSamplerAlloc = nullptr;
    DrawIndirectSignature = nullptr;
    DrawIndexedIndirectSignature = nullptr;
    DispatchIndirectSignature = nullptr;
    MainAlloc = nullptr;
    detail::FlushDiagnostics(Diagnostics);
    DiagnosticChannel.reset();
    IsDebugLayerEnabled = false;

    {
        detail::DiagnosticTopologyScope change{Diagnostics};
        Device = nullptr;
        DxgiAdapter = nullptr;
        DxgiFactory = nullptr;
    }
    Diagnostics.reset();
    // The D3D device can own driver callbacks installed by NVAPI.
    _lowLatency.reset();
}

// == CreateDevice ==

Nullable<shared_ptr<DeviceD3D12>> CreateDevice(const D3D12DeviceDescriptor& desc) {
    if (desc.Factory == nullptr || !desc.Factory->IsValid()) {
        RADRAY_ERR_LOG("DXGIFactory is null or invalid");
        return nullptr;
    }

    auto* factoryImpl = CastD3D12Object(desc.Factory);
    ComPtr<IDXGIFactory4> dxgiFactory = factoryImpl->Factory;
    auto adapters = _EnumerateAdapterInfos(dxgiFactory.Get(), true);
    if (adapters.empty()) {
        RADRAY_ERR_LOG("d3d12 cannot find available adapter");
        return nullptr;
    }

    uint32_t selectedAdapterIndex = std::numeric_limits<uint32_t>::max();
    if (desc.AdapterIndex.has_value()) {
        selectedAdapterIndex = desc.AdapterIndex.value();
    } else {
        auto selected = _SelectHighPerformanceAdapterIndex(dxgiFactory.Get(), adapters);
        if (!selected.has_value()) {
            RADRAY_ERR_LOG("d3d12 cannot find available adapter");
            return nullptr;
        }
        selectedAdapterIndex = selected.value();
    }

    ComPtr<IDXGIAdapter1> adapter;
    for (const auto& adapterInfo : adapters) {
        if (adapterInfo.PublicInfo.Index == selectedAdapterIndex) {
            adapter = adapterInfo.Adapter;
            break;
        }
    }
    if (adapter == nullptr) {
        RADRAY_ERR_LOG("d3d12 cannot find adapter: index={}", selectedAdapterIndex);
        return nullptr;
    }
    ComPtr<ID3D12Device> device;
    auto releaseDevice = MakeScopeGuard([&] {
        if (!device) return;
        detail::DiagnosticTopologyScope change{factoryImpl->Diagnostics};
        device.Reset();
    });
    {
        detail::DiagnosticTopologyScope change{factoryImpl->Diagnostics};
        if (HRESULT hr = ::D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf()));
            FAILED(hr)) {
            RADRAY_ERR_LOG("D3D12CreateDevice failed: {} {}", GetErrorName(hr), hr);
            return nullptr;
        }
    }
    {
        DXGI_ADAPTER_DESC1 adapDesc{};
        adapter->GetDesc1(&adapDesc);
        wstring s{adapDesc.Description};
        RADRAY_INFO_LOG("d3d12 select adapter: {}", ToMultiByte(s).value_or("???"));
    }
    shared_ptr<detail::DiagnosticChannel> diagnosticChannel;
    if (factoryImpl->Diagnostics) {
        ComPtr<ID3D12InfoQueue> queue;
        HRESULT status = device.As(&queue);
        if (FAILED(status)) {
            RADRAY_ERR_LOG("ID3D12InfoQueue query failed: {:#x}", static_cast<uint32_t>(status));
            return nullptr;
        }
        ComPtr<ID3D12InfoQueue1> callbackQueue;
        status = queue.As(&callbackQueue);
        if (FAILED(status) && status != E_NOINTERFACE) {
            RADRAY_ERR_LOG("ID3D12InfoQueue1 query failed: {:#x}", static_cast<uint32_t>(status));
            return nullptr;
        }
        auto channel = detail::AttachDiagnosticChannel(factoryImpl->Diagnostics, queue, callbackQueue.Get());
        if (!channel) return nullptr;
        diagnosticChannel = channel.Release();
    }
    ComPtr<D3D12MA::Allocator> alloc;
    {
        D3D12MA::ALLOCATOR_DESC allocDesc{};
        const auto allocationCallbacks = MakeAllocationCallbacks();
        allocDesc.pAllocationCallbacks = &allocationCallbacks;
        allocDesc.Flags = D3D12MA::ALLOCATOR_FLAG_NONE;
        allocDesc.pDevice = device.Get();
        allocDesc.pAdapter = adapter.Get();
        allocDesc.Flags = D3D12MA::ALLOCATOR_FLAG_MSAA_TEXTURES_ALWAYS_COMMITTED;
        if (HRESULT hr = D3D12MA::CreateAllocator(&allocDesc, alloc.GetAddressOf());
            FAILED(hr)) {
            RADRAY_ERR_LOG("D3D12MA::CreateAllocator failed: {} {}", GetErrorName(hr), hr);
            return nullptr;
        }
    }
    auto result = make_shared<DeviceD3D12>(device, dxgiFactory, adapter, alloc, factoryImpl->Diagnostics, std::move(diagnosticChannel));
    auto& topology = result->Capabilities.Memory;
    DeviceDetail& detail = result->Capabilities.Detail;
    {
        DXGI_ADAPTER_DESC1 adapDesc{};
        if (HRESULT hr = adapter->GetDesc1(&adapDesc); SUCCEEDED(hr)) {
            topology.DeviceLocalBytes = adapDesc.DedicatedVideoMemory;
            topology.HostSharedBytes = adapDesc.SharedSystemMemory;
            wstring name{adapDesc.Description};
            detail.GpuName = ToMultiByte(name).value_or("???");
            detail.VendorId = adapDesc.VendorId;
            detail.IsSoftware = (adapDesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
            LARGE_INTEGER version{};
            if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &version))) {
                detail.DriverVersion = fmt::format("{}.{}.{}.{}", HIWORD(version.HighPart), LOWORD(version.HighPart), HIWORD(version.LowPart), LOWORD(version.LowPart));
            }
        }
    }
    {
        ComPtr<IDXGIAdapter3> adapter3;
        if (result->Features.UMA() && !topology.DeviceLocalBytes && SUCCEEDED(adapter.As(&adapter3))) {
            DXGI_QUERY_VIDEO_MEMORY_INFO memInfo{};
            if (HRESULT hr = adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memInfo);
                SUCCEEDED(hr)) {
                topology.DeviceLocalBytes = memInfo.Budget;
            }
        }
    }
    RADRAY_INFO_LOG("========== Feature ==========");
    {
        LARGE_INTEGER l;
        HRESULT hr = adapter->CheckInterfaceSupport(IID_IDXGIDevice, &l);
        if (SUCCEEDED(hr)) {
            const int64_t mask = 0xFFFF;
            auto quad = l.QuadPart;
            auto ver = radray::format(
                "{}.{}.{}.{}",
                quad >> 48,
                (quad >> 32) & mask,
                (quad >> 16) & mask,
                quad & mask);
            RADRAY_INFO_LOG("d3d12 driver Version: {}", ver);
        } else {
            RADRAY_WARN_LOG("IDXGIAdapter::CheckInterfaceSupport failed: {} {}", GetErrorName(hr), hr);
        }
    }
    {
        BOOL allowTearing = FALSE;
        ComPtr<IDXGIFactory6> factory6;
        if (SUCCEEDED(dxgiFactory.As(&factory6))) {
            if (HRESULT hr = factory6->CheckFeatureSupport(
                    DXGI_FEATURE_PRESENT_ALLOW_TEARING,
                    &allowTearing,
                    sizeof(allowTearing));
                FAILED(hr)) {
                RADRAY_WARN_LOG("IDXGIFactory6::CheckFeatureSupport failed: {} {}", GetErrorName(hr), hr);
            }
        }
        RADRAY_INFO_LOG("Allow Tearing: {}", static_cast<bool>(allowTearing));
        result->IsAllowTearing = allowTearing;
    }
    const CD3DX12FeatureSupport& fs = result->Features;
    if (SUCCEEDED(fs.GetStatus())) {
        RADRAY_INFO_LOG("Feature Level: {}", fs.MaxSupportedFeatureLevel());
        RADRAY_INFO_LOG("Shader Model: {}", fs.HighestShaderModel());
        RADRAY_INFO_LOG("Resource Binding Tier: {}", fs.ResourceBindingTier());
        RADRAY_INFO_LOG("Resource Heap Tier: {}", fs.ResourceHeapTier());
        RADRAY_INFO_LOG("TBR: {}", static_cast<bool>(fs.TileBasedRenderer()));
        if (fs.UMA()) {
            topology.Architecture = fs.CacheCoherentUMA() ? MemoryArchitecture::CacheCoherentUMA : MemoryArchitecture::IntegratedUMA;
            if (!topology.DeviceLocalBytes) topology.DeviceLocalBytes = topology.HostSharedBytes;
            topology.HostSharedBytes = 0;
            topology.HostVisibleDeviceLocalBytes = topology.DeviceLocalBytes;
        } else if (fs.GPUUploadHeapSupported()) {
            topology.Architecture = MemoryArchitecture::DiscreteResizableBar;
            topology.HostVisibleDeviceLocalBytes = topology.DeviceLocalBytes;
        }
    } else {
        RADRAY_WARN_LOG("CD3DX12FeatureSupport::GetStatus failed");
    }
    bool layeredRenderingFromVS = false;
    {
        D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
        if (HRESULT hr = device->CheckFeatureSupport(
                D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options));
            SUCCEEDED(hr)) {
            layeredRenderingFromVS =
                static_cast<bool>(options.VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation);
            RADRAY_INFO_LOG(
                "Layered Rendering From Vertex Shader: {}",
                layeredRenderingFromVS);
        } else {
            RADRAY_WARN_LOG(
                "ID3D12Device::CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS) failed: {} {}",
                GetErrorName(hr),
                hr);
        }
    }
    auto& caps = result->Capabilities;
    caps.CanRetainParameterBindings = true;
    const bool narrowQuadLines = fs.RasterizerDesc2Supported() && fs.NarrowQuadrilateralLinesSupported() &&
                                 [&]() noexcept {
                                     ComPtr<ID3D12Device2> device2;
                                     return SUCCEEDED(device.As(&device2));
                                 }();
    RADRAY_INFO_LOG("Narrow Quadrilateral Lines: {}", narrowQuadLines);
    if (!result->CreateQueues(desc.QueueCounts)) return nullptr;
    if (result->Diagnostics && (!detail::FlushDiagnostics(result->Diagnostics) || !detail::IsDiagnosticHealthy(result->Diagnostics) ||
                                !detail::IsDiagnosticHealthy(result->DiagnosticChannel))) return nullptr;
    RADRAY_INFO_LOG("=============================");
    return result;
}

// == Device: queue / cmdbuffer / fence / query / swapchain / buffer ==

Nullable<CommandQueue*> DeviceD3D12::GetCommandQueue(QueueType type, uint32_t slot) noexcept {
    const size_t index = static_cast<size_t>(type);
    if (index >= Queues.size() || slot >= Queues[index].size()) return nullptr;
    return Queues[index][slot].get();
}

bool DeviceD3D12::CreateQueues(const array<uint32_t, static_cast<size_t>(QueueType::MAX_COUNT)>& counts) noexcept {
    for (size_t index = 0; index < counts.size(); ++index) {
        for (uint32_t slot = 0; slot < counts[index]; ++slot) {
            auto fence = CreateFenceD3D12(0);
            if (!fence) return false;
            ComPtr<ID3D12CommandQueue> queue;
            D3D12_COMMAND_QUEUE_DESC desc{};
            desc.Type = MapType(static_cast<QueueType>(index));
            if (const HRESULT hr = Device->CreateCommandQueue(&desc, IID_PPV_ARGS(queue.GetAddressOf())); FAILED(hr)) {
                RADRAY_ERR_LOG("ID3D12Device::CreateCommandQueue failed: {} {}", GetErrorName(hr), hr);
                return false;
            }
            auto instance = make_unique<CmdQueueD3D12>(this, std::move(queue), desc.Type, fence.Release());
            SetObjectName(radray::format("Queue-{}-{}", static_cast<QueueType>(index), slot), instance->Queue.Get());
            Queues[index].push_back(std::move(instance));
        }
        Capabilities.Queues[index] = {counts[index], false, SupportedStages(static_cast<QueueType>(index))};
    }
    return true;
}

AttachmentResolveSupport DeviceD3D12::QueryAttachmentResolveSupport(TextureFormat format, uint32_t samples) const noexcept {
    if (samples <= 1 || (samples & (samples - 1)) || !Features.RenderPassesValid() || Features.ProgrammableSamplePositionsTier() == D3D12_PROGRAMMABLE_SAMPLE_POSITIONS_TIER_NOT_SUPPORTED) return {};
    const bool depth = IsDepthStencilFormat(format);
    const auto support = QueryTextureSupport({TextureDimension::Dim2D, format, depth ? TextureUse::DepthStencilWrite : TextureUse::RenderTarget});
    if (!support.Supported || !(support.SampleCounts.value() & samples) || !support.SampleCounts.HasFlag(SampleCount::X1)) return {};
    AttachmentResolveSupport result;
    if (depth) {
        result.DepthModes = ResolveMode::Average | ResolveMode::Min | ResolveMode::Max;
        if (GetTextureFormatAspects(format).HasFlag(TextureAspect::Stencil)) result.StencilModes = ResolveMode::Min | ResolveMode::Max;
        result.IndependentResolve = result.IndependentResolveNone = true;
    } else {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT native{MapType(format), {}, {}};
        if (SUCCEEDED(Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &native, sizeof(native))))
            result.ColorAverage = !IsUintFormat(format) && !IsSintFormat(format) && (native.Support1 & D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RESOLVE) != 0;
    }
    return result;
}

TextureSupport DeviceD3D12::QueryTextureSupport(const TextureSupportQuery& query) const noexcept {
    HRESULT status = S_OK;
    return QueryTextureSupportWithNativeStatus(query, status);
}

namespace {

uint32_t MapShaderModelD3D12(D3D_SHADER_MODEL sm) noexcept {
    switch (sm) {
        case D3D_SHADER_MODEL_5_1: return 0x51u;
        case D3D_SHADER_MODEL_6_0: return 0x60u;
        case D3D_SHADER_MODEL_6_1: return 0x61u;
        case D3D_SHADER_MODEL_6_2: return 0x62u;
        case D3D_SHADER_MODEL_6_3: return 0x63u;
        case D3D_SHADER_MODEL_6_4: return 0x64u;
        case D3D_SHADER_MODEL_6_5: return 0x65u;
        case D3D_SHADER_MODEL_6_6: return 0x66u;
        case D3D_SHADER_MODEL_6_7: return 0x67u;
#if defined(D3D12_SDK_VERSION) && (D3D12_SDK_VERSION >= 606)
        case D3D_SHADER_MODEL_6_8: return 0x68u;
#endif
#if defined(D3D12_SDK_VERSION) && (D3D12_SDK_VERSION >= 612)
        case D3D_SHADER_MODEL_6_9: return 0x69u;
#endif
        default: return 0u;
    }
}

uint64_t GetMaxBufferSizeD3D12(IDXGIAdapter1* adapter) noexcept {
    uint64_t maxBufferSize = D3D12_REQ_RESOURCE_SIZE_IN_MEGABYTES_EXPRESSION_A_TERM * uint64_t{1024 * 1024};
    DXGI_ADAPTER_DESC1 memoryDesc{};
    if (adapter && SUCCEEDED(adapter->GetDesc1(&memoryDesc))) {
        const uint64_t memory = memoryDesc.DedicatedVideoMemory != 0 ? memoryDesc.DedicatedVideoMemory : memoryDesc.SharedSystemMemory;
        maxBufferSize = std::max(maxBufferSize,
                                 std::min(uint64_t{D3D12_REQ_RESOURCE_SIZE_IN_MEGABYTES_EXPRESSION_C_TERM} * 1024 * 1024, memory / 4));
    }
    return maxBufferSize;
}

bool SupportsDescriptorIndexingD3D12(const CD3DX12FeatureSupport& fs) noexcept {
    return SUCCEEDED(fs.GetStatus()) && MapShaderModelD3D12(fs.HighestShaderModel()) >= 0x60u;
}

bool SupportsNarrowQuadrilateralLinesD3D12(ID3D12Device* device, const CD3DX12FeatureSupport& fs) noexcept {
    if (!device || !fs.RasterizerDesc2Supported() || !fs.NarrowQuadrilateralLinesSupported()) return false;
    ComPtr<ID3D12Device2> device2;
    return SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&device2)));
}

bool SupportsLayeredRenderingFromVSD3D12(ID3D12Device* device) noexcept {
    if (!device) return false;
    D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
    return SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options))) &&
           options.VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation != FALSE;
}

}  // namespace

TextureSupport DeviceD3D12::QueryTextureSupportWithNativeStatus(const TextureSupportQuery& query, HRESULT& status) const noexcept {
    status = S_OK;
    if (!IsValidTextureSupportQuery(query)) return {};
    const DXGI_FORMAT format = MapType(query.Format);
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{format, {}, {}};
    status = Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support));
    if (FAILED(status)) return {};
    D3D12_FORMAT_SUPPORT1 dimension{};
    switch (query.Dimension) {
        case TextureDimension::Dim1D:
        case TextureDimension::Dim1DArray: dimension = D3D12_FORMAT_SUPPORT1_TEXTURE1D; break;
        case TextureDimension::Dim2D:
        case TextureDimension::Dim2DArray: dimension = D3D12_FORMAT_SUPPORT1_TEXTURE2D; break;
        case TextureDimension::Cube:
        case TextureDimension::CubeArray: dimension = D3D12_FORMAT_SUPPORT1_TEXTURECUBE; break;
        case TextureDimension::Dim3D: dimension = D3D12_FORMAT_SUPPORT1_TEXTURE3D; break;
        default: return {};
    }
    if ((support.Support1 & dimension) == 0) return {};
    if (query.Usage.HasFlag(TextureUse::RenderTarget) && (support.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) == 0) return {};
    if ((query.Usage & (TextureUse::DepthStencilRead | TextureUse::DepthStencilWrite)) &&
        (support.Support1 & D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL) == 0) return {};
    if (query.Usage.HasFlag(TextureUse::UnorderedAccess) &&
        ((support.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) == 0 ||
         (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) == 0 ||
         (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) == 0)) return {};
    D3D12_FEATURE_DATA_FORMAT_SUPPORT sampledSupport{MapShaderResourceType(query.Format), {}, {}};
    status = Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &sampledSupport, sizeof(sampledSupport));
    if (FAILED(status)) return {};
    if ((query.Usage & (TextureUse::Resource | TextureUse::PixelLocal)) &&
        (sampledSupport.Support1 & (D3D12_FORMAT_SUPPORT1_SHADER_LOAD | D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE)) == 0) return {};
    TextureSupport result{};
    result.LinearFiltering = (sampledSupport.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE) != 0;
    result.MinMaxFiltering = (Features.TiledResourcesTier() >= D3D12_TILED_RESOURCES_TIER_2) && result.LinearFiltering && !IsUintFormat(query.Format) && !IsSintFormat(query.Format);
    result.Blending = (support.Support1 & D3D12_FORMAT_SUPPORT1_BLENDABLE) != 0;
    const bool is1D = query.Dimension == TextureDimension::Dim1D || query.Dimension == TextureDimension::Dim1DArray;
    const bool is3D = query.Dimension == TextureDimension::Dim3D;
    result.MaxWidth = is1D ? D3D12_REQ_TEXTURE1D_U_DIMENSION : is3D ? D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION
                                                                    : D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION;
    result.MaxHeight = is1D ? 1 : result.MaxWidth;
    result.MaxDepth = is3D ? D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION : 1;
    result.MaxArrayLayers = is3D ? 1 : D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION;
    result.MaxMipLevels = D3D12_REQ_MIP_LEVELS;
    result.MaxResourceSize = GetMaxBufferSizeD3D12(DxgiAdapter.Get());
    for (uint32_t samples = 1; samples <= 16; samples *= 2) {
        if (samples > 1 && (query.Usage.HasFlag(TextureUse::UnorderedAccess) ||
                            (query.Dimension != TextureDimension::Dim2D && query.Dimension != TextureDimension::Dim2DArray))) break;
        if (samples > 1 && (query.Usage & (TextureUse::Resource | TextureUse::PixelLocal)) &&
            (sampledSupport.Support1 & D3D12_FORMAT_SUPPORT1_MULTISAMPLE_LOAD) == 0) continue;
        D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS quality{format, samples, D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_NONE, 0};
        status = Device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &quality, sizeof(quality));
        if (FAILED(status)) return {};
        if (quality.NumQualityLevels > 0) {
            result.SampleCounts |= static_cast<SampleCount>(samples);
        }
    }
    result.Supported = bool(result.SampleCounts);
    return result;
}

Nullable<unique_ptr<CommandAllocator>> DeviceD3D12::CreateCommandAllocator(CommandQueue* queue_) noexcept {
    if (IsDeviceLost()) return nullptr;
    Nullable<CmdQueueD3D12*> queue = CastD3D12Object(queue_);
    ComPtr<ID3D12CommandAllocator> allocator;
    const HRESULT hr = Device->CreateCommandAllocator(queue->Type, IID_PPV_ARGS(allocator.GetAddressOf()));
    if (FAILED(hr)) {
        if (!MarkDeviceLost(hr, "CreateCommandAllocator")) RADRAY_ERR_LOG("ID3D12Device::CreateCommandAllocator failed: {} {}", GetErrorName(hr), hr);
        return nullptr;
    }
    return make_unique<CommandAllocatorD3D12>(this, queue.Get(), std::move(allocator));
}

Nullable<unique_ptr<CommandBuffer>> DeviceD3D12::CreateCommandBuffer(CommandAllocator* allocator_) noexcept {
    if (IsDeviceLost()) return nullptr;
    Nullable<CommandAllocatorD3D12*> allocator = CastD3D12Object(allocator_);
    auto* queue = allocator->Queue;
    HRESULT hr;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Device4> device4;
    if (SUCCEEDED(Device.As(&device4))) {
        hr = device4->CreateCommandList1(0, queue->Type, D3D12_COMMAND_LIST_FLAG_NONE, IID_PPV_ARGS(list.GetAddressOf()));
    } else {
        hr = Device->CreateCommandList(0, queue->Type, allocator->Native.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf()));
        if (SUCCEEDED(hr) && !_CheckD3D12Result(this, list->Close(), "ID3D12GraphicsCommandList::Close")) return nullptr;
    }
    if (FAILED(hr)) {
        if (!MarkDeviceLost(hr, "CreateCommandBuffer")) RADRAY_ERR_LOG("D3D12 command list creation failed: {} {}", GetErrorName(hr), hr);
        return nullptr;
    }
    return make_unique<CmdListD3D12>(this, queue, allocator.Get(), std::move(list), queue->Type);
}

TiledPassExtensionD3D12::TiledPassExtensionD3D12(Device& owner) noexcept : _owner(owner) {}

Nullable<shared_ptr<const TiledPassLayout>> TiledPassExtensionD3D12::CreateTiledPassLayout(
    const TiledPassLayoutDesc& desc, std::string_view name) {
    return CreateLoweredLayout(_owner, desc, name);
}

Nullable<DeviceExtension*> DeviceD3D12::QueryExtension(std::string_view name) noexcept {
    if (!IsValid() || IsDeviceLost()) return nullptr;
    if (name == TiledPassExtension::ExtensionName()) return &_tiledPassExtension;
    std::lock_guard lock{_extensionMutex};
#if defined(RADRAY_PLATFORM_WINDOWS)
    if (name == ExternalResourceExtension::ExtensionName()) {
        if (!_externalResourceExtension) _externalResourceExtension = make_unique<ExternalResourceD3D12>(this);
        return _externalResourceExtension.get();
    }
#endif
#ifdef RADRAY_ENABLE_NVAPI
    if (name == LowLatencyExtension::ExtensionName() && Capabilities.Detail.VendorId == 0x10de) {
        if (!_latencyProbed) {
            _latencyProbed = true;
            _lowLatency = CreateLowLatencyD3D12(this).Release();
        }
        return _lowLatency.get();
    }
#endif
    if (name == SwapChainExtension::ExtensionName()) {
        if (!_swapChainExtension) _swapChainExtension = make_unique<SwapChainExtensionD3D12>(this);
        return _swapChainExtension.get();
    }
    return nullptr;
}

Nullable<unique_ptr<Fence>> DeviceD3D12::CreateFence() noexcept {
    if (IsDeviceLost()) return nullptr;
    return this->CreateFenceD3D12(0);
}

Nullable<unique_ptr<QueryPool>> DeviceD3D12::CreateQueryPool(const QueryPoolDescriptor& desc) noexcept {
    if (IsDeviceLost()) return nullptr;
    D3D12_QUERY_HEAP_DESC heapDesc{};
    heapDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    heapDesc.Count = desc.Count;
    heapDesc.NodeMask = 0;

    ComPtr<ID3D12QueryHeap> heap;
    if (HRESULT hr = Device->CreateQueryHeap(&heapDesc, IID_PPV_ARGS(heap.GetAddressOf()));
        FAILED(hr)) {
        if (!MarkDeviceLost(hr, "CreateQueryPool")) RADRAY_ERR_LOG("ID3D12Device::CreateQueryHeap failed: {} {}", GetErrorName(hr), hr);
        return nullptr;
    }

    auto result = make_unique<QueryPoolD3D12>(this, std::move(heap), desc.Type, desc.Count);
    if (!desc.DebugName.empty()) {
        result->SetDebugName(desc.DebugName);
    }
    return result;
}

Nullable<unique_ptr<Buffer>> DeviceD3D12::CreateBuffer(const BufferDescriptor& desc_) noexcept {
    if (IsDeviceLost()) return nullptr;
    BufferDescriptor desc = desc_;
    const uint64_t logicalSize = desc.Size;
    D3D12_RESOURCE_DESC resDesc{};
    resDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    // Alignment must be 64KB (D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT) or 0, which is effectively 64KB.
    // https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ns-d3d12-d3d12_resource_desc
    resDesc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    // D3D12 要求 cbuffer 是 256 字节对齐
    // https://github.com/d3dcoder/d3d12book/blob/master/Common/d3dUtil.h#L99
    uint64_t allocSize = desc.Usage.HasFlag(BufferUse::CBuffer)
                             ? Align(desc.Size, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT)
                             : desc.Size;
    if (allocSize < logicalSize) return nullptr;
    resDesc.Width = allocSize;
    resDesc.Height = 1;
    resDesc.DepthOrArraySize = 1;
    resDesc.MipLevels = 1;
    resDesc.Format = DXGI_FORMAT_UNKNOWN;
    resDesc.SampleDesc.Count = 1;
    resDesc.SampleDesc.Quality = 0;
    resDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    resDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
    if (desc.Usage.HasFlag(BufferUse::UnorderedAccess)) {
        resDesc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    }
    if (desc.Memory == MemoryType::HostReadBack) {
        resDesc.Flags |= D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
    }
    UINT64 paddedSize;
    Device->GetCopyableFootprints(&resDesc, 0, 1, 0, nullptr, nullptr, nullptr, &paddedSize);
    if (paddedSize != std::numeric_limits<uint64_t>::max()) {
        allocSize = paddedSize;
        resDesc.Width = paddedSize;
    }
    D3D12_RESOURCE_STATES rawInitState = MapMemoryTypeToResourceState(desc.Memory);
    D3D12MA::ALLOCATION_DESC allocDesc{};
    allocDesc.HeapType = MapType(desc.Memory);
    if (desc.Memory == MemoryType::DeviceUpload && !Features.GPUUploadHeapSupported()) {
        if (!Features.UMA()) return nullptr;
        allocDesc.HeapType = D3D12_HEAP_TYPE_UPLOAD;
        rawInitState = D3D12_RESOURCE_STATE_GENERIC_READ;
    }
    allocDesc.Flags = D3D12MA::ALLOCATION_FLAG_NONE;
    if (desc.Hints.HasFlag(ResourceHint::Dedicated)) {
        allocDesc.Flags = static_cast<D3D12MA::ALLOCATION_FLAGS>(allocDesc.Flags | D3D12MA::ALLOCATION_FLAG_COMMITTED);
    }
    ComPtr<ID3D12Resource> buffer;
    ComPtr<D3D12MA::Allocation> allocRes;
    if (HRESULT hr = MainAlloc->CreateResource(
            &allocDesc,
            &resDesc,
            rawInitState,
            nullptr,
            allocRes.GetAddressOf(),
            IID_PPV_ARGS(buffer.GetAddressOf()));
        FAILED(hr)) {
        if (!MarkDeviceLost(hr, "CreateBuffer")) RADRAY_ERR_LOG("D3D12MA::Allocator::CreateResource failed: {} {}", GetErrorName(hr), hr);
        return nullptr;
    }
    auto result = make_unique<BufferD3D12>(this, std::move(buffer), std::move(allocRes));
    D3D12_HEAP_TYPE actualHeapType = allocDesc.HeapType;
    D3D12_HEAP_PROPERTIES heapProps{};
    if (SUCCEEDED(result->Buf->GetHeapProperties(&heapProps, nullptr)) &&
        heapProps.Type != D3D12_HEAP_TYPE_CUSTOM) {
        actualHeapType = heapProps.Type;
    }
    result->HeapType = actualHeapType;
    const bool visible = actualHeapType != D3D12_HEAP_TYPE_DEFAULT;
    result->Properties = {
        !visible || actualHeapType == D3D12_HEAP_TYPE_GPU_UPLOAD || Features.UMA(),
        visible, visible, visible && (actualHeapType == D3D12_HEAP_TYPE_READBACK || Features.CacheCoherentUMA())};
    result->Memory = desc.Memory;
    result->Usage = desc.Usage;
    result->Hints = desc.Hints;
    result->ReqSize = logicalSize;
    if (desc.Memory != MemoryType::DeviceLocal) {
        const D3D12_RANGE readRange{0, desc.Memory == MemoryType::HostReadBack ? static_cast<SIZE_T>(logicalSize) : 0};
        const HRESULT hr = result->Buf->Map(0, &readRange, &result->MappedData);
        if (FAILED(hr) || !result->MappedData) {
            if (!MarkDeviceLost(hr, "ID3D12Resource::Map")) RADRAY_ERR_LOG("CreateBuffer: mapping failed: {}", GetErrorName(hr));
            return nullptr;
        }
    }
    return result;
}

// == Device: texture 与 texture view ==

Nullable<unique_ptr<Texture>> DeviceD3D12::CreateTexture(const TextureDescriptor& desc_) noexcept {
    if (IsDeviceLost()) return nullptr;
    TextureDescriptor desc = desc_;
    if (desc.Usage.HasFlag(TextureUse::PixelLocal)) desc.Usage |= TextureUse::Resource;
    desc.Hints &= ~ResourceHints{ResourceHint::Memoryless};
    DXGI_FORMAT rawFormat = MapType(desc.Format);
    D3D12_RESOURCE_DESC resDesc{};
    resDesc.Dimension = MapType(desc.Dim);
    resDesc.Alignment = desc.SampleCount > 1 ? D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT : 0;
    resDesc.Width = desc.Width;
    resDesc.Height = desc.Height;
    resDesc.DepthOrArraySize = static_cast<UINT16>(desc.DepthOrArraySize);
    resDesc.MipLevels = static_cast<UINT16>(desc.MipLevels);
    resDesc.Format = FormatToTypeless(rawFormat);
    /**
     * https://learn.microsoft.com/en-us/windows/win32/api/dxgicommon/ns-dxgicommon-dxgi_sample_desc
     * https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ns-d3d12-d3d12_feature_data_multisample_quality_levels
     * https://learn.microsoft.com/en-us/windows/win32/direct3d11/d3d10-graphics-programming-guide-rasterizer-stage-rules#multisample-anti-aliasing-rasterization-rules
     * 无 MSAA 时 quality 必须为 0 或 1
     * DXGI_STANDARD_MULTISAMPLE_QUALITY_PATTERN 使用标准的 MSAA 模式, 避免厂商差异
     * 使用前需要调用 CheckFeatureSupport 确定 Format 支持的 quality，或直接用 DXGI_STANDARD_MULTISAMPLE_QUALITY_PATTERN
     */
    resDesc.SampleDesc.Count = desc.SampleCount ? desc.SampleCount : 1;
    resDesc.SampleDesc.Quality = 0;
    resDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    resDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
    if (desc.Usage.HasFlag(TextureUse::UnorderedAccess)) {
        resDesc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    }
    if (desc.Usage.HasFlag(TextureUse::RenderTarget)) {
        resDesc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    }
    if (desc.Usage.HasFlag(TextureUse::DepthStencilRead) || desc.Usage.HasFlag(TextureUse::DepthStencilWrite)) {
        resDesc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    }
    D3D12_RESOURCE_STATES startState = D3D12_RESOURCE_STATE_COMMON;
    // 优化 clear value 尚未接线: TextureDescriptor 不带 clear value, 故恒传 nullptr。
    const D3D12_CLEAR_VALUE* clearPtr = nullptr;
    D3D12MA::ALLOCATION_DESC allocDesc{};
    allocDesc.HeapType = MapType(desc.Memory);
    if (desc.Hints.HasFlag(ResourceHint::Dedicated)) {
        allocDesc.Flags = static_cast<D3D12MA::ALLOCATION_FLAGS>(allocDesc.Flags | D3D12MA::ALLOCATION_FLAG_COMMITTED);
    }
    ComPtr<ID3D12Resource> texture;
    ComPtr<D3D12MA::Allocation> allocRes;
    if (HRESULT hr = MainAlloc->CreateResource(
            &allocDesc,
            &resDesc,
            startState,
            clearPtr,
            allocRes.GetAddressOf(),
            IID_PPV_ARGS(texture.GetAddressOf()));
        FAILED(hr)) {
        if (!MarkDeviceLost(hr, "CreateTexture")) RADRAY_ERR_LOG("D3D12MA::Allocator::CreateResource failed: {} {}", GetErrorName(hr), hr);
        return nullptr;
    }
    auto result = make_unique<TextureD3D12>(this, std::move(texture), std::move(allocRes));
    result->Dimension = desc.Dim;
    result->Format = desc.Format;
    result->Memory = desc.Memory;
    result->Usage = desc.Usage;
    result->Hints = desc.Hints;
    return result;
}

Nullable<unique_ptr<TextureView>> DeviceD3D12::CreateTextureView(const TextureViewDescriptor& desc) noexcept {
    return CreateTextureView(desc, std::numeric_limits<uint32_t>::max());
}

Nullable<unique_ptr<TextureView>> DeviceD3D12::CreateTextureView(const TextureViewDescriptor& desc, uint32_t volumeSlices) noexcept {
    if (IsDeviceLost()) return nullptr;
    // https://learn.microsoft.com/zh-cn/windows/win32/direct3d12/subresources
    // 三种 slice: mip 横向, array 纵向, plane 看起来更像是通道
    auto tex = CastD3D12Object(desc.Target);
    const bool multisampled = tex->RawDesc.SampleDesc.Count > 1;
    auto requestedRange = desc.Range;
    if ((desc.Dim == TextureDimension::Dim1D || desc.Dim == TextureDimension::Dim2D || desc.Dim == TextureDimension::Dim3D) && requestedRange.ArrayLayerCount == SubresourceRange::All) requestedRange.ArrayLayerCount = 1;
    if (!requestedRange.Aspects && desc.Usage == TextureViewUsage::Resource && IsDepthStencilFormat(tex->Format)) requestedRange.Aspects = TextureAspect::Depth;
    const auto range = ResolveSubresourceRange(tex->GetDesc(), requestedRange);
    CpuDescriptorHeapViewRAII heapView{};
    DXGI_FORMAT dxgiFormat;
    if (desc.Usage == TextureViewUsage::Resource) {
        {
            auto heap = CpuResAlloc.get();
            auto heapViewOpt = heap->Allocate(1);
            if (!heapViewOpt.has_value()) {
                RADRAY_ERR_LOG("CpuDescriptorAllocator::Allocate failed: {}", "cannot allocate CBV descriptor");
                return nullptr;
            }
            heapView = {heap, heapViewOpt.value()};
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = MapTextureViewFormat(desc, range.Aspects);
        srvDesc.Shader4ComponentMapping = range.Aspects == TextureAspect::Stencil
                                              ? D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(1, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1)
                                              : D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        switch (desc.Dim) {
            case TextureDimension::Dim1D:
                srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
                srvDesc.Texture1D.MostDetailedMip = desc.Range.BaseMipLevel;
                srvDesc.Texture1D.MipLevels = desc.Range.MipLevelCount == SubresourceRange::All ? static_cast<UINT>(-1) : desc.Range.MipLevelCount;
                break;
            case TextureDimension::Dim1DArray:
                srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY;
                srvDesc.Texture1DArray.MostDetailedMip = desc.Range.BaseMipLevel;
                srvDesc.Texture1DArray.MipLevels = desc.Range.MipLevelCount == SubresourceRange::All ? static_cast<UINT>(-1) : desc.Range.MipLevelCount;
                srvDesc.Texture1DArray.FirstArraySlice = range.BaseArrayLayer;
                srvDesc.Texture1DArray.ArraySize = range.ArrayLayerCount;
                break;
            case TextureDimension::Dim2D:
                if (multisampled) {
                    srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
                } else {
                    srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                    srvDesc.Texture2D.MostDetailedMip = desc.Range.BaseMipLevel;
                    srvDesc.Texture2D.MipLevels = desc.Range.MipLevelCount == SubresourceRange::All ? static_cast<UINT>(-1) : desc.Range.MipLevelCount;
                    srvDesc.Texture2D.PlaneSlice = range.Aspects == TextureAspect::Stencil ? 1 : 0;
                }
                break;
            case TextureDimension::Dim2DArray:
                if (multisampled) {
                    srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
                    srvDesc.Texture2DMSArray.FirstArraySlice = range.BaseArrayLayer;
                    srvDesc.Texture2DMSArray.ArraySize = range.ArrayLayerCount;
                } else {
                    srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                    srvDesc.Texture2DArray.MostDetailedMip = desc.Range.BaseMipLevel;
                    srvDesc.Texture2DArray.MipLevels = desc.Range.MipLevelCount == SubresourceRange::All ? static_cast<UINT>(-1) : desc.Range.MipLevelCount;
                    srvDesc.Texture2DArray.FirstArraySlice = range.BaseArrayLayer;
                    srvDesc.Texture2DArray.ArraySize = range.ArrayLayerCount;
                    srvDesc.Texture2DArray.PlaneSlice = range.Aspects == TextureAspect::Stencil ? 1 : 0;
                }
                break;
            case TextureDimension::Dim3D:
                srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
                srvDesc.Texture3D.MostDetailedMip = desc.Range.BaseMipLevel;
                srvDesc.Texture3D.MipLevels = desc.Range.MipLevelCount == SubresourceRange::All ? static_cast<UINT>(-1) : desc.Range.MipLevelCount;
                break;
            case TextureDimension::Cube:
                srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
                srvDesc.TextureCube.MostDetailedMip = desc.Range.BaseMipLevel;
                srvDesc.TextureCube.MipLevels = desc.Range.MipLevelCount == SubresourceRange::All ? static_cast<UINT>(-1) : desc.Range.MipLevelCount;
                break;
            case TextureDimension::CubeArray:
                // https://learn.microsoft.com/zh-cn/windows/win32/api/d3d12/ns-d3d12-d3d12_texcube_array_srv
                srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
                srvDesc.TextureCubeArray.MostDetailedMip = desc.Range.BaseMipLevel;
                srvDesc.TextureCubeArray.MipLevels = desc.Range.MipLevelCount == SubresourceRange::All ? static_cast<UINT>(-1) : desc.Range.MipLevelCount;
                srvDesc.TextureCubeArray.First2DArrayFace = range.BaseArrayLayer;
                srvDesc.TextureCubeArray.NumCubes = range.ArrayLayerCount / 6;
                break;
            default:
                RADRAY_ERR_LOG("d3d12 invalid texture view dimension: {}", desc.Dim);
                return nullptr;
        }
        heapView.GetHeap()->Create(tex->Tex.Get(), srvDesc, heapView.GetStart());
        dxgiFormat = srvDesc.Format;
    } else if (desc.Usage == TextureViewUsage::RenderTarget) {
        {
            auto heap = CpuRtvAlloc.get();
            auto heapViewOpt = heap->Allocate(1);
            if (!heapViewOpt.has_value()) {
                RADRAY_ERR_LOG("CpuDescriptorAllocator::Allocate failed: {}", "cannot allocate RTV descriptor");
                return nullptr;
            }
            heapView = {heap, heapViewOpt.value()};
        }
        D3D12_RENDER_TARGET_VIEW_DESC rtvDesc{};
        rtvDesc.Format = MapType(desc.Format);
        switch (desc.Dim) {
            case TextureDimension::Dim1D:
                rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE1D;
                rtvDesc.Texture1D.MipSlice = desc.Range.BaseMipLevel;
                break;
            case TextureDimension::Dim1DArray:
                rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE1DARRAY;
                rtvDesc.Texture1DArray.MipSlice = desc.Range.BaseMipLevel;
                rtvDesc.Texture1DArray.FirstArraySlice = range.BaseArrayLayer;
                rtvDesc.Texture1DArray.ArraySize = range.ArrayLayerCount;
                break;
            case TextureDimension::Dim2D:
                if (multisampled) {
                    rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
                } else {
                    rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
                    rtvDesc.Texture2D.MipSlice = desc.Range.BaseMipLevel;
                    rtvDesc.Texture2D.PlaneSlice = 0;
                }
                break;
            case TextureDimension::Dim2DArray:
                if (multisampled) {
                    rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY;
                    rtvDesc.Texture2DMSArray.FirstArraySlice = range.BaseArrayLayer;
                    rtvDesc.Texture2DMSArray.ArraySize = range.ArrayLayerCount;
                } else {
                    rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
                    rtvDesc.Texture2DArray.MipSlice = desc.Range.BaseMipLevel;
                    rtvDesc.Texture2DArray.FirstArraySlice = range.BaseArrayLayer;
                    rtvDesc.Texture2DArray.ArraySize = range.ArrayLayerCount;
                    rtvDesc.Texture2DArray.PlaneSlice = 0;
                }
                break;
            case TextureDimension::Dim3D:
                rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D;
                rtvDesc.Texture3D.MipSlice = desc.Range.BaseMipLevel;
                rtvDesc.Texture3D.FirstWSlice = 0;
                rtvDesc.Texture3D.WSize = volumeSlices;
                break;
            default:
                RADRAY_ERR_LOG("d3d12 invalid texture view dimension: {}", desc.Dim);
                return nullptr;
        }
        heapView.GetHeap()->Create(tex->Tex.Get(), rtvDesc, heapView.GetStart());
        dxgiFormat = rtvDesc.Format;
    } else if (IsDepthStencilViewUsage(desc.Usage)) {
        {
            auto heap = CpuDsvAlloc.get();
            auto heapViewOpt = heap->Allocate(1);
            if (!heapViewOpt.has_value()) {
                RADRAY_ERR_LOG("CpuDescriptorAllocator::Allocate failed: {}", "cannot allocate DSV descriptor");
                return nullptr;
            }
            heapView = {heap, heapViewOpt.value()};
        }
        D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
        dsvDesc.Format = MapType(desc.Format);
        dsvDesc.Flags = D3D12_DSV_FLAG_NONE;
        if (IsDepthReadOnly(desc.Usage)) dsvDesc.Flags |= D3D12_DSV_FLAG_READ_ONLY_DEPTH;
        if (IsStencilReadOnly(desc.Usage) && IsStencilFormatDXGI(dsvDesc.Format)) dsvDesc.Flags |= D3D12_DSV_FLAG_READ_ONLY_STENCIL;
        switch (desc.Dim) {
            case TextureDimension::Dim1D:
                dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE1D;
                dsvDesc.Texture1D.MipSlice = desc.Range.BaseMipLevel;
                break;
            case TextureDimension::Dim1DArray:
                dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE1DARRAY;
                dsvDesc.Texture1DArray.MipSlice = desc.Range.BaseMipLevel;
                dsvDesc.Texture1DArray.FirstArraySlice = range.BaseArrayLayer;
                dsvDesc.Texture1DArray.ArraySize = range.ArrayLayerCount;
                break;
            case TextureDimension::Dim2D:
                if (multisampled) {
                    dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
                } else {
                    dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
                    dsvDesc.Texture2D.MipSlice = desc.Range.BaseMipLevel;
                }
                break;
            case TextureDimension::Dim2DArray:
                if (multisampled) {
                    dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY;
                    dsvDesc.Texture2DMSArray.FirstArraySlice = range.BaseArrayLayer;
                    dsvDesc.Texture2DMSArray.ArraySize = range.ArrayLayerCount;
                } else {
                    dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
                    dsvDesc.Texture2DArray.MipSlice = desc.Range.BaseMipLevel;
                    dsvDesc.Texture2DArray.FirstArraySlice = range.BaseArrayLayer;
                    dsvDesc.Texture2DArray.ArraySize = range.ArrayLayerCount;
                }
                break;
            default:
                RADRAY_ERR_LOG("d3d12 invalid texture view dimension: {}", desc.Dim);
                return nullptr;
        }
        heapView.GetHeap()->Create(tex->Tex.Get(), dsvDesc, heapView.GetStart());
        dxgiFormat = dsvDesc.Format;
    } else if (desc.Usage == TextureViewUsage::UnorderedAccess) {
        {
            auto heap = CpuResAlloc.get();
            auto heapViewOpt = heap->Allocate(1);
            if (!heapViewOpt.has_value()) {
                RADRAY_ERR_LOG("CpuDescriptorAllocator::Allocate failed: {}", "cannot allocate UAV descriptor");
                return nullptr;
            }
            heapView = {heap, heapViewOpt.value()};
        }
        D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
        uavDesc.Format = MapShaderResourceType(desc.Format);
        switch (desc.Dim) {
            case TextureDimension::Dim1D:
                uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1D;
                uavDesc.Texture1D.MipSlice = desc.Range.BaseMipLevel;
                break;
            case TextureDimension::Dim1DArray:
                uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1DARRAY;
                uavDesc.Texture1DArray.MipSlice = desc.Range.BaseMipLevel;
                uavDesc.Texture1DArray.FirstArraySlice = range.BaseArrayLayer;
                uavDesc.Texture1DArray.ArraySize = range.ArrayLayerCount;
                break;
            case TextureDimension::Dim2D:
                uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                uavDesc.Texture2D.MipSlice = desc.Range.BaseMipLevel;
                uavDesc.Texture2D.PlaneSlice = 0;
                break;
            case TextureDimension::Dim2DArray:
                uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
                uavDesc.Texture2DArray.MipSlice = desc.Range.BaseMipLevel;
                uavDesc.Texture2DArray.FirstArraySlice = range.BaseArrayLayer;
                uavDesc.Texture2DArray.ArraySize = range.ArrayLayerCount;
                uavDesc.Texture2DArray.PlaneSlice = 0;
                break;
            case TextureDimension::Dim3D:
                uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
                uavDesc.Texture3D.MipSlice = desc.Range.BaseMipLevel;
                uavDesc.Texture3D.FirstWSlice = 0;
                uavDesc.Texture3D.WSize = static_cast<UINT>(-1);
                break;
            default:
                RADRAY_ERR_LOG("d3d12 invalid texture view dimension: {}", desc.Dim);
                return nullptr;
        }
        heapView.GetHeap()->Create(tex->Tex.Get(), uavDesc, heapView.GetStart());
        dxgiFormat = uavDesc.Format;
    } else {
        RADRAY_ERR_LOG("d3d12 invalid texture view usage: {}", desc.Usage);
        return nullptr;
    }
    auto result = make_unique<TextureViewD3D12>(this, tex, std::move(heapView));
    result->Desc = desc;
    result->RawFormat = dxgiFormat;
    return result;
}

// == Device: render pass / framebuffer / shader ==

Nullable<unique_ptr<Shader>> DeviceD3D12::CreateShader(const ShaderDescriptor& desc) noexcept {
    if (IsDeviceLost()) return nullptr;
    return make_unique<Dxil>(desc.Source.begin(), desc.Source.end(), desc.Stages);
}

// == 根签名映射与构建 ==

void DescriptorDirtyRangesD3D12::Add(uint32_t start, uint32_t count) noexcept {
    RADRAY_ASSERT(count != 0 && count <= std::numeric_limits<uint32_t>::max() - start);
    uint32_t end = start + count;
    if (Ranges.empty() || Ranges.back().Start + Ranges.back().Count < start) {
        Ranges.push_back({start, count});
        return;
    }
    if (start >= Ranges.back().Start) {
        auto& last = Ranges.back();
        last.Count = std::max(last.Start + last.Count, end) - last.Start;
        return;
    }
    auto first = Ranges.begin();
    while (first != Ranges.end() && first->Start + first->Count < start) {
        ++first;
    }
    auto last = first;
    while (last != Ranges.end() && last->Start <= end) {
        start = std::min(start, last->Start);
        end = std::max(end, last->Start + last->Count);
        ++last;
    }
    first = Ranges.erase(first, last);
    Ranges.insert(first, {start, end - start});
}

std::optional<DescriptorDirtyRangeD3D12> DescriptorDirtyRangesD3D12::GetCopySpan(std::span<const uint8_t> initialized) const noexcept {
    if (Ranges.empty()) {
        return std::nullopt;
    }
    const uint64_t end = uint64_t{Ranges.back().Start} + Ranges.back().Count;
    const uint64_t start = Ranges.front().Start;
    if (end > initialized.size()) {
        return std::nullopt;
    }
    uint64_t dirtyCount = 0;
    for (const auto& range : Ranges) {
        dirtyCount += range.Count;
    }
    if (Ranges.size() != 1 && Ranges.size() <= 16 && dirtyCount * 2 < end - start) {
        return std::nullopt;
    }
    if (std::any_of(initialized.begin() + start, initialized.begin() + end, [](uint8_t value) { return value == 0; })) {
        return std::nullopt;
    }
    return DescriptorDirtyRangeD3D12{static_cast<uint32_t>(start), static_cast<uint32_t>(end - start)};
}

static D3D12_DESCRIPTOR_RANGE_TYPE MapBindingRange(BindingRegisterClass kind) noexcept {
    switch (kind) {
        case BindingRegisterClass::CBV: return D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
        case BindingRegisterClass::SRV: return D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        case BindingRegisterClass::UAV: return D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        case BindingRegisterClass::Sampler: return D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    }
    Unreachable();
}
static D3D12_ROOT_PARAMETER_TYPE MapRootType(BindingRegisterClass kind) noexcept {
    switch (kind) {
        case BindingRegisterClass::CBV: return D3D12_ROOT_PARAMETER_TYPE_CBV;
        case BindingRegisterClass::SRV: return D3D12_ROOT_PARAMETER_TYPE_SRV;
        case BindingRegisterClass::UAV: return D3D12_ROOT_PARAMETER_TYPE_UAV;
        default: Unreachable();
    }
}
static std::optional<D3D12_SAMPLER_DESC> MakeSamplerD3D12(const SamplerDescriptor& desc, const CD3DX12FeatureSupport& fs) noexcept {
    if (desc.MipLodBias < D3D12_MIP_LOD_BIAS_MIN || desc.MipLodBias > D3D12_MIP_LOD_BIAS_MAX ||
        desc.UnnormalizedCoordinates || (desc.AnisotropyClamp > 1 && desc.MipmapFilter == FilterMode::Nearest && !fs.AnisoFilterWithPointMipSupported()) ||
        (desc.Reduction != SamplerReductionMode::WeightedAverage && fs.TiledResourcesTier() < D3D12_TILED_RESOURCES_TIER_2) ||
        (static_cast<uint32_t>(desc.BorderColor) & 1u)) {
        RADRAY_ERR_LOG("unsupported D3D12 sampler configuration");
        return std::nullopt;
    }
    D3D12_SAMPLER_DESC raw{};
    raw.Filter = MapType(desc.MinFilter, desc.MagFilter, desc.MipmapFilter, desc.Compare.has_value(), desc.AnisotropyClamp);
    if (desc.Reduction != SamplerReductionMode::WeightedAverage) {
        const auto reduction = desc.Reduction == SamplerReductionMode::Min ? D3D12_FILTER_REDUCTION_TYPE_MINIMUM : D3D12_FILTER_REDUCTION_TYPE_MAXIMUM;
        raw.Filter = static_cast<D3D12_FILTER>((static_cast<uint32_t>(raw.Filter) & ~(3u << D3D12_FILTER_REDUCTION_TYPE_SHIFT)) | (reduction << D3D12_FILTER_REDUCTION_TYPE_SHIFT));
    }
    raw.AddressU = MapType(desc.AddressS);
    raw.AddressV = MapType(desc.AddressT);
    raw.AddressW = MapType(desc.AddressR);
    raw.MipLODBias = desc.MipLodBias;
    raw.MaxAnisotropy = std::max(1u, desc.AnisotropyClamp);
    raw.ComparisonFunc = desc.Compare ? MapType(*desc.Compare) : D3D12_COMPARISON_FUNC_NEVER;
    if (desc.BorderColor == SamplerBorderColor::FloatOpaqueWhite) raw.BorderColor[0] = raw.BorderColor[1] = raw.BorderColor[2] = 1;
    raw.BorderColor[3] = desc.BorderColor == SamplerBorderColor::FloatTransparentBlack ? 0.0f : 1.0f;
    raw.MinLOD = desc.LodMin;
    raw.MaxLOD = desc.LodMax;
    return raw;
}

Nullable<unique_ptr<BindingGroupLayout>> DeviceD3D12::CreateBindingGroupLayout(const BindingGroupLayoutDescriptor& desc) noexcept {
    if (IsDeviceLost()) return nullptr;
    auto result = make_unique<BindingGroupLayoutD3D12>();
    result->Device = this;
    result->Bindings.assign(desc.Bindings.begin(), desc.Bindings.end());
    std::sort(result->Bindings.begin(), result->Bindings.end(), [](const auto& a, const auto& b) { return a.BindingId < b.BindingId; });
    result->Entries.resize(result->Bindings.size());
    std::optional<size_t> variableBindingIndex;
    const auto attachTableEntry = [&](size_t index, bool variable) -> bool {
        const auto& binding = result->Bindings[index];
        const auto& native = *binding.D3D12;
        auto& entry = result->Entries[index];
        const auto heap = binding.Kind == BindingKind::Sampler ? D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER : D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        const auto visibility = MapShaderStages(binding.Stages);
        auto table = std::find_if(result->Tables.begin(), result->Tables.end(), [&](const auto& t) { return t.HeapType == heap && t.Visibility == visibility; });
        if (table == result->Tables.end()) {
            result->Tables.emplace_back();
            table = result->Tables.end() - 1;
            table->HeapType = heap;
            table->Visibility = visibility;
        }
        entry.TableIndex = static_cast<uint32_t>(table - result->Tables.begin());
        entry.TableOffset = table->DescriptorCount;
        const bool volatileDescriptors = variable || binding.Flags.HasFlag(BindingFlag::PartiallyBound);
        const D3D12_DESCRIPTOR_RANGE_FLAGS rangeFlags = volatileDescriptors
                                                            ? D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE
                                                            : D3D12_DESCRIPTOR_RANGE_FLAG_NONE;
        if (variable) {
            if (table->HasVariableCount || binding.Count > std::numeric_limits<uint32_t>::max() - table->DescriptorCount) return false;
            table->Ranges.push_back({MapBindingRange(native.RegisterType), std::numeric_limits<UINT>::max(), native.Register, native.Space, rangeFlags, entry.TableOffset});
            table->HasVariableCount = true;
            table->VariableMaxCount = binding.Count;
            result->HasVariableCount = true;
            result->VariableMaxCount = binding.Count;
            return true;
        }
        if (binding.Count > std::numeric_limits<uint32_t>::max() - table->DescriptorCount) return false;
        table->Ranges.push_back({MapBindingRange(native.RegisterType), binding.Count, native.Register, native.Space, rangeFlags, entry.TableOffset});
        table->DescriptorCount += binding.Count;
        return true;
    };
    for (size_t i = 0; i < result->Bindings.size(); ++i) {
        const auto& binding = result->Bindings[i];
        const auto& native = *binding.D3D12;
        const bool variable = binding.Flags.HasFlag(BindingFlag::VariableCount);
        const bool partiallyBound = binding.Flags.HasFlag(BindingFlag::PartiallyBound);
        if ((variable || partiallyBound) && !SupportsDescriptorIndexingD3D12(Features)) return nullptr;
        auto& entry = result->Entries[i];
        entry.Binding = binding.BindingId;
        entry.LogicalKind = binding.Kind;
        entry.Count = binding.Count;
        entry.Flags = binding.Flags;
        entry.Placement = native.Placement;
        entry.Immutable = binding.ImmutableSampler.has_value();
        if (entry.Immutable) continue;
        if (entry.IsRootDescriptor()) {
            entry.RootIndex = static_cast<uint32_t>(result->RootOrder.size());
            result->RootOrder.push_back(static_cast<uint32_t>(i));
            continue;
        }
        if (variable) {
            if (variableBindingIndex.has_value()) return nullptr;
            variableBindingIndex = i;
            continue;
        }
        if (!attachTableEntry(i, false)) return nullptr;
    }
    if (variableBindingIndex.has_value() && !attachTableEntry(*variableBindingIndex, true)) return nullptr;
    return result;
}

Nullable<unique_ptr<PipelineLayout>> DeviceD3D12::CreatePipelineLayout(const PipelineLayoutDescriptor& desc) noexcept {
    if (IsDeviceLost()) return nullptr;
    auto result = make_unique<RootSigD3D12>();
    result->Device = this;
    result->Groups.assign(desc.Groups.begin(), desc.Groups.end());
    result->Pushes.assign(desc.PushConstants.begin(), desc.PushConstants.end());
    vector<D3D12_ROOT_PARAMETER1> parameters;
    vector<D3D12_STATIC_SAMPLER_DESC> samplers;
    uint64_t dwords = 0;
    for (const auto& push : desc.PushConstants) {
        result->PushConstantBindings.push_back({push.PushId, static_cast<uint32_t>(parameters.size())});
        D3D12_ROOT_PARAMETER1 parameter{};
        parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        parameter.Constants = {push.D3D12->Register, push.D3D12->Space, push.Size / 4};
        parameter.ShaderVisibility = MapShaderStages(push.Stages);
        parameters.push_back(parameter);
        dwords += push.Size / 4;
    }
    for (const auto& slot : desc.Groups) {
        auto* group = CastD3D12Object(slot.Layout);
        auto& mapping = result->ParameterGroups.emplace_back();
        mapping.GroupSlot = slot.GroupSlot;
        mapping.Layout = group;
        for (const auto index : group->RootOrder) {
            const auto& binding = group->Bindings[index];
            const auto& native = *binding.D3D12;
            mapping.BufferRoots.push_back(static_cast<uint32_t>(parameters.size()));
            D3D12_ROOT_PARAMETER1 parameter{};
            parameter.ParameterType = MapRootType(native.RegisterType);
            parameter.Descriptor = {native.Register, native.Space, D3D12_ROOT_DESCRIPTOR_FLAG_NONE};
            parameter.ShaderVisibility = MapShaderStages(binding.Stages);
            parameters.push_back(parameter);
            dwords += 2;
        }
        for (const auto& table : group->Tables) {
            mapping.TableRoots.push_back(static_cast<uint32_t>(parameters.size()));
            D3D12_ROOT_PARAMETER1 parameter{};
            parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            parameter.DescriptorTable = {static_cast<uint32_t>(table.Ranges.size()), table.Ranges.data()};
            parameter.ShaderVisibility = table.Visibility;
            parameters.push_back(parameter);
            ++dwords;
        }
        for (const auto& binding : group->Bindings) {
            if (!binding.ImmutableSampler) continue;
            const auto raw = MakeSamplerD3D12(*binding.ImmutableSampler, Features);
            if (!raw) return nullptr;
            D3D12_STATIC_SAMPLER_DESC sampler{};
            sampler.Filter = raw->Filter;
            sampler.AddressU = raw->AddressU;
            sampler.AddressV = raw->AddressV;
            sampler.AddressW = raw->AddressW;
            sampler.MipLODBias = raw->MipLODBias;
            sampler.MaxAnisotropy = raw->MaxAnisotropy;
            sampler.ComparisonFunc = raw->ComparisonFunc;
            sampler.MinLOD = raw->MinLOD;
            sampler.MaxLOD = raw->MaxLOD;
            sampler.BorderColor = binding.ImmutableSampler->BorderColor == SamplerBorderColor::FloatOpaqueWhite ? D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE : binding.ImmutableSampler->BorderColor == SamplerBorderColor::FloatOpaqueBlack ? D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK
                                                                                                                                                                                                                                         : D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
            sampler.ShaderRegister = binding.D3D12->Register;
            sampler.RegisterSpace = binding.D3D12->Space;
            sampler.ShaderVisibility = MapShaderStages(binding.Stages);
            samplers.push_back(sampler);
        }
    }
    if (dwords > 64) {
        RADRAY_ERR_LOG("D3D12 root signature exceeds 64 DWORDs");
        return nullptr;
    }
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC native{};
    native.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    native.Desc_1_1.NumParameters = static_cast<uint32_t>(parameters.size());
    native.Desc_1_1.pParameters = parameters.data();
    native.Desc_1_1.NumStaticSamplers = static_cast<uint32_t>(samplers.size());
    native.Desc_1_1.pStaticSamplers = samplers.data();
    native.Desc_1_1.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
                            D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS | D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS | D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS;
    ComPtr<ID3DBlob> blob, errors;
    auto hr = D3DX12SerializeVersionedRootSignature(&native, Features.HighestRootSignatureVersion(), blob.GetAddressOf(), errors.GetAddressOf());
    if (FAILED(hr)) {
        if (!MarkDeviceLost(hr, "CreatePipelineLayout")) RADRAY_ERR_LOG("root signature serialization failed: {} {}", hr, errors ? std::string_view{static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize()} : std::string_view{});
        return nullptr;
    }
    result->SerializedHash = HashData128(blob->GetBufferPointer(), blob->GetBufferSize());
    hr = Device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(result->RootSignature.GetAddressOf()));
    if (FAILED(hr)) {
        if (!MarkDeviceLost(hr, "CreatePipelineLayout")) RADRAY_ERR_LOG("CreateRootSignature failed: {}", hr);
        return nullptr;
    }
    return result;
}

Nullable<unique_ptr<ShaderParameterSet>> DeviceD3D12::CreateShaderParameterSet(const ShaderParameterSetDescriptor& desc) noexcept {
    if (IsDeviceLost()) return nullptr;
    auto* layout = CastD3D12Object(desc.Layout);
    if (layout->HasVariableCount) {
        if (desc.VariableDescriptorCount == 0 || desc.VariableDescriptorCount > layout->VariableMaxCount) return nullptr;
    } else if (desc.VariableDescriptorCount != 0) {
        return nullptr;
    }
    auto result = make_unique<ShaderParameterSetD3D12>();
    result->Device = this;
    result->Layout = layout;
    result->VariableDescriptorCount = desc.VariableDescriptorCount;
    result->RootBindings.resize(layout->RootOrder.size());
    result->Tables.reserve(layout->Tables.size());
    for (const auto& table : layout->Tables) {
        const uint32_t descriptorCount = table.DescriptorCount + (table.HasVariableCount ? desc.VariableDescriptorCount : 0u);
        auto& storage = result->Tables.emplace_back();
        auto* cpuAllocator = table.HeapType == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ? CpuSamplerAlloc.get() : CpuResAlloc.get();
        const auto cpu = cpuAllocator->Allocate(descriptorCount);
        if (!cpu) return nullptr;
        storage.Mirror = CpuDescriptorHeapViewRAII{cpuAllocator, *cpu};
        if (table.HeapType == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
            storage.SamplerIds.resize(descriptorCount, 0);
        } else {
            const auto gpu = GpuResHeap->Allocate(descriptorCount);
            if (!gpu) return nullptr;
            storage.Descriptors = GpuDescriptorHeapViewRAII{GpuResHeap.get(), *gpu};
        }
        storage.InitializedSlots.resize(descriptorCount, 0);
    }
    return result;
}

// == parameter descriptor 写入 ==

struct ResolvedShaderBufferBindingD3D12 {
    BufferD3D12* Buffer;
    uint64_t Offset;
    uint64_t Size;
};

static ResolvedShaderBufferBindingD3D12 ResolveShaderBufferBindingD3D12(
    const ShaderBufferBinding& binding) noexcept {
    auto* buffer = CastD3D12Object(binding.Target);
    const uint64_t size = binding.Range.Size == BufferRange::All()
                              ? buffer->ReqSize - binding.Range.Offset
                              : binding.Range.Size;
    return {buffer, binding.Range.Offset, size};
}

// Only ever called for table bindings: a root descriptor carries no descriptor, it takes a GPU
// virtual address at command time.
static void WriteShaderParameterValueD3D12(
    CpuDescriptorHeapViewRAII& descriptors,
    BindingKind kind,
    uint32_t descriptorIndex,
    const ShaderParameterValue& value) noexcept {
    switch (kind) {
        case BindingKind::CBuffer: {
            const ShaderBufferBinding& binding = std::get<ShaderBufferBinding>(value);
            const auto resolved = ResolveShaderBufferBindingD3D12(binding);
            D3D12_CONSTANT_BUFFER_VIEW_DESC desc{};
            desc.BufferLocation = resolved.Buffer->GpuAddr + resolved.Offset;
            desc.SizeInBytes = static_cast<UINT>(Align(
                resolved.Size,
                uint64_t{D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT}));
            descriptors.GetHeap()->Create(
                desc,
                descriptors.GetStart() + descriptorIndex);
            return;
        }
        case BindingKind::StructuredBuffer:
        case BindingKind::RWStructuredBuffer:
        case BindingKind::RawBuffer:
        case BindingKind::RWRawBuffer: {
            const ShaderBufferBinding& binding = std::get<ShaderBufferBinding>(value);
            const auto resolved = ResolveShaderBufferBindingD3D12(binding);
            const uint64_t elementSize =
                binding.StructureByteStride == 0 ? 4 : binding.StructureByteStride;
            if (!IsWritableBinding(kind)) {
                D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
                desc.Format = binding.StructureByteStride == 0
                                  ? DXGI_FORMAT_R32_TYPELESS
                                  : DXGI_FORMAT_UNKNOWN;
                desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                desc.Buffer.FirstElement = resolved.Offset / elementSize;
                desc.Buffer.NumElements = static_cast<UINT>(resolved.Size / elementSize);
                desc.Buffer.StructureByteStride = binding.StructureByteStride;
                desc.Buffer.Flags = binding.StructureByteStride == 0
                                        ? D3D12_BUFFER_SRV_FLAG_RAW
                                        : D3D12_BUFFER_SRV_FLAG_NONE;
                descriptors.GetHeap()->Create(
                    resolved.Buffer->Buf.Get(),
                    desc,
                    descriptors.GetStart() + descriptorIndex);
            } else {
                D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
                desc.Format = binding.StructureByteStride == 0
                                  ? DXGI_FORMAT_R32_TYPELESS
                                  : DXGI_FORMAT_UNKNOWN;
                desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                desc.Buffer.FirstElement = resolved.Offset / elementSize;
                desc.Buffer.NumElements = static_cast<UINT>(resolved.Size / elementSize);
                desc.Buffer.StructureByteStride = binding.StructureByteStride;
                desc.Buffer.CounterOffsetInBytes = 0;
                desc.Buffer.Flags = binding.StructureByteStride == 0
                                        ? D3D12_BUFFER_UAV_FLAG_RAW
                                        : D3D12_BUFFER_UAV_FLAG_NONE;
                descriptors.GetHeap()->Create(
                    resolved.Buffer->Buf.Get(),
                    desc,
                    descriptors.GetStart() + descriptorIndex);
            }
            return;
        }
        case BindingKind::TypedBuffer:
        case BindingKind::RWTypedBuffer: {
            const ShaderTexelBufferBinding& binding =
                std::get<ShaderTexelBufferBinding>(value);
            ShaderBufferBinding bufferBinding{binding.Target, binding.Range, 0};
            const auto resolved = ResolveShaderBufferBindingD3D12(bufferBinding);
            const uint32_t elementSize = GetTextureFormatBytesPerPixel(binding.Format);
            if (!IsWritableBinding(kind)) {
                D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
                desc.Format = MapType(binding.Format);
                desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                desc.Buffer.FirstElement = resolved.Offset / elementSize;
                desc.Buffer.NumElements = static_cast<UINT>(resolved.Size / elementSize);
                desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
                descriptors.GetHeap()->Create(
                    resolved.Buffer->Buf.Get(),
                    desc,
                    descriptors.GetStart() + descriptorIndex);
            } else {
                D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
                desc.Format = MapType(binding.Format);
                desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                desc.Buffer.FirstElement = resolved.Offset / elementSize;
                desc.Buffer.NumElements = static_cast<UINT>(resolved.Size / elementSize);
                desc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;
                descriptors.GetHeap()->Create(
                    resolved.Buffer->Buf.Get(),
                    desc,
                    descriptors.GetStart() + descriptorIndex);
            }
            return;
        }
        case BindingKind::Texture:
        case BindingKind::RWTexture: {
            auto* view = CastD3D12Object(std::get<TextureView*>(value));
            view->HeapView.CopyTo(0, 1, descriptors, descriptorIndex);
            return;
        }
        case BindingKind::Sampler: {
            auto* sampler = CastD3D12Object(std::get<Sampler*>(value));
            sampler->SamplerView.CopyTo(0, 1, descriptors, descriptorIndex);
            return;
        }
    }
}

ShaderParameterSetD3D12::~ShaderParameterSetD3D12() noexcept { Destroy(); }

bool ShaderParameterSetD3D12::IsValid() const noexcept {
    return Device != nullptr && Layout != nullptr;
}

void ShaderParameterSetD3D12::Destroy() noexcept {
    if (!Device) return;
    std::lock_guard lock{Device->SamplerTableMutex};
    for (auto& storage : Tables) ReleaseSamplerTableLocked(storage);
    Tables.clear();
    CopySources.clear();
    CopyDestinations.clear();
    CopyCounts.clear();
    RootBindings.clear();
    Layout = nullptr;
    Device = nullptr;
}

void ShaderParameterSetD3D12::ReleaseSamplerTableLocked(DescriptorTableStorageD3D12& storage) noexcept {
    if (!storage.SharedTable) return;
    auto entry = *storage.SharedTable;
    storage.SharedTable.reset();
    RADRAY_PROFILE_COUNTER_DEC(Device->SamplerTableOwnerRefs);
    RADRAY_PROFILE_PLOT("RadRay.D3D12.SamplerTables.OwnerRefs", static_cast<int64_t>(Device->SamplerTableOwnerRefs));
    if (--entry->second.Owners == 0) {
        Device->SamplerTables.erase(entry);
        RADRAY_PROFILE_COUNTER_INC(Device->SamplerTableReleases);
        RADRAY_PROFILE_PLOT("RadRay.D3D12.SamplerTables.Releases", static_cast<int64_t>(Device->SamplerTableReleases));
        RADRAY_PROFILE_PLOT("RadRay.D3D12.SamplerTables.Entries", static_cast<int64_t>(Device->SamplerTables.size()));
    }
}

bool ShaderParameterSetD3D12::FlushSamplerTable(DescriptorTableStorageD3D12& storage) noexcept {
    std::lock_guard lock{Device->SamplerTableMutex};
    if (storage.SharedTable && (*storage.SharedTable)->first == storage.SamplerIds) return true;
    ReleaseSamplerTableLocked(storage);
    auto& cache = Device->SamplerTables;
    auto entry = cache.find(storage.SamplerIds);
    if (entry == cache.end()) {
        RADRAY_PROFILE_COUNTER_INC(Device->SamplerTableMisses);
        RADRAY_PROFILE_PLOT("RadRay.D3D12.SamplerTables.Misses", static_cast<int64_t>(Device->SamplerTableMisses));
        auto* heap = Device->GpuSamplerHeap.get();
        const auto count = static_cast<uint32_t>(storage.SamplerIds.size());
        const auto allocation = heap->Allocate(count);
        if (!allocation) return false;
        GpuDescriptorHeapViewRAII descriptors{heap, *allocation};
        // Zero IDs denote unwritten elements. D3D12 forbids copying an uninitialized descriptor.
        for (uint32_t i = 0; i < count;) {
            const auto start = i;
            while (i < count && storage.SamplerIds[i]) ++i;
            if (i != start) storage.Mirror.CopyTo(start, i - start, descriptors, start);
            if (i < count) ++i;
        }
        entry = cache.emplace(storage.SamplerIds, SamplerTableD3D12{std::move(descriptors)}).first;
        RADRAY_PROFILE_COUNTER_INC(Device->SamplerTableCreates);
        RADRAY_PROFILE_PLOT("RadRay.D3D12.SamplerTables.Creates", static_cast<int64_t>(Device->SamplerTableCreates));
        RADRAY_PROFILE_PLOT("RadRay.D3D12.SamplerTables.Entries", static_cast<int64_t>(cache.size()));
    } else {
        RADRAY_PROFILE_COUNTER_INC(Device->SamplerTableHits);
        RADRAY_PROFILE_PLOT("RadRay.D3D12.SamplerTables.Hits", static_cast<int64_t>(Device->SamplerTableHits));
    }
    ++entry->second.Owners;
    RADRAY_PROFILE_COUNTER_INC(Device->SamplerTableOwnerRefs);
    RADRAY_PROFILE_PLOT("RadRay.D3D12.SamplerTables.OwnerRefs", static_cast<int64_t>(Device->SamplerTableOwnerRefs));
    storage.SharedTable = entry;
    return true;
}

void ShaderParameterSetD3D12::ResetBindingsForReuse() noexcept {
    std::lock_guard lock{Device->SamplerTableMutex};
    for (auto& storage : Tables) {
        ReleaseSamplerTableLocked(storage);
        std::fill(storage.SamplerIds.begin(), storage.SamplerIds.end(), 0);
        std::fill(storage.InitializedSlots.begin(), storage.InitializedSlots.end(), 0);
        storage.Dirty.Ranges.clear();
    }
    std::fill(RootBindings.begin(), RootBindings.end(), 0);
}

bool ShaderParameterSetD3D12::Set(uint32_t bindingId, uint32_t arrayElement, ShaderParameterValue value) noexcept {
    if (const auto* texel = std::get_if<ShaderTexelBufferBinding>(&value); texel && !GetTextureFormatBytesPerPixel(texel->Format)) return false;
    const auto entry = std::find_if(Layout->Entries.begin(), Layout->Entries.end(), [&](const auto& e) { return e.Binding == bindingId; });
    const uint32_t limit = entry == Layout->Entries.end()
                               ? 0u
                               : (entry->Flags.HasFlag(BindingFlag::VariableCount) ? VariableDescriptorCount : entry->Count);
    if (entry == Layout->Entries.end() || entry->Immutable || arrayElement >= limit) return false;
    if (entry->IsRootDescriptor()) {
        const auto& buffer = std::get<ShaderBufferBinding>(value);
        RootBindings[entry->RootIndex] = CastD3D12Object(buffer.Target)->GpuAddr + buffer.Range.Offset;
    } else {
        auto& storage = Tables[entry->TableIndex];
        const auto offset = entry->TableOffset + arrayElement;
        WriteShaderParameterValueD3D12(storage.Mirror, entry->LogicalKind, offset, value);
        if (!storage.SamplerIds.empty()) storage.SamplerIds[offset] = CastD3D12Object(std::get<Sampler*>(value))->SamplerId;
        storage.InitializedSlots[offset] = 1;
        storage.Dirty.Add(offset);
    }
    return true;
}

bool ShaderParameterSetD3D12::FlushWrites() noexcept {
    for (auto& storage : Tables) {
        if (storage.Dirty.Ranges.empty()) {
            continue;
        }
        if (!storage.SamplerIds.empty()) {
            if (!FlushSamplerTable(storage)) return false;
            storage.Dirty.Ranges.clear();
            continue;
        }
        const auto span = storage.Dirty.GetCopySpan(storage.InitializedSlots);
        if (span.has_value()) {
            storage.Mirror.CopyTo(span->Start, span->Count, storage.Descriptors, span->Start);
        } else {
            CopySources.clear();
            CopyDestinations.clear();
            CopyCounts.clear();
            for (const auto& range : storage.Dirty.Ranges) {
                CopySources.push_back(storage.Mirror.GetHeap()->HandleCpu(storage.Mirror.GetStart() + range.Start));
                CopyDestinations.push_back(storage.Descriptors.GetHeap()->HandleCpu(storage.Descriptors.GetStart() + range.Start));
                CopyCounts.push_back(range.Count);
            }
            Device->Device->CopyDescriptors(static_cast<UINT>(CopyCounts.size()), CopyDestinations.data(), CopyCounts.data(),
                                            static_cast<UINT>(CopyCounts.size()), CopySources.data(), CopyCounts.data(), storage.Mirror.GetHeap()->GetHeapType());
        }
        storage.Dirty.Ranges.clear();
    }
    return true;
}

// == Device: PSO / sampler / fence ==

namespace {
// The driver blob is opaque. Check our envelope before giving it to the D3D12 debug layer.
struct LibraryHeader {
    uint64_t Magic{0x3142494c525244ull}, Adapter, Driver, Size, Checksum;
};
static_assert(sizeof(LibraryHeader) == 5 * sizeof(uint64_t));
}  // namespace

PipelineCacheD3D12::PipelineCacheD3D12(uint64_t adapter, uint64_t driver) noexcept : Adapter(adapter), Driver(driver) {}
bool PipelineCacheD3D12::IsValid() const noexcept { return Live; }
void PipelineCacheD3D12::Destroy() noexcept {
    Library.Reset();
    InitialData.clear();
    Live = false;
}
vector<byte> PipelineCacheD3D12::GetData() const noexcept {
    std::lock_guard lock{Mutex};
    if (!Library) return {};
    const auto size = Library->GetSerializedSize();
    if (!size || size > std::numeric_limits<size_t>::max() - sizeof(LibraryHeader)) return {};
    vector<byte> bytes(sizeof(LibraryHeader) + size);
    auto* blob = bytes.data() + sizeof(LibraryHeader);
    if (FAILED(Library->Serialize(blob, size))) return {};
    const LibraryHeader header{.Adapter = Adapter, .Driver = Driver, .Size = size, .Checksum = HashData64(blob, size)};
    std::memcpy(bytes.data(), &header, sizeof(header));
    RADRAY_PROFILE_PLOT("RadRay.D3D12.PipelineLibrary.SerializedBytes", static_cast<int64_t>(bytes.size()));
    return bytes;
}

Nullable<unique_ptr<PipelineCache>> DeviceD3D12::CreatePipelineCache(std::span<const byte> initialData) noexcept {
    if (IsDeviceLost()) return nullptr;
    DXGI_ADAPTER_DESC1 adapter{};
    DxgiAdapter->GetDesc1(&adapter);
    const array identity{adapter.VendorId, adapter.DeviceId, adapter.SubSysId, adapter.Revision};
    LARGE_INTEGER version{};
    DxgiAdapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &version);
    auto cache = make_unique<PipelineCacheD3D12>(HashData64(identity.data(), sizeof(identity)), static_cast<uint64_t>(version.QuadPart));
    ComPtr<ID3D12Device1> device;
    D3D12_FEATURE_DATA_SHADER_CACHE support{};
    if (FAILED(Device.As(&device)) || FAILED(Device->CheckFeatureSupport(D3D12_FEATURE_SHADER_CACHE, &support, sizeof(support))) ||
        !(support.SupportFlags & D3D12_SHADER_CACHE_SUPPORT_LIBRARY)) {
        return cache;
    }
    LibraryHeader header{};
    if (initialData.size() > sizeof(header)) {
        std::memcpy(&header, initialData.data(), sizeof(header));
        auto blob = initialData.subspan(sizeof(header));
        if (header.Magic == LibraryHeader{}.Magic && header.Adapter == cache->Adapter && header.Driver == cache->Driver &&
            header.Size == blob.size() && header.Checksum == HashData64(blob.data(), blob.size()))
            cache->InitialData.assign(blob.begin(), blob.end());
    }
    if (!cache->InitialData.empty() &&
        SUCCEEDED(device->CreatePipelineLibrary(cache->InitialData.data(), cache->InitialData.size(), IID_PPV_ARGS(cache->Library.GetAddressOf()))))
        return cache;
    cache->InitialData.clear();
    device->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(cache->Library.ReleaseAndGetAddressOf()));
    return cache;
}

// Only content that affects the native PSO enters its library name. Never serialize
// pointer values or struct padding: imported libraries must also hit in another process.
static wstring GraphicsLibraryName(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& pso, const Hash128& layout, LineRasterizationMode lineMode) {
    vector<uint64_t> fields;
    const auto add = [&](auto... values) { (fields.push_back(static_cast<uint64_t>(values)), ...); };
    add(HashData64(layout.Bytes.data(), layout.Bytes.size()), HashData64(pso.VS.pShaderBytecode, pso.VS.BytecodeLength),
        HashData64(pso.PS.pShaderBytecode, pso.PS.BytecodeLength), pso.SampleMask, pso.IBStripCutValue, pso.PrimitiveTopologyType,
        pso.NumRenderTargets, pso.DSVFormat, pso.SampleDesc.Count, pso.SampleDesc.Quality, pso.BlendState.AlphaToCoverageEnable, pso.BlendState.IndependentBlendEnable);
    for (UINT i = 0; i < pso.NumRenderTargets; ++i) {
        const auto& rt = pso.BlendState.RenderTarget[i];
        add(pso.RTVFormats[i], rt.BlendEnable, rt.LogicOpEnable, rt.SrcBlend, rt.DestBlend, rt.BlendOp, rt.SrcBlendAlpha,
            rt.DestBlendAlpha, rt.BlendOpAlpha, rt.LogicOp, rt.RenderTargetWriteMask);
    }
    const auto& rs = pso.RasterizerState;
    add(rs.FillMode, rs.CullMode, rs.FrontCounterClockwise, rs.DepthBias, std::bit_cast<uint32_t>(rs.DepthBiasClamp),
        std::bit_cast<uint32_t>(rs.SlopeScaledDepthBias), rs.DepthClipEnable, rs.MultisampleEnable, rs.AntialiasedLineEnable, rs.ForcedSampleCount, rs.ConservativeRaster);
    const auto& ds = pso.DepthStencilState;
    add(ds.DepthEnable, ds.DepthWriteMask, ds.DepthFunc, ds.StencilEnable, ds.StencilReadMask, ds.StencilWriteMask);
    for (const auto& face : {ds.FrontFace, ds.BackFace}) add(face.StencilFailOp, face.StencilDepthFailOp, face.StencilPassOp, face.StencilFunc);
    for (UINT i = 0; i < pso.InputLayout.NumElements; ++i) {
        const auto& e = pso.InputLayout.pInputElementDescs[i];
        const std::string_view semantic{e.SemanticName};
        add(HashData64(semantic.data(), semantic.size()), e.SemanticIndex, e.Format, e.InputSlot, e.AlignedByteOffset, e.InputSlotClass, e.InstanceDataStepRate);
    }
    add(lineMode);
    return *ToWideChar("g" + HashData128(fields.data(), fields.size() * sizeof(uint64_t)).ToHex());
}

Nullable<unique_ptr<GraphicsPipelineState>> DeviceD3D12::CreateGraphicsPipelineState(const GraphicsPipelineStateDescriptor& desc) noexcept {
    if (IsDeviceLost()) return nullptr;
    const auto lineMode = desc.Primitive.LineRasterization;
    if (lineMode == LineRasterizationMode::RectangularNarrow && !SupportsNarrowQuadrilateralLinesD3D12(Device.Get(), Features)) return nullptr;
    const auto fillMode = MapType(desc.Primitive.Poly);
    if (!fillMode) return nullptr;
    auto [topoClass, topo] = MapType(desc.Primitive.Topology);
    vector<D3D12_INPUT_ELEMENT_DESC> inputElements;
    inputElements.reserve(desc.VertexInput.Attributes.size());
    // D3D12_INPUT_ELEMENT_DESC::SemanticName 需要 null 结尾的 string, string_view 不能保证是 \0 结尾
    vector<string> semanticNames;
    semanticNames.reserve(desc.VertexInput.Attributes.size());
    std::array<std::optional<uint32_t>, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> vertexStrides{};
    for (const VertexBufferLayout& buffer : desc.VertexInput.Buffers) {
        if (buffer.Binding >= vertexStrides.size()) return nullptr;
        vertexStrides[buffer.Binding] = buffer.ArrayStride;
    }
    for (const VertexAttribute& attribute : desc.VertexInput.Attributes) {
        const auto buffer = std::ranges::find(
            desc.VertexInput.Buffers,
            attribute.BufferBinding,
            &VertexBufferLayout::Binding);
        if (buffer == desc.VertexInput.Buffers.end()) return nullptr;
        const D3D12_INPUT_CLASSIFICATION inputClass = MapType(buffer->StepMode);
        const string& semanticName = semanticNames.emplace_back(attribute.Semantic);
        auto& inputElement = inputElements.emplace_back(D3D12_INPUT_ELEMENT_DESC{});
        inputElement.SemanticName = semanticName.c_str();
        inputElement.SemanticIndex = attribute.SemanticIndex;
        inputElement.Format = MapType(attribute.Format);
        inputElement.InputSlot = attribute.BufferBinding;
        inputElement.AlignedByteOffset = attribute.Offset;
        inputElement.InputSlotClass = inputClass;
        inputElement.InstanceDataStepRate = inputClass == D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA ? 1 : 0;
    }
    DepthBiasState depBias;
    if (desc.DepthStencil.has_value()) {
        depBias = desc.DepthStencil.value().DepthBias;
    } else {
        depBias = DepthBiasState{0, 0, 0};
    }
    D3D12_RASTERIZER_DESC rawRaster{};
    rawRaster.FillMode = *fillMode;
    rawRaster.CullMode = MapType(desc.Primitive.Cull);
    rawRaster.FrontCounterClockwise = desc.Primitive.FaceClockwise == FrontFace::CCW;
    rawRaster.DepthBias = depBias.Constant;
    rawRaster.DepthBiasClamp = depBias.Clamp;
    rawRaster.SlopeScaledDepthBias = depBias.SlopScale;
    rawRaster.DepthClipEnable = !desc.Primitive.UnclippedDepth;
    rawRaster.MultisampleEnable = desc.MultiSample.Count > 1;
    rawRaster.AntialiasedLineEnable = false;
    rawRaster.ForcedSampleCount = 0;
    rawRaster.ConservativeRaster = desc.Primitive.Conservative ? D3D12_CONSERVATIVE_RASTERIZATION_MODE_ON : D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
    D3D12_BLEND_DESC rawBlend{};
    rawBlend.AlphaToCoverageEnable = desc.MultiSample.AlphaToCoverageEnable;
    rawBlend.IndependentBlendEnable = desc.ColorTargets.size() > 1;
    for (size_t i = 0; i < ArrayLength(rawBlend.RenderTarget); i++) {
        D3D12_RENDER_TARGET_BLEND_DESC& rtb = rawBlend.RenderTarget[i];
        if (i < desc.ColorTargets.size()) {
            const ColorTargetState& ct = desc.ColorTargets[i];
            rtb.BlendEnable = ct.Blend.has_value();
            if (ct.Blend.has_value()) {
                const auto& ctBlend = ct.Blend.value();
                rtb.SrcBlend = MapBlendColor(ctBlend.Color.Src);
                rtb.DestBlend = MapBlendColor(ctBlend.Color.Dst);
                rtb.BlendOp = MapType(ctBlend.Color.Op);
                rtb.SrcBlendAlpha = MapBlendAlpha(ctBlend.Alpha.Src);
                rtb.DestBlendAlpha = MapBlendAlpha(ctBlend.Alpha.Dst);
                rtb.BlendOpAlpha = MapType(ctBlend.Alpha.Op);
            }
            rtb.RenderTargetWriteMask = static_cast<uint8_t>(ct.WriteMask.value());
        } else {
            rtb.BlendEnable = false;
            rtb.LogicOpEnable = false;
            rtb.LogicOp = D3D12_LOGIC_OP_CLEAR;
            rtb.RenderTargetWriteMask = 0;
        }
    }
    D3D12_DEPTH_STENCIL_DESC dsDesc{};
    if (desc.DepthStencil.has_value()) {
        const auto& ds = desc.DepthStencil.value();
        const bool hardwareDepthEnable = ds.DepthTestEnable || ds.DepthWriteEnable;
        dsDesc.DepthEnable = hardwareDepthEnable;
        dsDesc.DepthWriteMask = ds.DepthWriteEnable ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
        dsDesc.DepthFunc = ds.DepthTestEnable ? MapType(ds.DepthCompare) : D3D12_COMPARISON_FUNC_ALWAYS;
        dsDesc.StencilEnable = ds.Stencil.has_value();
        if (ds.Stencil.has_value()) {
            const auto& s = ds.Stencil.value();
            auto ToDsd = [](StencilFaceState v) noexcept {
                D3D12_DEPTH_STENCILOP_DESC result{};
                result.StencilFailOp = MapType(v.FailOp);
                result.StencilDepthFailOp = MapType(v.DepthFailOp);
                result.StencilPassOp = MapType(v.PassOp);
                result.StencilFunc = MapType(v.Compare);
                return result;
            };
            dsDesc.StencilReadMask = (UINT8)s.ReadMask;
            dsDesc.StencilWriteMask = (UINT8)s.WriteMask;
            dsDesc.FrontFace = ToDsd(s.Front);
            dsDesc.BackFace = ToDsd(s.Back);
        }
    } else {
        dsDesc.DepthEnable = false;
        dsDesc.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        dsDesc.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        dsDesc.StencilEnable = false;
        dsDesc.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
        dsDesc.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;
        dsDesc.FrontFace.StencilFailOp = D3D12_STENCIL_OP_KEEP;
        dsDesc.FrontFace.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
        dsDesc.FrontFace.StencilPassOp = D3D12_STENCIL_OP_KEEP;
        dsDesc.FrontFace.StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        dsDesc.BackFace = dsDesc.FrontFace;
    }
    DXGI_SAMPLE_DESC sampleDesc{desc.MultiSample.Count, 0};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC rawPsoDesc{};
    rawPsoDesc.pRootSignature = CastD3D12Object(desc.PipelineLayout)->GetNative();
    rawPsoDesc.VS = desc.VS ? CastD3D12Object(desc.VS->Target)->ToByteCode() : D3D12_SHADER_BYTECODE{};
    rawPsoDesc.PS = desc.PS ? CastD3D12Object(desc.PS->Target)->ToByteCode() : D3D12_SHADER_BYTECODE{};
    rawPsoDesc.DS = D3D12_SHADER_BYTECODE{};
    rawPsoDesc.HS = D3D12_SHADER_BYTECODE{};
    rawPsoDesc.GS = D3D12_SHADER_BYTECODE{};
    rawPsoDesc.StreamOutput = D3D12_STREAM_OUTPUT_DESC{};
    rawPsoDesc.BlendState = rawBlend;
    rawPsoDesc.SampleMask = (UINT)desc.MultiSample.Mask;
    rawPsoDesc.RasterizerState = rawRaster;
    rawPsoDesc.DepthStencilState = dsDesc;
    rawPsoDesc.InputLayout = {inputElements.data(), static_cast<uint32_t>(inputElements.size())};
    rawPsoDesc.IBStripCutValue = desc.Primitive.StripIndexFormat.has_value() ? MapType(desc.Primitive.StripIndexFormat.value()) : D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
    rawPsoDesc.PrimitiveTopologyType = topoClass;
    rawPsoDesc.NumRenderTargets = std::min(static_cast<uint32_t>(desc.ColorTargets.size()), (uint32_t)D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT);
    for (size_t i = 0; i < rawPsoDesc.NumRenderTargets; i++) {
        rawPsoDesc.RTVFormats[i] = i < desc.ColorTargets.size() ? MapType(desc.ColorTargets[i].Format) : DXGI_FORMAT_UNKNOWN;
    }
    rawPsoDesc.DSVFormat = desc.DepthStencil.has_value() ? MapType(desc.DepthStencil.value().Format) : DXGI_FORMAT_UNKNOWN;
    rawPsoDesc.SampleDesc = sampleDesc;
    rawPsoDesc.NodeMask = 0;
    rawPsoDesc.CachedPSO = D3D12_CACHED_PIPELINE_STATE{};
    rawPsoDesc.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
    std::optional<CD3DX12_PIPELINE_STATE_STREAM5> stream;
    D3D12_PIPELINE_STATE_STREAM_DESC streamDesc{};
    if (lineMode == LineRasterizationMode::RectangularNarrow) {
        stream.emplace(rawPsoDesc);
        static_cast<CD3DX12_RASTERIZER_DESC2&>(stream->RasterizerState).LineRasterizationMode = D3D12_LINE_RASTERIZATION_MODE_QUADRILATERAL_NARROW;
        streamDesc = {sizeof(*stream), &*stream};
    }
    ComPtr<ID3D12PipelineState> pso;
    auto* cache = static_cast<PipelineCacheD3D12*>(desc.Cache.Get());
    wstring name;
    std::unique_lock<std::mutex> cacheLock;
    if (cache && cache->Library) {
        name = GraphicsLibraryName(rawPsoDesc, CastD3D12Object(desc.PipelineLayout)->SerializedHash, lineMode);
        cacheLock = std::unique_lock{cache->Mutex};
        if (stream)
            cache->Library->LoadPipeline(name.c_str(), &streamDesc, IID_PPV_ARGS(pso.GetAddressOf()));
        else
            cache->Library->LoadGraphicsPipeline(name.c_str(), &rawPsoDesc, IID_PPV_ARGS(pso.GetAddressOf()));
        RADRAY_PROFILE_COUNTER_INC(cache->PipelineLoadAttempts);
        if (pso) RADRAY_PROFILE_COUNTER_INC(cache->PipelineLoadHits);
        RADRAY_PROFILE_PLOT("RadRay.D3D12.PipelineLibrary.LoadAttempts", static_cast<int64_t>(cache->PipelineLoadAttempts));
        RADRAY_PROFILE_PLOT("RadRay.D3D12.PipelineLibrary.LoadHits", static_cast<int64_t>(cache->PipelineLoadHits));
    }
    if (!pso) {
        HRESULT hr;
        if (stream) {
            ComPtr<ID3D12Device2> device2;
            if (FAILED(Device.As(&device2))) return nullptr;
            hr = device2->CreatePipelineState(&streamDesc, IID_PPV_ARGS(pso.GetAddressOf()));
        } else {
            hr = Device->CreateGraphicsPipelineState(&rawPsoDesc, IID_PPV_ARGS(pso.GetAddressOf()));
        }
        if (FAILED(hr)) {
            if (!MarkDeviceLost(hr, "CreateGraphicsPipelineState")) RADRAY_ERR_LOG("ID3D12Device::CreateGraphicsPipelineState failed: {} {}", GetErrorName(hr), hr);
            return nullptr;
        }
        if (!name.empty()) {
            cache->Library->StorePipeline(name.c_str(), pso.Get());
            RADRAY_PROFILE_COUNTER_INC(cache->PipelineStores);
            RADRAY_PROFILE_PLOT("RadRay.D3D12.PipelineLibrary.Stores", static_cast<int64_t>(cache->PipelineStores));
        }
    }
    auto result = make_unique<GraphicsPsoD3D12>(
        this,
        CastD3D12Object(desc.PipelineLayout),
        std::move(pso),
        vertexStrides,
        topo);
    return result;
}

Nullable<unique_ptr<ComputePipelineState>> DeviceD3D12::CreateComputePipelineState(const ComputePipelineStateDescriptor& desc) noexcept {
    if (IsDeviceLost()) return nullptr;
    D3D12_COMPUTE_PIPELINE_STATE_DESC rawPsoDesc{};
    rawPsoDesc.pRootSignature = CastD3D12Object(desc.PipelineLayout)->GetNative();
    rawPsoDesc.CS = CastD3D12Object(desc.CS.Target)->ToByteCode();
    rawPsoDesc.NodeMask = 0;
    rawPsoDesc.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
    ComPtr<ID3D12PipelineState> pso;
    auto* cache = static_cast<PipelineCacheD3D12*>(desc.Cache.Get());
    wstring name;
    std::unique_lock<std::mutex> cacheLock;
    if (cache && cache->Library) {
        const auto& layout = CastD3D12Object(desc.PipelineLayout)->SerializedHash;
        name = *ToWideChar("c" + layout.ToHex() + HashData128(rawPsoDesc.CS.pShaderBytecode, rawPsoDesc.CS.BytecodeLength).ToHex());
        cacheLock = std::unique_lock{cache->Mutex};
        cache->Library->LoadComputePipeline(name.c_str(), &rawPsoDesc, IID_PPV_ARGS(pso.GetAddressOf()));
        RADRAY_PROFILE_COUNTER_INC(cache->PipelineLoadAttempts);
        if (pso) RADRAY_PROFILE_COUNTER_INC(cache->PipelineLoadHits);
        RADRAY_PROFILE_PLOT("RadRay.D3D12.PipelineLibrary.LoadAttempts", static_cast<int64_t>(cache->PipelineLoadAttempts));
        RADRAY_PROFILE_PLOT("RadRay.D3D12.PipelineLibrary.LoadHits", static_cast<int64_t>(cache->PipelineLoadHits));
    }
    if (!pso) {
        if (HRESULT hr = Device->CreateComputePipelineState(&rawPsoDesc, IID_PPV_ARGS(pso.GetAddressOf())); FAILED(hr)) {
            if (!MarkDeviceLost(hr, "CreateComputePipelineState")) RADRAY_ERR_LOG("ID3D12Device::CreateComputePipelineState failed: {} {}", GetErrorName(hr), hr);
            return nullptr;
        }
        if (!name.empty()) {
            cache->Library->StorePipeline(name.c_str(), pso.Get());
            RADRAY_PROFILE_COUNTER_INC(cache->PipelineStores);
            RADRAY_PROFILE_PLOT("RadRay.D3D12.PipelineLibrary.Stores", static_cast<int64_t>(cache->PipelineStores));
        }
    }
    return make_unique<ComputePsoD3D12>(
        this,
        CastD3D12Object(desc.PipelineLayout),
        std::move(pso));
}

Nullable<unique_ptr<Sampler>> DeviceD3D12::CreateSampler(const SamplerDescriptor& desc) noexcept {
    if (IsDeviceLost()) return nullptr;
    const auto raw = MakeSamplerD3D12(desc, Features);
    if (!raw) return nullptr;
    const auto& rawDesc = *raw;
    auto alloc = this->CpuSamplerAlloc.get();
    CpuDescriptorHeapViewRAII heapView{};
    {
        auto opt = alloc->Allocate(1);
        if (!opt.has_value()) {
            RADRAY_ERR_LOG("CpuDescriptorAllocator::Allocate failed: {}", "cannot allocate Sampler descriptors");
            return nullptr;
        }
        heapView = {alloc, opt.value()};
    }
    heapView.GetHeap()->Create(rawDesc, heapView.GetStart());
    return make_unique<SamplerD3D12>(this, std::move(heapView));
}

Nullable<Sampler*> DeviceD3D12::GetOrCreateSampler(
    const SamplerDescriptor& desc) noexcept {
    return SamplerCache.GetOrCreate(desc);
}

Nullable<unique_ptr<FenceD3D12>> DeviceD3D12::CreateFenceD3D12(uint64_t initValue) noexcept {
    if (IsDeviceLost()) return nullptr;
    ComPtr<ID3D12Fence> fence;
    if (HRESULT hr = Device->CreateFence(initValue, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()));
        FAILED(hr)) {
        if (!MarkDeviceLost(hr, "CreateFenceD3D12")) RADRAY_ERR_LOG("ID3D12Device::CreateFence failed: {} {}", GetErrorName(hr), hr);
        return nullptr;
    }
    std::optional<Win32Event> e = Win32Event::Create();
    if (!e.has_value()) {
        return nullptr;
    }
    auto result = make_unique<FenceD3D12>(this, std::move(fence), std::move(e.value()));
    result->LastCompletedValue = initValue;
    return result;
}

// == CmdQueue / Fence / CmdList 与 barrier ==

#ifdef RADRAY_ENABLE_PROFILER
struct CmdListD3D12::ProfilerZoneStack {
    // D3D12ZoneScope is not movable; keep them in a deque so pushes never relocate open zones.
    deque<tracy::D3D12ZoneScope> Zones;
};
#endif

CmdQueueD3D12::CmdQueueD3D12(
    DeviceD3D12* device,
    ComPtr<ID3D12CommandQueue> queue,
    D3D12_COMMAND_LIST_TYPE type,
    unique_ptr<FenceD3D12> fence) noexcept
    : Device(device),
      Queue(std::move(queue)),
      Fence(std::move(fence)),
      Type(type) {
#ifdef RADRAY_ENABLE_PROFILER
    if (Type != D3D12_COMMAND_LIST_TYPE_COPY && Queue != nullptr) {
        ProfilerContext = TracyD3D12Context(Device->Device.Get(), Queue.Get());
        const auto name = radray::format("D3D12 {}", GetQueueType());
        TracyD3D12ContextName(static_cast<TracyD3D12Ctx>(ProfilerContext), name.c_str(), static_cast<uint16_t>(name.size()));
    }
#endif
}

CmdQueueD3D12::~CmdQueueD3D12() noexcept {
    Destroy();
}

bool CmdQueueD3D12::IsValid() const noexcept {
    return Queue != nullptr;
}

void CmdQueueD3D12::Destroy() noexcept {
#ifdef RADRAY_ENABLE_PROFILER
    if (ProfilerContext != nullptr) {
        TracyD3D12Destroy(static_cast<TracyD3D12Ctx>(ProfilerContext));
        ProfilerContext = nullptr;
    }
#endif
    Fence = nullptr;
    Queue = nullptr;
}

bool CmdQueueD3D12::Submit(const CommandQueueSubmitDescriptor& desc) noexcept {
    RADRAY_PROFILE_SCOPE_N("CmdQueueD3D12::Submit");
    if (Device->IsDeviceLost() || Device->MarkDeviceLost(Device->Device->GetDeviceRemovedReason(), "CommandQueue::Submit")) return false;
    for (const auto& wait : desc.WaitFences) {
        auto* f = CastD3D12Object(wait.Target);
        if (!_CheckD3D12Result(Device, Queue->Wait(f->Fence.Get(), wait.Value), "ID3D12CommandQueue::Wait")) return false;
    }

    InlineVector<ID3D12CommandList*, 8> submits;
    submits.reserve(desc.CmdBuffers.size());
    for (auto& i : desc.CmdBuffers) {
        auto* cmdList = CastD3D12Object(i);
        submits.emplace_back(cmdList->CmdList.Get());
    }
    if (!submits.empty()) {
        Queue->ExecuteCommandLists(static_cast<UINT>(submits.size()), submits.data());
        if (Device->MarkDeviceLost(Device->Device->GetDeviceRemovedReason(), "ID3D12CommandQueue::ExecuteCommandLists")) return false;
#ifdef RADRAY_ENABLE_PROFILER
        if (ProfilerContext != nullptr) TracyD3D12Collect(static_cast<TracyD3D12Ctx>(ProfilerContext));
#endif
    }

    for (const auto& signal : desc.SignalFences) {
        auto* f = CastD3D12Object(signal.Target);
        if (!_CheckD3D12Result(Device, Queue->Signal(f->Fence.Get(), signal.Value), "ID3D12CommandQueue::Signal")) return false;
    }
    return true;
}

void CmdQueueD3D12::Wait() noexcept {
    const auto value = ++WaitValue;
    if (Device->IsDeviceLost() || !_CheckD3D12Result(Device, Queue->Signal(Fence->Fence.Get(), value), "ID3D12CommandQueue::Signal")) return;
    Fence->Wait(value);
    if (Device->Diagnostics) detail::FlushDiagnostics(Device->Diagnostics);
}

uint32_t CmdQueueD3D12::GetTimestampValidBits() const noexcept {
    return Type == D3D12_COMMAND_LIST_TYPE_DIRECT || Type == D3D12_COMMAND_LIST_TYPE_COMPUTE ? 64u : 0u;
}

QueueType CmdQueueD3D12::GetQueueType() const noexcept {
    switch (Type) {
        case D3D12_COMMAND_LIST_TYPE_DIRECT:
            return QueueType::Direct;
        case D3D12_COMMAND_LIST_TYPE_COMPUTE:
            return QueueType::Compute;
        case D3D12_COMMAND_LIST_TYPE_COPY:
            return QueueType::Copy;
        default:
            RADRAY_ABORT("invalid D3D12 command list type: {}", Type);
    }
}

TimestampClockCalibrationResult CmdQueueD3D12::GetTimestampClockCalibration() const noexcept {
    using Status = TimestampClockCalibrationStatus;
    if (Queue == nullptr) return {.Status = Status::InvalidQueue};
    uint64_t frequency{}, gpu{}, cpu{};
    const HRESULT frequencyResult = Queue->GetTimestampFrequency(&frequency);
    if (FAILED(frequencyResult)) {
        return {.Status = Status::ApiFailure, .NativeError = frequencyResult};
    }
    LARGE_INTEGER cpuFrequency{}, before{}, after{};
    if (!QueryPerformanceFrequency(&cpuFrequency) || !QueryPerformanceCounter(&before))
        return {.Status = Status::ApiFailure, .NativeError = static_cast<int64_t>(GetLastError())};
    const HRESULT calibrationResult = Queue->GetClockCalibration(&gpu, &cpu);
    if (FAILED(calibrationResult)) {
        return {.Status = Status::ApiFailure, .NativeError = calibrationResult};
    }
    if (!QueryPerformanceCounter(&after))
        return {.Status = Status::ApiFailure, .NativeError = static_cast<int64_t>(GetLastError())};
    if (frequency == 0 || cpuFrequency.QuadPart <= 0 || before.QuadPart < 0 || after.QuadPart < before.QuadPart)
        return {.Status = Status::InvalidSample};
    return {.Status = Status::Success,
            .CpuDomain = TimestampCpuClockDomain::QueryPerformanceCounter,
            .GpuTick = gpu,
            .GpuFrequencyHz = frequency,
            .CpuTick = cpu,
            .CpuFrequencyHz = static_cast<uint64_t>(cpuFrequency.QuadPart),
            .CpuCallBeginTick = static_cast<uint64_t>(before.QuadPart),
            .CpuCallEndTick = static_cast<uint64_t>(after.QuadPart)};
}

FenceD3D12::FenceD3D12(
    DeviceD3D12* device,
    ComPtr<ID3D12Fence> fence,
    Win32Event event) noexcept
    : Device(device),
      Fence(std::move(fence)) {
    EventPool.push_back({std::move(event), 0});
}

bool FenceD3D12::IsValid() const noexcept {
    return Fence != nullptr;
}

void FenceD3D12::Destroy() noexcept {
    ExternalHandle.Reset();
    ExternalInfo.reset();
    Fence = nullptr;
    EventPool.clear();
}

void FenceD3D12::SetDebugName(std::string_view name) noexcept {
    SetObjectName(name, Fence.Get());
}

void FenceD3D12::Wait(uint64_t value) noexcept {
    if (WaitForStatus(value, 30'000'000'000) == FenceStatus::Timeout) {
        detail::FlushDiagnostics(Device->Diagnostics);
        RADRAY_ABORT("D3D12 fence value {} did not complete within 30 seconds", value);
    }
}

FenceStatus FenceD3D12::WaitForStatus(uint64_t value, uint64_t timeoutNs) noexcept {
    return WaitWithEvents(value, timeoutNs, Win32Event::Create, [](ID3D12Fence* fence, uint64_t target, HANDLE event) noexcept {
        return fence->SetEventOnCompletion(target, event);
    });
}

FenceStatus FenceD3D12::WaitWithEvents(
    uint64_t value, uint64_t timeoutNs, decltype(&Win32Event::Create) createEvent, RegisterEvent registerEvent) noexcept {
    const auto initial = GetCompletedValue();
    if (Device->IsDeviceLost()) return FenceStatus::DeviceLost;
    if (initial >= value) return FenceStatus::Completed;
    if (!timeoutNs) return FenceStatus::NotReady;
    const auto start = std::chrono::steady_clock::now();
    WaitEvent event;
    {
        std::lock_guard lock{EventPoolMutex};
        auto available = std::ranges::find_if(EventPool, [initial](const WaitEvent& e) { return e.ArmedValue <= initial; });
        if (available == EventPool.end())
            available = std::ranges::find_if(EventPool, [value](const WaitEvent& e) { return e.ArmedValue <= value; });
        if (available != EventPool.end()) {
            event = std::move(*available);
            EventPool.erase(available);
        } else {
            constexpr size_t kMaxFenceWaitEvents = 16;
            if (EventCount < kMaxFenceWaitEvents) {
                if (auto fresh = createEvent(false)) {
                    event.Handle = std::move(*fresh);
                    ++EventCount;
                }
            }
        }
    }
    const auto giveBack = MakeScopeGuard([&]() noexcept {
        if (event.Handle.Get()) {
            std::lock_guard lock{EventPoolMutex};
            EventPool.push_back(std::move(event));
        }
    });
    bool canRegister = event.Handle.Get() != nullptr;
    for (;;) {
        const auto completed = GetCompletedValue();
        if (Device->IsDeviceLost()) return FenceStatus::DeviceLost;
        if (completed >= value) return FenceStatus::Completed;
        // A timed-out registration stays in the kernel until its fence value completes.
        if (canRegister && event.ArmedValue <= completed) {
            const HRESULT hr = registerEvent(Fence.Get(), value, event.Handle.Get());
            if (SUCCEEDED(hr))
                event.ArmedValue = value;
            else if (hr == E_OUTOFMEMORY)
                canRegister = false;
            else if (!_CheckD3D12Result(Device, hr, "SetEventOnCompletion"))
                return FenceStatus::DeviceLost;
        }
        const auto elapsed = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
        if (elapsed >= timeoutNs) return FenceStatus::Timeout;
        const uint64_t left = timeoutNs - elapsed;
        const auto ms = static_cast<DWORD>(std::min<uint64_t>(INFINITE - 1, left / 1'000'000 + (left % 1'000'000 != 0)));
        if (completed < event.ArmedValue && event.ArmedValue <= value) {
            const auto result = ::WaitForSingleObject(event.Handle.Get(), ms);
            if (result != WAIT_TIMEOUT && result != WAIT_OBJECT_0) RADRAY_ABORT("Fence wait failed: {}", ::GetLastError());
        } else {
            ::Sleep(left < 1'000'000 ? 0 : 1);
        }
    }
}

bool FenceD3D12::Signal(uint64_t value) noexcept {
    if (Device->IsDeviceLost()) return false;
    const auto completed = GetCompletedValue();
    if (value <= completed) return value == completed && !Device->IsDeviceLost();
    const auto hr = Fence->Signal(value);
    if (SUCCEEDED(hr)) return true;
    Device->MarkDeviceLost(hr, "ID3D12Fence::Signal");
    RADRAY_ERR_LOG("ID3D12Fence::Signal failed: {:#x}", static_cast<uint32_t>(hr));
    return false;
}

uint64_t FenceD3D12::GetCompletedValue() const noexcept {
    auto previous = LastCompletedValue.load();
    if (Device->IsDeviceLost()) return previous;
    const auto value = Fence->GetCompletedValue();
    if (value == std::numeric_limits<uint64_t>::max()) {
        Device->MarkDeviceLost(DXGI_ERROR_DEVICE_REMOVED, "ID3D12Fence::GetCompletedValue");
        return LastCompletedValue.load();
    }
    while (previous < value && !LastCompletedValue.compare_exchange_weak(previous, value)) {
    }
    return std::max(previous, value);
}

CommandAllocatorD3D12::CommandAllocatorD3D12(DeviceD3D12* device, CmdQueueD3D12* queue, ComPtr<ID3D12CommandAllocator> allocator) noexcept
    : Device(device), Queue(queue), Native(std::move(allocator)) {}

CommandAllocatorD3D12::~CommandAllocatorD3D12() noexcept { Destroy(); }

bool CommandAllocatorD3D12::IsValid() const noexcept { return Native != nullptr; }

void CommandAllocatorD3D12::Destroy() noexcept {
    Native.Reset();
    Device = nullptr;
}

void CommandAllocatorD3D12::SetDebugName(std::string_view name) noexcept {
    SetObjectName(name, Native.Get());
}

void CommandAllocatorD3D12::Reset() noexcept {
    RADRAY_PROFILE_SCOPE_N("CommandAllocatorD3D12::Reset");
    if (Device->IsDeviceLost()) return;
    _CheckD3D12Result(Device, Native->Reset(), "ID3D12CommandAllocator::Reset");
}

CmdListD3D12::CmdListD3D12(
    DeviceD3D12* device,
    [[maybe_unused]] CmdQueueD3D12* queue,
    CommandAllocatorD3D12* allocator,
    ComPtr<ID3D12GraphicsCommandList> cmdList,
    D3D12_COMMAND_LIST_TYPE type) noexcept
    : Device(device),
#ifdef RADRAY_ENABLE_PROFILER
      Queue(queue),
#endif
      Allocator(allocator),
      CmdList(std::move(cmdList)),
      Type(type)
#ifdef RADRAY_ENABLE_PROFILER
      ,
      ProfilerZones(make_unique<ProfilerZoneStack>())
#endif
{
}

CmdListD3D12::~CmdListD3D12() noexcept {
    Destroy();
}

bool CmdListD3D12::IsValid() const noexcept {
    return CmdList != nullptr;
}

void CmdListD3D12::Destroy() noexcept {
    if (!CmdList) return;
#ifdef RADRAY_ENABLE_PROFILER
    // Open zones would record end queries into a list that is being destroyed; drop them.
    if (!ProfilerZones->Zones.empty()) {
        RADRAY_WARN_LOG("d3d12 command list destroyed with {} open profiler zones", ProfilerZones->Zones.size());
        ProfilerZones->Zones.clear();
    }
    DeferredZonePops = 0;
    SuppressedZonePushes = 0;
    InRenderPass = false;
#endif
    RenderPassList.Reset();
    CmdList = nullptr;
}

void CmdListD3D12::SetDebugName(std::string_view name) noexcept {
    SetObjectName(name, CmdList.Get());
}

void CmdListD3D12::Begin() noexcept {
    if (Device->IsDeviceLost() || !_CheckD3D12Result(Device, CmdList->Reset(Allocator->Native.Get(), nullptr), "ID3D12GraphicsCommandList::Reset")) return;
    if (Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        const float blendConstants[4]{};
        CmdList->OMSetBlendFactor(blendConstants);
    }
    if (Type != D3D12_COMMAND_LIST_TYPE_COPY) {
        ID3D12DescriptorHeap* descriptorHeaps[] = {
            Device->GpuResHeap->GetNative(),
            Device->GpuSamplerHeap->GetNative(),
        };
        CmdList->SetDescriptorHeaps(
            static_cast<UINT>(std::size(descriptorHeaps)),
            descriptorHeaps);
    }
}

void CmdListD3D12::End() noexcept {
    if (Device->IsDeviceLost()) return;
#ifdef RADRAY_ENABLE_PROFILER
    // Zone end queries must be recorded before Close(); unbalanced groups are closed here.
    ProfilerZones->Zones.clear();
    DeferredZonePops = 0;
    SuppressedZonePushes = 0;
#endif
    const HRESULT hr = CmdList->Close();
    _CheckD3D12Result(Device, hr, "ID3D12GraphicsCommandList::Close");
}

void CmdListD3D12::ResourceBarrier(std::span<const ResourceBarrierDescriptor> barriers) noexcept {
    InlineVector<D3D12_RESOURCE_BARRIER, 8> rawBarriers;
    rawBarriers.reserve(barriers.size());
    for (const auto& v : barriers) {
        if (const auto* bb = std::get_if<BarrierBufferDescriptor>(&v)) {
            auto buf = CastD3D12Object(bb->Target);
            if (buf->HeapType == D3D12_HEAP_TYPE_UPLOAD || buf->HeapType == D3D12_HEAP_TYPE_READBACK) {
                continue;
            }
            D3D12_RESOURCE_BARRIER raw{};
            const auto before = LegacyBufferStateD3D12(bb->Before, Type);
            const auto after = LegacyBufferStateD3D12(bb->After, Type);
            if (before == D3D12_RESOURCE_STATE_UNORDERED_ACCESS && after == before &&
                ((bb->Before.Access | bb->After.Access) & AccessFlag::ShaderWrite)) {
                raw.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                raw.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
                raw.UAV.pResource = buf->Buf.Get();
            } else {
                raw.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                raw.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
                // A completed mapped page is CPU-written before this submission. Its
                // HostWrite intermediate state has no D3D12 buffer access of its own.
                // Fold only an adjacent read -> HostWrite -> read pair on GPU upload memory.
                if (buf->HeapType == D3D12_HEAP_TYPE_GPU_UPLOAD && bb->Before == BufferSyncState::HostWrite() &&
                    (after & D3D12_RESOURCE_STATE_GENERIC_READ) == after && !rawBarriers.empty()) {
                    auto& last = rawBarriers.back();
                    if (last.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && last.Transition.pResource == buf->Buf.Get() &&
                        last.Transition.StateAfter == before &&
                        (last.Transition.StateBefore & D3D12_RESOURCE_STATE_GENERIC_READ) == last.Transition.StateBefore) {
                        if (last.Transition.StateBefore == after)
                            rawBarriers.pop_back();
                        else
                            last.Transition.StateAfter = after;
                        continue;
                    }
                }
                raw.Transition.pResource = buf->Buf.Get();
                raw.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                raw.Transition.StateBefore = before;
                raw.Transition.StateAfter = after;
                if (raw.Transition.StateBefore == raw.Transition.StateAfter) {
                    continue;
                }
            }
            rawBarriers.push_back(raw);
        } else if (const auto* tb = std::get_if<BarrierTextureDescriptor>(&v)) {
            auto tex = CastD3D12Object(tb->Target);
            const auto textureDesc = tex->GetDesc();
            const auto range = ResolveSubresourceRange(textureDesc, tb->Range);
            D3D12_RESOURCE_BARRIER raw{};
            if (((tb->Before.Access | tb->After.Access) & AccessFlag::ShaderWrite) && tb->Before.Layout == TextureLayout::UnorderedAccess && tb->After.Layout == TextureLayout::UnorderedAccess) {
                raw.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                raw.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
                raw.UAV.pResource = tex->Tex.Get();
            } else {
                raw.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                raw.Transition.pResource = tex->Tex.Get();
                const uint32_t layers = tex->Dimension == TextureDimension::Dim3D ? 1 : tex->RawDesc.DepthOrArraySize;
                const uint32_t planes = D3D12GetFormatPlaneCount(Device->Device.Get(), tex->RawDesc.Format);
                for (uint32_t plane = 0; plane < planes; ++plane) {
                    const auto aspect = IsDepthStencilFormat(textureDesc.Format) ? (plane == 0 ? TextureAspect::Depth : TextureAspect::Stencil) : TextureAspect::Color;
                    if (!range.Aspects.HasFlag(aspect)) continue;
                    raw.Transition.StateBefore = LegacyTextureStateD3D12(tb->Before, aspect, Type);
                    raw.Transition.StateAfter = LegacyTextureStateD3D12(tb->After, aspect, Type);
                    if (raw.Transition.StateBefore == raw.Transition.StateAfter) continue;
                    if (planes == 1 && range.BaseMipLevel == 0 && range.MipLevelCount == tex->RawDesc.MipLevels &&
                        range.BaseArrayLayer == 0 && range.ArrayLayerCount == layers) {
                        raw.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                        rawBarriers.push_back(raw);
                        continue;
                    }
                    for (uint32_t layer = range.BaseArrayLayer; layer < range.BaseArrayLayer + range.ArrayLayerCount; ++layer) {
                        for (uint32_t mip = range.BaseMipLevel; mip < range.BaseMipLevel + range.MipLevelCount; ++mip) {
                            raw.Transition.Subresource = D3D12CalcSubresource(mip, layer, plane, tex->RawDesc.MipLevels, layers);
                            rawBarriers.push_back(raw);
                        }
                    }
                }
                continue;
            }
            rawBarriers.push_back(raw);
        }
    }
    if (!rawBarriers.empty()) {
        CmdList->ResourceBarrier(static_cast<UINT>(rawBarriers.size()), rawBarriers.data());
    }
}

void CmdListD3D12::PushDebugGroup(std::string_view name) noexcept {
    if (Device->EmitDebugGroups) {
        const auto wide = ToWideChar(name).value_or(L"RenderGraph");
        CmdList->BeginEvent(0, wide.c_str(), static_cast<UINT>((wide.size() + 1) * sizeof(wchar_t)));
    }
#ifdef RADRAY_ENABLE_PROFILER
    if (InRenderPass) {
        // Query resolution is illegal inside a render pass; this pass joins the zone opened by its raster group.
        ++SuppressedZonePushes;
        return;
    }
    if (Queue->ProfilerContext != nullptr) {
        ProfilerZones->Zones.emplace_back(
            static_cast<TracyD3D12Ctx>(Queue->ProfilerContext), TracyLine, TracyFile, strlen(TracyFile), TracyFunction, strlen(TracyFunction),
            name.data(), name.size(), CmdList.Get(), true);
    }
#endif
}

void CmdListD3D12::PopDebugGroup() noexcept {
    if (Device->EmitDebugGroups) CmdList->EndEvent();
#ifdef RADRAY_ENABLE_PROFILER
    if (SuppressedZonePushes > 0) {
        --SuppressedZonePushes;
        return;
    }
    if (InRenderPass) {
        ++DeferredZonePops;
        return;
    }
    if (!ProfilerZones->Zones.empty()) ProfilerZones->Zones.pop_back();
#endif
}

Nullable<unique_ptr<GraphicsCommandEncoder>> CmdListD3D12::BeginRenderPass(const RenderPassBeginDescriptor& desc) noexcept {
    if (Device->IsDeviceLost()) return nullptr;
    const bool hasResolve = std::any_of(desc.Colors.begin(), desc.Colors.end(), [](const auto& color) { return bool(color.ResolveTarget); }) ||
                            (desc.DepthStencil && desc.DepthStencil->Resolve);
    if (hasResolve && !Device->Features.RenderPassesValid()) {
        RADRAY_ERR_LOG("D3D12 attachment resolve requires a runtime with valid render pass support");
        return nullptr;
    }
    if (!RenderPassList) {
        const HRESULT result = CmdList->QueryInterface(IID_PPV_ARGS(RenderPassList.GetAddressOf()));
        if (FAILED(result)) {
            RADRAY_ERR_LOG("D3D12 render pass interface failed: {}", result);
            return nullptr;
        }
    }
    auto encoder = make_unique<CmdRenderPassD3D12>(this);
    // BeginRenderPass snapshots attachment descriptors. Limit clear/discard to the pass layers.
    vector<unique_ptr<TextureView>> layerViews;
    const auto attachmentView = [&](TextureView* view) -> Nullable<TextureViewD3D12*> {
        auto vd = view->GetDesc();
        const auto texture = vd.Target->GetDesc();
        const auto range = ResolveSubresourceRange(texture, vd.Range);
        const bool volume = texture.Dim == TextureDimension::Dim3D;
        const auto layers = volume ? std::max(1u, texture.DepthOrArraySize >> range.BaseMipLevel) : range.ArrayLayerCount;
        if (layers == desc.Layers) return CastD3D12Object(view);
        if (!volume) vd.Range.ArrayLayerCount = desc.Layers;
        auto subset = Device->CreateTextureView(vd, desc.Layers);
        if (!subset) return nullptr;
        layerViews.push_back(subset.Release());
        return CastD3D12Object(layerViews.back().get());
    };
    const auto renderArea = desc.RenderArea.value_or(Rect{0, 0, desc.Width, desc.Height});
    const auto resolve = [&](TextureView* source, TextureView* target, ResolveMode mode, uint32_t plane, StoreAction store, D3D12_RENDER_PASS_ENDING_ACCESS& access) {
        auto* src = CastD3D12Object(source);
        auto* dst = CastD3D12Object(target);
        auto* srcTexture = CastD3D12Object(src->Desc.Target);
        auto* dstTexture = CastD3D12Object(dst->Desc.Target);
        const auto sr = ResolveSubresourceRange(srcTexture->GetDesc(), src->Desc.Range);
        const auto dr = ResolveSubresourceRange(dstTexture->GetDesc(), dst->Desc.Range);
        auto& regions = encoder->ResolveSubresources.emplace_back();
        for (uint32_t layer = 0; layer < desc.Layers; ++layer) {
            regions.push_back({D3D12CalcSubresource(sr.BaseMipLevel, sr.BaseArrayLayer + layer, plane, srcTexture->RawDesc.MipLevels, srcTexture->RawDesc.DepthOrArraySize),
                               D3D12CalcSubresource(dr.BaseMipLevel, dr.BaseArrayLayer + layer, plane, dstTexture->RawDesc.MipLevels, dstTexture->RawDesc.DepthOrArraySize),
                               static_cast<UINT>(renderArea.X),
                               static_cast<UINT>(renderArea.Y),
                               {renderArea.X, renderArea.Y, renderArea.X + static_cast<LONG>(renderArea.Width), renderArea.Y + static_cast<LONG>(renderArea.Height)}});
        }
        const bool fullSource = renderArea.X == 0 && renderArea.Y == 0 && renderArea.Width == std::max(1u, srcTexture->GetDesc().Width >> sr.BaseMipLevel) && renderArea.Height == std::max(1u, srcTexture->GetDesc().Height >> sr.BaseMipLevel);
        access.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_RESOLVE;
        access.Resolve = {srcTexture->Tex.Get(), dstTexture->Tex.Get(), static_cast<UINT>(regions.size()), regions.data(), MapTexturePlaneFormat(src->Desc, plane),
                          mode == ResolveMode::Min ? D3D12_RESOLVE_MODE_MIN : mode == ResolveMode::Max ? D3D12_RESOLVE_MODE_MAX
                                                                                                       : D3D12_RESOLVE_MODE_AVERAGE,
                          store == StoreAction::Store || !fullSource};
    };
    vector<D3D12_RENDER_PASS_RENDER_TARGET_DESC> colors;
    std::optional<D3D12_RENDER_PASS_DEPTH_STENCIL_DESC> depth;
    std::optional<D3D12_RECT> area;
    vector<D3D12_RENDER_PASS_RENDER_TARGET_DESC> rectClears;
    D3D12_CLEAR_FLAGS depthClearFlags{};
    D3D12_CLEAR_VALUE depthClear{};
    const auto partial = [&](TextureView* view) {
        const auto vd = view->GetDesc();
        const auto td = vd.Target->GetDesc();
        const auto range = ResolveSubresourceRange(td, vd.Range);
        return renderArea.X || renderArea.Y || renderArea.Width != std::max(1u, td.Width >> range.BaseMipLevel) ||
               renderArea.Height != std::max(1u, td.Height >> range.BaseMipLevel);
    };
    if (std::any_of(desc.Colors.begin(), desc.Colors.end(), [&](const auto& color) { return partial(color.View); }) ||
        (desc.DepthStencil && partial(desc.DepthStencil->View)))
        area = {renderArea.X, renderArea.Y, renderArea.X + static_cast<LONG>(renderArea.Width), renderArea.Y + static_cast<LONG>(renderArea.Height)};
    auto flags = desc.AllowUavWrites ? D3D12_RENDER_PASS_FLAG_ALLOW_UAV_WRITES : D3D12_RENDER_PASS_FLAG_NONE;
    for (const auto& color : desc.Colors) {
        const auto selected = attachmentView(color.View);
        if (!selected) return nullptr;
        auto* view = selected.Get();
        D3D12_RENDER_PASS_RENDER_TARGET_DESC rt{};
        rt.cpuDescriptor = view->HeapView.HandleCpu();
        rt.BeginningAccess.Type = MapType(color.Load);
        rt.EndingAccess.Type = MapType(color.Store);
        rt.BeginningAccess.Clear.ClearValue.Format = view->RawFormat;
        for (uint32_t c = 0; c < 4; ++c) rt.BeginningAccess.Clear.ClearValue.Color[c] = color.Clear.Value[c];
        if (area && color.Load == LoadAction::Clear) {
            rectClears.push_back(rt);
            rt.BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE;
        }
        if (area) {
            rt.BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE;
            rt.EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
        }
        if (color.ResolveTarget) resolve(color.View, color.ResolveTarget.Get(), ResolveMode::Average, 0, color.Store, rt.EndingAccess);
        colors.push_back(rt);
    }
    if (desc.DepthStencil) {
        const auto& d = *desc.DepthStencil;
        const auto selected = attachmentView(d.View);
        if (!selected) return nullptr;
        auto* view = selected.Get();
        D3D12_RENDER_PASS_DEPTH_STENCIL_DESC ds{};
        ds.cpuDescriptor = view->HeapView.HandleCpu();
        ds.DepthBeginningAccess.Type = MapType(d.DepthLoad);
        ds.DepthEndingAccess.Type = MapType(d.DepthStore);
        ds.StencilBeginningAccess.Type = IsStencilFormatDXGI(view->RawFormat) ? MapType(d.StencilLoad) : D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_NO_ACCESS;
        ds.StencilEndingAccess.Type = IsStencilFormatDXGI(view->RawFormat) ? MapType(d.StencilStore) : D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_NO_ACCESS;
        D3D12_CLEAR_VALUE clear{};
        clear.Format = view->RawFormat;
        clear.DepthStencil = {d.Clear.Depth, static_cast<UINT8>(d.Clear.Stencil)};
        ds.DepthBeginningAccess.Clear.ClearValue = clear;
        ds.StencilBeginningAccess.Clear.ClearValue = clear;
        if (IsDepthReadOnly(view->Desc.Usage)) flags |= D3D12_RENDER_PASS_FLAG_BIND_READ_ONLY_DEPTH;
        if (IsStencilReadOnly(view->Desc.Usage) && IsStencilFormatDXGI(view->RawFormat)) flags |= D3D12_RENDER_PASS_FLAG_BIND_READ_ONLY_STENCIL;
        if (area) {
            depthClear = clear;
            if (d.DepthLoad == LoadAction::Clear) {
                depthClearFlags |= D3D12_CLEAR_FLAG_DEPTH;
                ds.DepthBeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE;
            }
            if (IsStencilFormatDXGI(view->RawFormat) && d.StencilLoad == LoadAction::Clear) {
                depthClearFlags |= D3D12_CLEAR_FLAG_STENCIL;
                ds.StencilBeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE;
            }
        }
        if (area) {
            ds.DepthBeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE;
            ds.DepthEndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
            if (IsStencilFormatDXGI(view->RawFormat)) {
                ds.StencilBeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE;
                ds.StencilEndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
            }
        }
        if (d.Resolve) {
            if (d.Resolve->DepthMode != ResolveMode::None) resolve(d.View, d.Resolve->Target, d.Resolve->DepthMode, 0, d.DepthStore, ds.DepthEndingAccess);
            if (d.Resolve->StencilMode != ResolveMode::None) resolve(d.View, d.Resolve->Target, d.Resolve->StencilMode, 1, d.StencilStore, ds.StencilEndingAccess);
        }
        depth = ds;
    }
    if (area) {
        for (const auto& clear : rectClears) CmdList->ClearRenderTargetView(clear.cpuDescriptor, clear.BeginningAccess.Clear.ClearValue.Color, 1, &*area);
        if (depthClearFlags) CmdList->ClearDepthStencilView(depth->cpuDescriptor, depthClearFlags,
                                                            depthClear.DepthStencil.Depth, depthClear.DepthStencil.Stencil, 1, &*area);
    }
#ifdef RADRAY_ENABLE_PROFILER
    PushDebugGroup(desc.Name.empty() ? "Raster pass" : desc.Name);
#endif
    RenderPassList->BeginRenderPass(static_cast<UINT>(colors.size()), colors.data(), depth ? &*depth : nullptr, flags);
    encoder->SetStencilReference(0);
#ifdef RADRAY_ENABLE_PROFILER
    InRenderPass = true;
#endif
    return encoder;
}

void CmdListD3D12::EndRenderPass(unique_ptr<GraphicsCommandEncoder> encoder) noexcept {
    RenderPassList->EndRenderPass();
#ifdef RADRAY_ENABLE_PROFILER
    InRenderPass = false;
    PopDebugGroup();
#endif
    encoder.reset();
#ifdef RADRAY_ENABLE_PROFILER
    // Pops deferred while the render pass was recording close their zones now that query resolution is legal.
    for (; DeferredZonePops > 0; --DeferredZonePops)
        if (!ProfilerZones->Zones.empty()) ProfilerZones->Zones.pop_back();
#endif
}

Nullable<unique_ptr<ComputeCommandEncoder>> CmdListD3D12::BeginComputePass() noexcept {
    if (Device->IsDeviceLost()) return nullptr;
    return make_unique<CmdComputePassD3D12>(this);
}

void CmdListD3D12::EndComputePass(unique_ptr<ComputeCommandEncoder> encoder) noexcept {
    encoder.reset();
}

// == CmdList: 拷贝与 query ==

void CmdListD3D12::CopyBufferToBuffer(Buffer* dst_, uint64_t dstOffset, Buffer* src_, uint64_t srcOffset, uint64_t size) noexcept {
    auto src = CastD3D12Object(src_);
    auto dst = CastD3D12Object(dst_);
    CmdList->CopyBufferRegion(dst->Buf.Get(), dstOffset, src->Buf.Get(), srcOffset, size);
}

bool CmdListD3D12::CopyBufferToTextureRegion(const BufferToTextureCopyDescriptor& desc) noexcept {
    auto src = CastD3D12Object(desc.Source);
    auto dst = CastD3D12Object(desc.Destination);
    const auto& r = desc.Region;
    const auto& target = r.Destination;
    D3D12_TEXTURE_COPY_LOCATION from{};
    from.pResource = src->Buf.Get();
    from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    from.PlacedFootprint.Offset = r.SourceOffset;
    const auto block = GetTextureFormatBlockInfo(dst->GetDesc().Format);
    const uint32_t width = block.Columns(target.Width) * block.BlockWidth;
    const uint32_t rows = block.Rows(target.Height);
    const uint32_t imageRows = r.RowsPerImage ? r.RowsPerImage : rows;
    auto& footprint = from.PlacedFootprint.Footprint;
    footprint = {dst->RawDesc.Format, width, rows * block.BlockHeight, target.Depth, r.RowPitch};
    D3D12_TEXTURE_COPY_LOCATION to{};
    to.pResource = dst->Tex.Get();
    to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    to.SubresourceIndex = D3D12CalcSubresource(target.MipLevel, target.ArrayLayer, 0, dst->RawDesc.MipLevels, dst->RawDesc.DepthOrArraySize);
    if (imageRows == rows || target.Depth == 1) {
        CmdList->CopyTextureRegion(&to, target.X, target.Y, target.Z, &from, nullptr);
        return true;
    }
    const uint64_t rowBytes = uint64_t{block.Columns(target.Width)} * block.BytesPerBlock;
    const uint64_t available = src->GetDesc().Size - r.SourceOffset;
    const uint64_t fullLastRow = uint64_t{imageRows} * target.Depth - 1;
    const bool fullFootprintFits = fullLastRow <= (available - rowBytes) / r.RowPitch;
    footprint.Height = imageRows * block.BlockHeight;
    footprint.Depth = fullFootprintFits ? target.Depth : target.Depth - 1;
    D3D12_BOX box{0, 0, 0, width, rows * block.BlockHeight, footprint.Depth};
    CmdList->CopyTextureRegion(&to, target.X, target.Y, target.Z, &from, &box);
    if (!fullFootprintFits) {
        // D3D12 bounds-checks the whole footprint even with a source box. The last slice
        // can end at its last copied byte. Include one preceding row if its offset is unaligned.
        const auto lastOffset = r.SourceOffset + uint64_t{target.Depth - 1} * imageRows * r.RowPitch;
        const uint32_t prefixRows = lastOffset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT ? 1 : 0;
        from.PlacedFootprint.Offset = lastOffset - uint64_t{prefixRows} * r.RowPitch;
        footprint.Height = (prefixRows + rows) * block.BlockHeight;
        footprint.Depth = 1;
        box = {0, prefixRows * block.BlockHeight, 0, width, footprint.Height, 1};
        CmdList->CopyTextureRegion(&to, target.X, target.Y, target.Z + target.Depth - 1, &from, &box);
    }
    return true;
}

bool CmdListD3D12::CopyTextureToBufferRegion(const TextureToBufferCopyDescriptor& desc) noexcept {
    auto* source = CastD3D12Object(desc.Source);
    auto* destination = CastD3D12Object(desc.Destination);
    const auto& region = desc.Region;
    const auto& image = region.Source;
    const auto block = GetTextureFormatBlockInfo(source->GetDesc().Format);
    const uint32_t width = block.Columns(image.Width) * block.BlockWidth;
    const uint32_t rows = block.Rows(image.Height);
    const uint32_t imageRows = region.RowsPerImage ? region.RowsPerImage : rows;
    D3D12_TEXTURE_COPY_LOCATION from{};
    from.pResource = source->Tex.Get();
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    from.SubresourceIndex = D3D12CalcSubresource(image.MipLevel, image.ArrayLayer, 0, source->RawDesc.MipLevels, source->RawDesc.DepthOrArraySize);
    D3D12_TEXTURE_COPY_LOCATION to{};
    to.pResource = destination->Buf.Get();
    to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    to.PlacedFootprint.Offset = region.DestinationOffset;
    auto& footprint = to.PlacedFootprint.Footprint;
    footprint = {source->RawDesc.Format, width, rows * block.BlockHeight, image.Depth, region.RowPitch};
    // BC subresources expose a whole final block to CopyTextureRegion, including tail mips.
    D3D12_BOX box{image.X, image.Y, image.Z, image.X + width, image.Y + rows * block.BlockHeight, image.Z + image.Depth};
    if (image.Depth == 1 || imageRows == rows) {
        CmdList->CopyTextureRegion(&to, 0, 0, 0, &from, &box);
        return true;
    }
    const uint64_t available = destination->GetDesc().Size - region.DestinationOffset;
    const uint64_t rowBytes = uint64_t{block.Columns(image.Width)} * block.BytesPerBlock;
    const bool fullFootprintFits = uint64_t{imageRows} * image.Depth - 1 <= (available - rowBytes) / region.RowPitch;
    footprint.Height = imageRows * block.BlockHeight;
    footprint.Depth = fullFootprintFits ? image.Depth : image.Depth - 1;
    box.back = box.front + footprint.Depth;
    CmdList->CopyTextureRegion(&to, 0, 0, 0, &from, &box);
    if (!fullFootprintFits) {
        // The final slice may end at its last copied byte, with no trailing padding.
        const uint64_t lastOffset = region.DestinationOffset + uint64_t{image.Depth - 1} * imageRows * region.RowPitch;
        const uint32_t prefixRows = lastOffset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT ? 1 : 0;
        to.PlacedFootprint.Offset = lastOffset - uint64_t{prefixRows} * region.RowPitch;
        footprint.Height = (prefixRows + rows) * block.BlockHeight;
        footprint.Depth = 1;
        box.front = box.back;
        ++box.back;
        CmdList->CopyTextureRegion(&to, 0, prefixRows * block.BlockHeight, 0, &from, &box);
    }
    return true;
}

void CmdListD3D12::CopyBufferToTexture(Texture* dst_, SubresourceRange dstRange, Buffer* src_, uint64_t srcOffset) noexcept {
    auto src = CastD3D12Object(src_);
    auto dst = CastD3D12Object(dst_);
    const D3D12_RESOURCE_DESC& dstDesc = dst->RawDesc;
    dstRange = ResolveSubresourceRange(dst->GetDesc(), dstRange);
    const uint32_t plane = dstRange.Aspects == TextureAspect::Stencil ? 1 : 0;

    uint32_t mipLevels = dstRange.MipLevelCount;
    uint32_t layerCount = dstRange.ArrayLayerCount;
    uint32_t arraySize = dst->Dimension == TextureDimension::Dim3D ? 1u : dst->RawDesc.DepthOrArraySize;

    uint64_t bufferOffset = srcOffset;
    for (uint32_t mip = 0; mip < mipLevels; ++mip) {
        uint32_t mipLevel = dstRange.BaseMipLevel + mip;
        for (uint32_t layer = 0; layer < layerCount; ++layer) {
            uint32_t arrayLayer = dstRange.BaseArrayLayer + layer;
            UINT subres = D3D12CalcSubresource(mipLevel, arrayLayer, plane, dst->RawDesc.MipLevels, arraySize);

            D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
            UINT64 totalBytes = 0;
            Device->Device->GetCopyableFootprints(&dstDesc, subres, 1, bufferOffset, &footprint, nullptr, nullptr, &totalBytes);

            D3D12_TEXTURE_COPY_LOCATION srcLoc{};
            srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            srcLoc.pResource = src->Buf.Get();
            srcLoc.PlacedFootprint = footprint;

            D3D12_TEXTURE_COPY_LOCATION dstLoc{};
            dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dstLoc.pResource = dst->Tex.Get();
            dstLoc.SubresourceIndex = subres;

            CmdList->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
            bufferOffset = Align(footprint.Offset + totalBytes, uint64_t{D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT});
        }
    }
}

void CmdListD3D12::CopyTextureToBuffer(Buffer* dst_, uint64_t dstOffset, Texture* src_, SubresourceRange srcRange) noexcept {
    auto dst = CastD3D12Object(dst_);
    auto src = CastD3D12Object(src_);
    const D3D12_RESOURCE_DESC& srcDesc = src->RawDesc;
    srcRange = ResolveSubresourceRange(src->GetDesc(), srcRange);
    const uint32_t plane = srcRange.Aspects == TextureAspect::Stencil ? 1 : 0;

    uint32_t mipLevels = srcRange.MipLevelCount;
    uint32_t layerCount = srcRange.ArrayLayerCount;
    uint32_t arraySize = src->Dimension == TextureDimension::Dim3D ? 1u : src->RawDesc.DepthOrArraySize;

    uint64_t bufferOffset = dstOffset;
    for (uint32_t mip = 0; mip < mipLevels; ++mip) {
        uint32_t mipLevel = srcRange.BaseMipLevel + mip;
        for (uint32_t layer = 0; layer < layerCount; ++layer) {
            uint32_t arrayLayer = srcRange.BaseArrayLayer + layer;
            UINT subres = D3D12CalcSubresource(mipLevel, arrayLayer, plane, src->RawDesc.MipLevels, arraySize);

            D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
            UINT64 totalBytes = 0;
            Device->Device->GetCopyableFootprints(&srcDesc, subres, 1, bufferOffset, &footprint, nullptr, nullptr, &totalBytes);

            D3D12_TEXTURE_COPY_LOCATION srcLoc{};
            srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            srcLoc.pResource = src->Tex.Get();
            srcLoc.SubresourceIndex = subres;

            D3D12_TEXTURE_COPY_LOCATION dstLoc{};
            dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dstLoc.pResource = dst->Buf.Get();
            dstLoc.PlacedFootprint = footprint;

            CmdList->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
            bufferOffset = Align(footprint.Offset + totalBytes, uint64_t{D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT});
        }
    }
}

void CmdListD3D12::CopyTextureToTexture(const TextureCopyDescriptor& desc) noexcept {
    auto* src = CastD3D12Object(desc.Source);
    auto* dst = CastD3D12Object(desc.Destination);
    const bool is3D = src->RawDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    const uint32_t srcArraySize = is3D ? 1u : src->RawDesc.DepthOrArraySize;
    const uint32_t dstArraySize = is3D ? 1u : dst->RawDesc.DepthOrArraySize;
    const bool fullSource = !desc.SourceX && !desc.SourceY && !desc.SourceZ &&
                            desc.Width == std::max(uint64_t{1}, src->RawDesc.Width >> desc.SourceMipLevel) &&
                            desc.Height == std::max(1u, src->RawDesc.Height >> desc.SourceMipLevel) &&
                            desc.Depth == (is3D ? std::max(1u, uint32_t{src->RawDesc.DepthOrArraySize} >> desc.SourceMipLevel) : 1u);

    D3D12_BOX sourceBox{
        desc.SourceX,
        desc.SourceY,
        desc.SourceZ,
        desc.SourceX + desc.Width,
        desc.SourceY + desc.Height,
        desc.SourceZ + desc.Depth};
    for (uint32_t layer = 0; layer < desc.ArrayLayerCount; ++layer) {
        D3D12_TEXTURE_COPY_LOCATION sourceLocation{};
        sourceLocation.pResource = src->Tex.Get();
        sourceLocation.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        sourceLocation.SubresourceIndex = D3D12CalcSubresource(
            desc.SourceMipLevel,
            desc.SourceArrayLayer + layer,
            0,
            src->RawDesc.MipLevels,
            srcArraySize);

        D3D12_TEXTURE_COPY_LOCATION destinationLocation{};
        destinationLocation.pResource = dst->Tex.Get();
        destinationLocation.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        destinationLocation.SubresourceIndex = D3D12CalcSubresource(
            desc.DestinationMipLevel,
            desc.DestinationArrayLayer + layer,
            0,
            dst->RawDesc.MipLevels,
            dstArraySize);
        CmdList->CopyTextureRegion(
            &destinationLocation,
            desc.DestinationX,
            desc.DestinationY,
            desc.DestinationZ,
            &sourceLocation,
            fullSource ? nullptr : &sourceBox);
    }
}

void CmdListD3D12::ResolveTexture(const TextureResolveDescriptor& desc) noexcept {
    auto* src = CastD3D12Object(desc.Source);
    auto* dst = CastD3D12Object(desc.Destination);
    const uint32_t srcArraySize = src->RawDesc.DepthOrArraySize;
    const uint32_t dstArraySize = dst->RawDesc.DepthOrArraySize;

    const DXGI_FORMAT format = MapType(src->Format);
    for (uint32_t layer = 0; layer < desc.ArrayLayerCount; ++layer) {
        const uint32_t sourceSubresource = D3D12CalcSubresource(
            desc.SourceMipLevel,
            desc.SourceArrayLayer + layer,
            0,
            src->RawDesc.MipLevels,
            srcArraySize);
        const uint32_t destinationSubresource = D3D12CalcSubresource(
            desc.DestinationMipLevel,
            desc.DestinationArrayLayer + layer,
            0,
            dst->RawDesc.MipLevels,
            dstArraySize);
        CmdList->ResolveSubresource(
            dst->Tex.Get(), destinationSubresource, src->Tex.Get(), sourceSubresource, format);
    }
}

void CmdListD3D12::ResetQueryPool(QueryPool*, uint32_t, uint32_t) noexcept {}

void CmdListD3D12::WriteTimestamp(const QueryTimestampDescriptor& desc) noexcept {
    auto pool = CastD3D12Object(desc.Pool);
    CmdList->EndQuery(pool->Heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, desc.Index);
}

void CmdListD3D12::ResolveQueryData(const QueryResolveDescriptor& desc) noexcept {
    auto pool = CastD3D12Object(desc.Pool);
    auto dst = CastD3D12Object(desc.Destination);
    CmdList->ResolveQueryData(
        pool->Heap.Get(),
        D3D12_QUERY_TYPE_TIMESTAMP,
        desc.FirstIndex,
        desc.Count,
        dst->Buf.Get(),
        desc.DestinationOffset);
}

// == 编码器与 SwapChain ==

CmdRenderPassD3D12::CmdRenderPassD3D12(CmdListD3D12* cmdList) noexcept
    : CmdList(cmdList) {}

bool CmdRenderPassD3D12::IsValid() const noexcept {
    return CmdList != nullptr;
}

void CmdRenderPassD3D12::Destroy() noexcept {
    BoundRs = nullptr;
    BoundPso = nullptr;
    CmdList = nullptr;
}

CommandBuffer* CmdRenderPassD3D12::GetCommandBuffer() const noexcept {
    return CmdList;
}

void CmdRenderPassD3D12::SetViewport(Viewport viewport) noexcept {
    D3D12_VIEWPORT vp{};
    vp.TopLeftX = viewport.X;
    vp.TopLeftY = viewport.Y;
    vp.Width = viewport.Width;
    vp.Height = viewport.Height;
    vp.MinDepth = viewport.MinDepth;
    vp.MaxDepth = viewport.MaxDepth;
    CmdList->CmdList->RSSetViewports(1, &vp);
}

void CmdRenderPassD3D12::SetScissor(Rect scissor) noexcept {
    D3D12_RECT rect{};
    rect.left = scissor.X;
    rect.top = scissor.Y;
    rect.right = scissor.X + scissor.Width;
    rect.bottom = scissor.Y + scissor.Height;
    CmdList->CmdList->RSSetScissorRects(1, &rect);
}

void CmdRenderPassD3D12::SetStencilReference(uint8_t reference) noexcept {
    CmdList->CmdList->OMSetStencilRef(reference);
}

void CmdRenderPassD3D12::BindVertexBuffers(std::span<const VertexBufferBinding> bindings) noexcept {
    if (bindings.empty()) return;
    uint32_t lowest = std::numeric_limits<uint32_t>::max(), highest = 0;
    for (const auto& binding : bindings) {
        lowest = std::min(lowest, binding.Binding);
        highest = std::max(highest, binding.Binding);
    }
    if (highest >= D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT) return;
    const uint32_t slotCount = highest - lowest + 1;
    std::array<D3D12_VERTEX_BUFFER_VIEW, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> rawViews{};
    for (const VertexBufferBinding& binding : bindings) {
        const std::optional<uint32_t>& stride = BoundPso->VertexStrides[binding.Binding];
        if (!stride.has_value()) {
            continue;
        }
        const VertexBufferView& view = binding.View;
        const BufferD3D12* buffer = CastD3D12Object(view.Target);
        rawViews[binding.Binding - lowest] = D3D12_VERTEX_BUFFER_VIEW{
            .BufferLocation = buffer->GpuAddr + view.Offset,
            .SizeInBytes = static_cast<UINT>(view.Size),
            .StrideInBytes = stride.value()};
    }
    CmdList->CmdList->IASetVertexBuffers(lowest, slotCount, rawViews.data());
}

void CmdRenderPassD3D12::BindIndexBuffer(IndexBufferView ibv) noexcept {
    auto buf = CastD3D12Object(ibv.Target);
    D3D12_INDEX_BUFFER_VIEW view{};
    view.BufferLocation = buf->GpuAddr + ibv.Offset;
    view.SizeInBytes = static_cast<UINT>(std::min<uint64_t>(buf->RawDesc.Width - ibv.Offset, std::numeric_limits<UINT>::max()));
    view.Format = ibv.Stride == 2 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT;
    CmdList->CmdList->IASetIndexBuffer(&view);
}

void CmdRenderPassD3D12::BindGraphicsPipelineState(GraphicsPipelineState* pso) noexcept {
    auto ps = CastD3D12Object(pso);
    if (BoundPso == ps) {
        return;
    }
    if (BoundRs != ps->Layout) {
        CmdList->CmdList->SetGraphicsRootSignature(ps->Layout->GetNative());
        BoundRs = ps->Layout;
    }
    CmdList->CmdList->SetPipelineState(ps->Pso.Get());
    CmdList->CmdList->IASetPrimitiveTopology(ps->Topo);
    BoundPso = ps;
}

static bool BindShaderParameterSetD3D12(
    ID3D12GraphicsCommandList* cmdList,
    RootSigD3D12* destinationLayout,
    uint32_t groupIndex,
    ShaderParameterSetD3D12* set,
    std::span<const ShaderParameterDynamicOffset> dynamicOffsets,
    bool graphics) noexcept {
    const auto destinationGroup = destinationLayout->FindParameterGroup(groupIndex);
    if (!destinationGroup || destinationGroup->TableRoots.size() > set->Tables.size()) return false;
    const auto& destination = *destinationGroup.Get();
    for (size_t i = 0; i < destination.TableRoots.size(); ++i) {
        const auto& table = set->Tables[i];
        if (!table.SamplerIds.empty() && !table.SharedTable) return false;
        const auto handle = table.SharedTable ? (*table.SharedTable)->second.Descriptors.HandleGpu() : table.Descriptors.HandleGpu();
        if (graphics)
            cmdList->SetGraphicsRootDescriptorTable(destination.TableRoots[i], handle);
        else
            cmdList->SetComputeRootDescriptorTable(destination.TableRoots[i], handle);
    }
    for (const auto& offset : dynamicOffsets) {
        const auto& entries = set->Layout->Entries;
        const auto source = std::find_if(entries.begin(), entries.end(), [&](const auto& e) { return e.Binding == offset.BindingId; });
        if (source == entries.end() || source->RootIndex >= set->RootBindings.size() ||
            source->RootIndex >= destination.BufferRoots.size()) return false;
        const auto address = set->RootBindings[source->RootIndex] + offset.Offset;
        const auto root = destination.BufferRoots[source->RootIndex];
        switch (GetBindingRegisterClass(source->LogicalKind)) {
            case BindingRegisterClass::CBV:
                if (graphics)
                    cmdList->SetGraphicsRootConstantBufferView(root, address);
                else
                    cmdList->SetComputeRootConstantBufferView(root, address);
                break;
            case BindingRegisterClass::SRV:
                if (graphics)
                    cmdList->SetGraphicsRootShaderResourceView(root, address);
                else
                    cmdList->SetComputeRootShaderResourceView(root, address);
                break;
            case BindingRegisterClass::UAV:
                if (graphics)
                    cmdList->SetGraphicsRootUnorderedAccessView(root, address);
                else
                    cmdList->SetComputeRootUnorderedAccessView(root, address);
                break;
            default: Unreachable();
        }
    }
    return true;
}

void CmdRenderPassD3D12::BindShaderParameterSet(
    uint32_t groupIndex,
    ShaderParameterSet* set,
    std::span<const ShaderParameterDynamicOffset> dynamicOffsets) noexcept {
    BindShaderParameterSetD3D12(
        CmdList->CmdList.Get(),
        BoundRs,
        groupIndex,
        CastD3D12Object(set),
        dynamicOffsets,
        true);
}

static bool SetPushConstantsD3D12(CmdListD3D12* commandBuffer, RootSigD3D12* boundLayout,
                                  uint32_t pushId, uint32_t byteOffset, std::span<const byte> data, bool graphics) noexcept {
    const auto push = std::find_if(boundLayout->PushConstantBindings.begin(), boundLayout->PushConstantBindings.end(), [&](const auto& p) { return p.PushId == pushId; });
    if (push == boundLayout->PushConstantBindings.end()) return false;
    if (graphics)
        commandBuffer->CmdList->SetGraphicsRoot32BitConstants(push->RootParameterIndex, static_cast<uint32_t>(data.size() / 4), data.data(), byteOffset / 4);
    else
        commandBuffer->CmdList->SetComputeRoot32BitConstants(push->RootParameterIndex, static_cast<uint32_t>(data.size() / 4), data.data(), byteOffset / 4);
    return true;
}

bool CmdRenderPassD3D12::SetPushConstants(
    uint32_t pushId, uint32_t byteOffset,
    std::span<const byte> data) noexcept {
    return SetPushConstantsD3D12(
        CmdList,
        BoundRs,
        pushId, byteOffset,
        data,
        true);
}

void CmdRenderPassD3D12::Draw(uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance) noexcept {
    CmdList->CmdList->DrawInstanced(vertexCount, instanceCount, firstVertex, firstInstance);
}

void CmdRenderPassD3D12::DrawIndexed(uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t vertexOffset, uint32_t firstInstance) noexcept {
    CmdList->CmdList->DrawIndexedInstanced(indexCount, instanceCount, firstIndex, vertexOffset, firstInstance);
}

void CmdRenderPassD3D12::DrawIndirect(Buffer* argumentBuffer, uint64_t argumentOffset, uint32_t drawCount) noexcept {
    auto* buffer = CastD3D12Object(argumentBuffer);
    CmdList->CmdList->ExecuteIndirect(
        CmdList->Device->DrawIndirectSignature.Get(),
        drawCount,
        buffer->Buf.Get(),
        argumentOffset,
        nullptr,
        0);
}

void CmdRenderPassD3D12::DrawIndexedIndirect(Buffer* argumentBuffer, uint64_t argumentOffset, uint32_t drawCount) noexcept {
    auto* buffer = CastD3D12Object(argumentBuffer);
    CmdList->CmdList->ExecuteIndirect(
        CmdList->Device->DrawIndexedIndirectSignature.Get(),
        drawCount,
        buffer->Buf.Get(),
        argumentOffset,
        nullptr,
        0);
}

void CmdRenderPassD3D12::DrawIndexedIndirectCount(Buffer* argumentBuffer, uint64_t argumentOffset, Buffer* countBuffer, uint64_t countOffset, uint32_t maxDrawCount) noexcept {
    CmdList->CmdList->ExecuteIndirect(CmdList->Device->DrawIndexedIndirectSignature.Get(), maxDrawCount, CastD3D12Object(argumentBuffer)->Buf.Get(), argumentOffset, CastD3D12Object(countBuffer)->Buf.Get(), countOffset);
}

CmdComputePassD3D12::CmdComputePassD3D12(CmdListD3D12* cmdList) noexcept
    : CmdList(cmdList) {}

bool CmdComputePassD3D12::IsValid() const noexcept {
    return CmdList != nullptr;
}

void CmdComputePassD3D12::Destroy() noexcept {
    BoundRs = nullptr;
    BoundPso = nullptr;
    CmdList = nullptr;
}

CommandBuffer* CmdComputePassD3D12::GetCommandBuffer() const noexcept {
    return CmdList;
}

void CmdComputePassD3D12::BindComputePipelineState(ComputePipelineState* pso) noexcept {
    auto ps = CastD3D12Object(pso);
    if (BoundPso == ps) {
        return;
    }
    if (BoundRs != ps->Layout) {
        CmdList->CmdList->SetComputeRootSignature(ps->Layout->GetNative());
        BoundRs = ps->Layout;
    }
    CmdList->CmdList->SetPipelineState(ps->Pso.Get());
    BoundPso = ps;
}

void CmdComputePassD3D12::BindShaderParameterSet(
    uint32_t groupIndex,
    ShaderParameterSet* set,
    std::span<const ShaderParameterDynamicOffset> dynamicOffsets) noexcept {
    BindShaderParameterSetD3D12(
        CmdList->CmdList.Get(),
        BoundRs,
        groupIndex,
        CastD3D12Object(set),
        dynamicOffsets,
        false);
}

bool CmdComputePassD3D12::SetPushConstants(
    uint32_t pushId, uint32_t byteOffset,
    std::span<const byte> data) noexcept {
    return SetPushConstantsD3D12(
        CmdList,
        BoundRs,
        pushId, byteOffset,
        data,
        false);
}

void CmdComputePassD3D12::Dispatch(uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ) noexcept {
    CmdList->CmdList->Dispatch(groupCountX, groupCountY, groupCountZ);
}

void CmdComputePassD3D12::DispatchIndirect(Buffer* argumentBuffer, uint64_t argumentOffset) noexcept {
    auto* buffer = CastD3D12Object(argumentBuffer);
    CmdList->CmdList->ExecuteIndirect(
        CmdList->Device->DispatchIndirectSignature.Get(),
        1,
        buffer->Buf.Get(),
        argumentOffset,
        nullptr,
        0);
}

// == 各对象类实现 ==

BufferD3D12::BufferD3D12(
    DeviceD3D12* device,
    ComPtr<ID3D12Resource> buf,
    ComPtr<D3D12MA::Allocation> alloc) noexcept
    : Device(device),
      Buf(std::move(buf)),
      Alloc(std::move(alloc)) {
    BindingIdentity = device->NextBindingId.fetch_add(1, std::memory_order_relaxed);
    if (!BindingIdentity) RADRAY_ABORT("D3D12 binding identities exhausted");

    RawDesc = Buf->GetDesc();
    GpuAddr = Buf->GetGPUVirtualAddress();
}

bool BufferD3D12::IsValid() const noexcept {
    return Buf != nullptr;
}

BufferD3D12::~BufferD3D12() noexcept { Destroy(); }

void BufferD3D12::Destroy() noexcept {
    ExternalHandle.Reset();
    ExternalInfo.reset();
    if (MappedData) {
        const D3D12_RANGE noWrites{0, 0};
        Buf->Unmap(0, Memory == MemoryType::HostReadBack ? &noWrites : nullptr);
    }
    MappedData = nullptr;
    Buf = nullptr;
    Alloc = nullptr;
}

BufferMemoryProperties BufferD3D12::GetMemoryProperties() const noexcept { return Properties; }

Nullable<void*> BufferD3D12::GetMappedData() noexcept { return MappedData; }

bool BufferD3D12::FlushMappedRange(BufferRange) noexcept {
    return !Device->IsDeviceLost();
}

bool BufferD3D12::InvalidateMappedRange(BufferRange) noexcept {
    return !Device->IsDeviceLost();
}

void BufferD3D12::SetDebugName(std::string_view name) noexcept {
    Name = string(name);
    SetObjectName(name, Buf.Get(), Alloc.Get());
}

BufferDescriptor BufferD3D12::GetDesc() const noexcept {
    return BufferDescriptor{
        .Size = ReqSize,
        .Memory = Memory,
        .Usage = Usage,
        .Hints = Hints};
}

QueryPoolD3D12::QueryPoolD3D12(
    DeviceD3D12* device,
    ComPtr<ID3D12QueryHeap> heap,
    QueryType type,
    uint32_t count) noexcept
    : Device(device),
      Heap(std::move(heap)),
      Type(type),
      Count(count) {}

bool QueryPoolD3D12::IsValid() const noexcept {
    return Heap != nullptr;
}

void QueryPoolD3D12::Destroy() noexcept {
    Heap = nullptr;
}

void QueryPoolD3D12::SetDebugName(std::string_view name) noexcept {
    SetObjectName(name, Heap.Get());
}

QueryType QueryPoolD3D12::GetType() const noexcept {
    return Type;
}

uint32_t QueryPoolD3D12::GetCount() const noexcept {
    return Count;
}

TimestampQueryCalibration QueryPoolD3D12::GetTimestampCalibration(CommandQueue* queue_) const noexcept {
    auto queue = CastD3D12Object(queue_);
    uint64_t frequency = 0;
    if (HRESULT hr = queue->Queue->GetTimestampFrequency(&frequency);
        FAILED(hr) || frequency == 0) {
        RADRAY_ERR_LOG("ID3D12CommandQueue::GetTimestampFrequency failed: {} {}", GetErrorName(hr), hr);
        return {};
    }
    return TimestampQueryCalibration{
        .FrequencyHz = frequency,
        .TickPeriodNs = 1'000'000'000.0 / static_cast<double>(frequency)};
}

TextureD3D12::TextureD3D12(
    DeviceD3D12* device,
    ComPtr<ID3D12Resource> tex,
    ComPtr<D3D12MA::Allocation> alloc) noexcept
    : Device(device),
      Tex(std::move(tex)),
      Alloc(std::move(alloc)) {
    RawDesc = Tex->GetDesc();
}

bool TextureD3D12::IsValid() const noexcept {
    return Tex != nullptr;
}

void TextureD3D12::Destroy() noexcept {
    ExternalHandle.Reset();
    ExternalInfo.reset();
    Tex = nullptr;
    Alloc = nullptr;
}

void TextureD3D12::SetDebugName(std::string_view name) noexcept {
    Name = string(name);
    SetObjectName(name, Tex.Get(), Alloc.Get());
}

TextureDescriptor TextureD3D12::GetDesc() const noexcept {
    return TextureDescriptor{
        Dimension,
        static_cast<uint32_t>(RawDesc.Width),
        static_cast<uint32_t>(RawDesc.Height),
        static_cast<uint32_t>(RawDesc.DepthOrArraySize),
        RawDesc.MipLevels,
        RawDesc.SampleDesc.Count,
        Format,
        Memory,
        Usage,
        Hints};
}

TextureViewD3D12::TextureViewD3D12(
    DeviceD3D12* device,
    TextureD3D12* texture,
    CpuDescriptorHeapViewRAII heapView) noexcept
    : Device(device),
      Texture(texture),
      HeapView(std::move(heapView)) {
    BindingIdentity = device->NextBindingId.fetch_add(1, std::memory_order_relaxed);
    if (!BindingIdentity) RADRAY_ABORT("D3D12 binding identities exhausted");
}

bool TextureViewD3D12::IsValid() const noexcept {
    return HeapView.IsValid();
}

void TextureViewD3D12::Destroy() noexcept {
    HeapView.Destroy();
}

void TextureViewD3D12::SetDebugName(std::string_view name) noexcept {
    RADRAY_UNUSED(name);
}

bool Dxil::IsValid() const noexcept {
    return !Bytecode.empty();
}

void Dxil::Destroy() noexcept {
    Bytecode.clear();
    Bytecode.shrink_to_fit();
    Stages = ShaderStage::UNKNOWN;
}

D3D12_SHADER_BYTECODE Dxil::ToByteCode() const noexcept {
    return {Bytecode.data(), Bytecode.size()};
}

BindingGroupLayoutD3D12::~BindingGroupLayoutD3D12() noexcept { Destroy(); }
bool BindingGroupLayoutD3D12::IsValid() const noexcept { return Device != nullptr; }
void BindingGroupLayoutD3D12::Destroy() noexcept {
    Entries.clear();
    Tables.clear();
    Bindings.clear();
    RootOrder.clear();
    Device = nullptr;
}
void BindingGroupLayoutD3D12::SetDebugName(std::string_view name) noexcept { RADRAY_UNUSED(name); }
BindingGroupLayoutDescriptor BindingGroupLayoutD3D12::GetDesc() const noexcept { return {Bindings}; }
RootSigD3D12::~RootSigD3D12() noexcept { Destroy(); }
ID3D12RootSignature* RootSigD3D12::GetNative() const noexcept { return RootSignature.Get(); }
bool RootSigD3D12::IsValid() const noexcept { return RootSignature != nullptr; }
void RootSigD3D12::Destroy() noexcept {
    RootSignature.Reset();
    ParameterGroups.clear();
    PushConstantBindings.clear();
    Groups.clear();
    Pushes.clear();
    Device = nullptr;
}
void RootSigD3D12::SetDebugName(std::string_view name) noexcept { SetObjectName(name, GetNative()); }
PipelineLayoutDescriptor RootSigD3D12::GetDesc() const noexcept { return {Groups, Pushes}; }
Nullable<const ShaderParameterGroupLayoutD3D12*> RootSigD3D12::FindParameterGroup(uint32_t slot) const noexcept {
    const auto it = std::find_if(ParameterGroups.begin(), ParameterGroups.end(), [&](const auto& g) { return g.GroupSlot == slot; });
    return it == ParameterGroups.end() ? Nullable<const ShaderParameterGroupLayoutD3D12*>{nullptr} : &*it;
}

GraphicsPsoD3D12::GraphicsPsoD3D12(
    DeviceD3D12* device,
    RootSigD3D12* layout,
    ComPtr<ID3D12PipelineState> pso,
    std::array<std::optional<uint32_t>, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> vertexStrides,
    D3D12_PRIMITIVE_TOPOLOGY topo) noexcept
    : Device(device),
      Layout(layout),
      Pso(std::move(pso)),
      VertexStrides(vertexStrides),
      Topo(topo) {}

bool GraphicsPsoD3D12::IsValid() const noexcept {
    return Pso != nullptr;
}

void GraphicsPsoD3D12::Destroy() noexcept {
    Pso = nullptr;
    Layout = nullptr;
}

void GraphicsPsoD3D12::SetDebugName(std::string_view name) noexcept {
    SetObjectName(name, Pso.Get());
}

Nullable<PipelineLayout*> GraphicsPsoD3D12::GetLayout() const noexcept {
    return IsValid() ? Layout : nullptr;
}

ComputePsoD3D12::ComputePsoD3D12(
    DeviceD3D12* device,
    RootSigD3D12* layout,
    ComPtr<ID3D12PipelineState> pso) noexcept
    : Device(device),
      Layout(layout),
      Pso(std::move(pso)) {}

bool ComputePsoD3D12::IsValid() const noexcept {
    return Pso != nullptr;
}

void ComputePsoD3D12::Destroy() noexcept {
    Pso = nullptr;
    Layout = nullptr;
}

void ComputePsoD3D12::SetDebugName(std::string_view name) noexcept {
    SetObjectName(name, Pso.Get());
}

Nullable<PipelineLayout*> ComputePsoD3D12::GetLayout() const noexcept {
    return IsValid() ? Layout : nullptr;
}

SamplerD3D12::SamplerD3D12(
    DeviceD3D12* device,
    CpuDescriptorHeapViewRAII heapView) noexcept
    : Device(device),
      SamplerView(std::move(heapView)), SamplerId(device->NextBindingId.fetch_add(1, std::memory_order_relaxed)) {
    if (!SamplerId) RADRAY_ABORT("D3D12 sampler identities exhausted");
}

bool SamplerD3D12::IsValid() const noexcept {
    return SamplerView.IsValid();
}

void SamplerD3D12::Destroy() noexcept {
    SamplerView.Destroy();
}

void SamplerD3D12::SetDebugName(std::string_view name) noexcept {
    Name = string(name);
}

ID3D12DescriptorHeap* GpuDescriptorAllocator::GetNative() const noexcept {
    return _heap->Get();
}

DescriptorHeap* GpuDescriptorAllocator::GetHeap() const noexcept {
    return _heap.get();
}

bool DXGIFactoryImpl::IsValidationEnabled() const noexcept {
    return ValidationEnabled;
}

GpuBackend DeviceD3D12::GetBackend() noexcept {
    return GpuBackend::D3D12;
}

GpuMemoryBudget DeviceD3D12::QueryMemoryBudget() const noexcept {
    D3D12MA::Budget local{}, shared{};
    MainAlloc->GetBudget(&local, &shared);
    GpuMemoryBudget budget{};
    budget.DeviceLocal = {local.BudgetBytes, local.UsageBytes};
    if (Features.UMA() || Features.GPUUploadHeapSupported()) budget.DeviceUpload = budget.DeviceLocal;
    if (!Features.UMA()) budget.HostShared = {shared.BudgetBytes, shared.UsageBytes};
    return budget;
}

uint64_t BufferD3D12::GetBindingIdentity() const noexcept { return BindingIdentity; }
uint64_t TextureViewD3D12::GetBindingIdentity() const noexcept { return BindingIdentity; }
uint64_t SamplerD3D12::GetBindingIdentity() const noexcept { return SamplerId; }

CapabilityValue DeviceD3D12::QueryCapability(std::string_view name) const noexcept {
    const bool hasFs = SUCCEEDED(Features.GetStatus());
    const uint32_t maxShaderModel = hasFs ? MapShaderModelD3D12(Features.HighestShaderModel()) : 0u;
    const bool waveOps = hasFs && Features.WaveOps() != FALSE;
    const bool native16 = hasFs && Features.Native16BitShaderOpsSupported() != FALSE;
    const bool int64Ops = hasFs && Features.Int64ShaderOps() != FALSE;
    const bool bufferInt64Atomics = maxShaderModel >= 0x66u && int64Ops;

    // --- Buffer / Texture / Copy / Host ---
    if (name == capabilities::MaxBufferSize.Name) {
        return CapabilityValue::From(GetMaxBufferSizeD3D12(DxgiAdapter.Get()));
    } else if (name == capabilities::MaxUniformBufferRange.Name) {
        return CapabilityValue::From(D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * uint64_t{16});
    } else if (name == capabilities::MaxStorageBufferRange.Name) {
        return CapabilityValue::From(uint64_t{0});
    } else if (name == capabilities::BufferCopyOffsetAlignment.Name) {
        return CapabilityValue::From(uint64_t{1});
    } else if (name == capabilities::TextureDataPlacementAlignment.Name) {
        return CapabilityValue::From(uint64_t{D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT});
    } else if (name == capabilities::TextureDataPitchAlignment.Name) {
        return CapabilityValue::From(uint32_t{D3D12_TEXTURE_DATA_PITCH_ALIGNMENT});
    } else if (name == capabilities::CBufferOffsetAlignment.Name) {
        return CapabilityValue::From(uint64_t{D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT});
    } else if (name == capabilities::StorageBufferOffsetAlignment.Name) {
        return CapabilityValue::From(uint64_t{4});
    } else if (name == capabilities::TexelBufferOffsetAlignment.Name) {
        return CapabilityValue::From(uint64_t{1});
    } else if (name == capabilities::HostCoherentAtomSize.Name) {
        return CapabilityValue::From(uint64_t{1});
    } else if (name == capabilities::MaxTexture1DDimension.Name) {
        return CapabilityValue::From(uint32_t{D3D12_REQ_TEXTURE1D_U_DIMENSION});
    } else if (name == capabilities::MaxTexture2DDimension.Name) {
        return CapabilityValue::From(uint32_t{D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION});
    } else if (name == capabilities::MaxTexture3DDimension.Name) {
        return CapabilityValue::From(uint32_t{D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION});
    } else if (name == capabilities::MaxTextureArrayLayers.Name) {
        return CapabilityValue::From(uint32_t{D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION});
    // --- Binding & Sampler ---
    } else if (name == capabilities::MaxPushConstantBytes.Name) {
        return CapabilityValue::From(uint32_t{D3D12_MAX_ROOT_COST * 4});
    } else if (name == capabilities::DescriptorIndexing.Name) {
        return CapabilityValue::From(maxShaderModel >= 0x60u);
    } else if (name == capabilities::MaxSamplerAnisotropy.Name) {
        return CapabilityValue::From(static_cast<float>(D3D12_REQ_MAXANISOTROPY));
    } else if (name == capabilities::MinSamplerLodBias.Name) {
        return CapabilityValue::From(static_cast<float>(D3D12_MIP_LOD_BIAS_MIN));
    } else if (name == capabilities::MaxSamplerLodBias.Name) {
        return CapabilityValue::From(static_cast<float>(D3D12_MIP_LOD_BIAS_MAX));
    } else if (name == capabilities::SamplerAnisotropy.Name) {
        return CapabilityValue::From(true);
    } else if (name == capabilities::SamplerAnisotropyPointMip.Name) {
        return CapabilityValue::From(Features.AnisoFilterWithPointMipSupported() != FALSE);
    } else if (name == capabilities::SamplerMirrorClampToEdge.Name) {
        return CapabilityValue::From(true);
    } else if (name == capabilities::SamplerFilterMinmax.Name) {
        return CapabilityValue::From(Features.TiledResourcesTier() >= D3D12_TILED_RESOURCES_TIER_2);
    } else if (name == capabilities::SamplerUnnormalizedCoordinates.Name) {
        return CapabilityValue::From(false);
    } else if (name == capabilities::SamplerIntegerBorderColor.Name) {
        return CapabilityValue::From(false);
    // --- Graphics, Raster & Resolve ---
    } else if (name == capabilities::MaxColorAttachments.Name) {
        return CapabilityValue::From(uint32_t{D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT});
    } else if (name == capabilities::MaxVertexInputBindings.Name) {
        return CapabilityValue::From(uint32_t{D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT});
    } else if (name == capabilities::MaxMultiviewViewCount.Name) {
        return CapabilityValue::From(uint32_t{0});
    } else if (name == capabilities::DepthResolveModes.Name) {
        return CapabilityValue::From(ResolveModes{ResolveMode::Average | ResolveMode::Min | ResolveMode::Max});
    } else if (name == capabilities::StencilResolveModes.Name) {
        return CapabilityValue::From(ResolveModes{ResolveMode::Min | ResolveMode::Max});
    } else if (name == capabilities::SampleRateShading.Name) {
        return CapabilityValue::From(true);
    } else if (name == capabilities::IsLayeredRenderingFromVertexShaderSupported.Name) {
        return CapabilityValue::From(SupportsLayeredRenderingFromVSD3D12(Device.Get()));
    } else if (name == capabilities::NarrowQuadrilateralLines.Name) {
        return CapabilityValue::From(SupportsNarrowQuadrilateralLinesD3D12(Device.Get(), Features));
    // --- Shader & Subgroup ---
    } else if (name == capabilities::MaxShaderModel.Name) {
        return CapabilityValue::From(maxShaderModel);
    } else if (name == capabilities::UavWriteStages.Name) {
        ShaderStages stages = ShaderStage::Pixel | ShaderStage::Compute;
        if (hasFs && Features.MaxSupportedFeatureLevel() >= D3D_FEATURE_LEVEL_11_1) {
            stages |= ShaderStage::Vertex;
        }
        return CapabilityValue::From(stages);
    } else if (name == capabilities::ShaderDemoteToHelperInvocation.Name) {
        return CapabilityValue::From(maxShaderModel >= 0x60u);
    } else if (name == capabilities::ShaderFloat16.Name) {
        return CapabilityValue::From(native16);
    } else if (name == capabilities::ShaderInt16.Name) {
        return CapabilityValue::From(native16);
    } else if (name == capabilities::ShaderInt8.Name) {
        return CapabilityValue::From(maxShaderModel >= 0x69u);
    } else if (name == capabilities::ShaderInt64.Name) {
        return CapabilityValue::From(int64Ops);
    } else if (name == capabilities::StorageBuffer16BitAccess.Name) {
        return CapabilityValue::From(native16);
    } else if (name == capabilities::StorageBuffer8BitAccess.Name) {
        return CapabilityValue::From(maxShaderModel >= 0x69u);
    } else if (name == capabilities::ShaderBufferInt64Atomics.Name) {
        return CapabilityValue::From(bufferInt64Atomics);
    } else if (name == capabilities::ShaderSharedInt64Atomics.Name) {
        return CapabilityValue::From(bufferInt64Atomics && Features.AtomicInt64OnGroupSharedSupported() != FALSE);
    } else if (name == capabilities::MinWaveLaneCount.Name) {
        return CapabilityValue::From(waveOps ? Features.WaveLaneCountMin() : 0u);
    } else if (name == capabilities::MaxWaveLaneCount.Name) {
        return CapabilityValue::From(waveOps ? Features.WaveLaneCountMax() : 0u);
    } else if (name == capabilities::SubgroupBasic.Name) {
        return CapabilityValue::From(waveOps);
    } else if (name == capabilities::SubgroupVote.Name) {
        return CapabilityValue::From(waveOps);
    } else if (name == capabilities::SubgroupArithmetic.Name) {
        return CapabilityValue::From(waveOps);
    } else if (name == capabilities::SubgroupBallot.Name) {
        return CapabilityValue::From(waveOps);
    } else if (name == capabilities::SubgroupShuffle.Name) {
        return CapabilityValue::From(waveOps);
    // --- Indirect, Barriers & Queries ---
    } else if (name == capabilities::MaxDrawIndirectCount.Name) {
        return CapabilityValue::From(std::numeric_limits<uint32_t>::max());
    } else if (name == capabilities::IndirectDraw.Name) {
        return CapabilityValue::From(true);
    } else if (name == capabilities::IndirectDrawCount.Name) {
        return CapabilityValue::From(true);
    } else if (name == capabilities::IndirectFirstInstance.Name) {
        return CapabilityValue::From(true);
    } else if (name == capabilities::IndirectDispatch.Name) {
        return CapabilityValue::From(true);
    } else if (name == capabilities::SubresourceBarriers.Name) {
        return CapabilityValue::From(true);
    } else if (name == capabilities::IndependentDepthStencilTransitions.Name) {
        return CapabilityValue::From(true);
    } else if (name == capabilities::TimestampQueries.Name) {
        return CapabilityValue::From(true);
    // --- TiledPass ---
    } else if (name == capabilities::SupportsNativeTiledPass.Name) {
        return CapabilityValue::From(false);
    } else if (name == capabilities::SupportsMemorylessAttachments.Name) {
        return CapabilityValue::From(false);
    }
    return {};
}

const GpuDeviceCapabilities& DeviceD3D12::GetCapabilities() const noexcept {
    return Capabilities;
}

TextureViewDescriptor TextureViewD3D12::GetDesc() const noexcept {
    return Desc;
}

ShaderStages Dxil::GetStages() const noexcept {
    return Stages;
}

bool ShaderParameterSetLayoutEntryD3D12::IsRootDescriptor() const noexcept {
    return Placement == D3D12BufferPlacement::RootDescriptor;
}

}  // namespace radray::gpu::d3d12
