#include <radray/memory.h>

#include <radray/platform.h>

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <new>

#include <radray/nullable.h>

#ifdef RADRAY_ENABLE_MIMALLOC
#include <mimalloc.h>
#if defined(RADRAY_PLATFORM_WINDOWS)
#include <radray/platform/win32_headers.h>
extern "C" IMAGE_DOS_HEADER __ImageBase;
static int ConfigureAllocator() noexcept {
    if (reinterpret_cast<HMODULE>(&__ImageBase) != GetModuleHandleW(nullptr))
        mi_option_enable(mi_option_destroy_on_exit);
    return 0;
}
#pragma section(".CRT$XIB", long, read)
extern "C" __declspec(allocate(".CRT$XIB")) int (*const radray_module_allocator)() = ConfigureAllocator;
#else
#include <dlfcn.h>
#ifdef RADRAY_PLATFORM_APPLE
#include <mach-o/dyld.h>
#else
#include <link.h>
#endif
extern "C" __attribute__((constructor, visibility("hidden"))) void radray_module_allocator() noexcept {
    Dl_info image{};
    if (!dladdr(reinterpret_cast<const void*>(&radray_module_allocator), &image)) return;
#ifdef RADRAY_PLATFORM_APPLE
    const bool executable = image.dli_fbase == _dyld_get_image_header(0);
#else
    // The first ELF object is the main executable, including for non-PIE binaries.
    const bool executable = dl_iterate_phdr([](dl_phdr_info* info, size_t, void* base) {
                                for (size_t i = 0; i < info->dlpi_phnum; ++i) {
                                    const auto& ph = info->dlpi_phdr[i];
                                    if (ph.p_type == PT_LOAD && info->dlpi_addr + ph.p_vaddr == reinterpret_cast<uintptr_t>(base)) return 1;
                                }
                                return 2;
                            },
                                            image.dli_fbase) == 1;
#endif
    if (!executable) mi_option_enable(mi_option_destroy_on_exit);
}
#endif
#endif

namespace radray {

#ifdef RADRAY_ENABLE_MIMALLOC
void* Malloc(size_t size) noexcept {
    return mi_malloc(size);
}

void Free(void* ptr) noexcept {
    mi_free(ptr);
}

void* AlignedAlloc(size_t alignment, size_t size) noexcept {
    return mi_malloc_aligned(size, alignment);
}

void AlignedFree(void* ptr) noexcept {
    mi_free(ptr);
}
#else
void* Malloc(size_t size) noexcept {
    return std::malloc(size);
}

void Free(void* ptr) noexcept {
    std::free(ptr);
}

#ifdef RADRAY_PLATFORM_WINDOWS
void* AlignedAlloc(size_t alignment, size_t size) noexcept {
    return _aligned_malloc(size, alignment);
}

void AlignedFree(void* ptr) noexcept {
    _aligned_free(ptr);
}
#else
void* AlignedAlloc(size_t alignment, size_t size) noexcept {
    if (!alignment || (alignment & (alignment - 1))) return nullptr;
    void* storage{};
    return posix_memalign(&storage, std::max(alignment, sizeof(void*)), size) == 0 ? storage : nullptr;
}

void AlignedFree(void* ptr) noexcept {
    std::free(ptr);
}
#endif
#endif

void* HeapMemoryResource::do_allocate(size_t bytes, size_t alignment) {
    alignment = std::max(alignment, alignof(std::max_align_t));
    bytes = std::max(bytes, size_t{1});
    Nullable<void*> storage{nullptr};
    if (bytes <= std::numeric_limits<size_t>::max() - (alignment - 1)) {
        const size_t alignedBytes = (bytes + alignment - 1) & ~(alignment - 1);
        storage = AlignedAlloc(alignment, alignedBytes);
    }
    if (!storage) throw std::bad_alloc{};
    return storage.Get();
}

void HeapMemoryResource::do_deallocate(void* storage, size_t, size_t) {
    AlignedFree(storage);
}

bool HeapMemoryResource::do_is_equal(const std::pmr::memory_resource& other) const noexcept {
    return this == &other;
}

}  // namespace radray
