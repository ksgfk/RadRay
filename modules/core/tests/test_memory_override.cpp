#include <cstdlib>
#include <new>
#include <gtest/gtest.h>
#include <mimalloc.h>
#include <radray/memory.h>
#include <radray/dynamic_library.h>
#include <radray/file.h>
#include <radray/platform.h>
#ifdef RADRAY_PLATFORM_WINDOWS
#include <radray/win32_headers.h>
#elif defined(RADRAY_PLATFORM_LINUX)
#include <unistd.h>
#include <fstream>
#endif
#include <radray/types.h>

namespace radray {
TEST(MimallocOwnershipTest, OnlyExplicitAllocatorsUsePrivateHeap) {
    void* crt = std::malloc(128);
    void* object = ::operator new(128);
    void* block = Malloc(128);
    void* aligned = AlignedAlloc(64, 128);
    HeapMemoryResource resource;
    void* pmr = resource.allocate(128);
    EXPECT_FALSE(mi_any_heap_contains(crt));
    EXPECT_FALSE(mi_any_heap_contains(object));
    EXPECT_TRUE(mi_any_heap_contains(block));
    EXPECT_TRUE(mi_any_heap_contains(aligned));
    EXPECT_TRUE(mi_any_heap_contains(pmr));
    EXPECT_TRUE(mi_any_heap_contains(vector<int>(128).data()));
    EXPECT_TRUE(mi_any_heap_contains(string(128, 'x').data()));
    std::free(crt);
    ::operator delete(object);
    Free(block);
    AlignedFree(aligned);
    resource.deallocate(pmr, 128);
}
#if defined(RADRAY_PLATFORM_WINDOWS) || defined(RADRAY_PLATFORM_LINUX)
namespace {
uint64_t VirtualBytes() {
#ifdef RADRAY_PLATFORM_WINDOWS
    MEMORY_BASIC_INFORMATION region{};
    uintptr_t addr = 0;
    uint64_t bytes = 0;
    while (VirtualQuery(reinterpret_cast<const void*>(addr), &region, sizeof(region))) {
        if (region.State != MEM_FREE) bytes += region.RegionSize;
        addr += region.RegionSize;
    }
    return bytes;
#else
    uint64_t pages{};
    std::ifstream("/proc/self/statm") >> pages;
    return pages * static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
#endif
}
}  // namespace

TEST(MimallocOwnershipTest, RepeatedModuleUnloadReleasesPrivateArenas) {
    const auto path = PathToUtf8(GetExecutableDirectory() / RADRAY_ALLOCATOR_FIXTURE);
    ASSERT_TRUE(path);
    {
        DynamicLibrary warm{*path};
        ASSERT_TRUE(warm.IsValid());
    }
    const auto baseline = VirtualBytes();
    ASSERT_GT(baseline, 0u);
    for (int i = 0; i < 110; ++i) {
        DynamicLibrary module{*path};
        ASSERT_TRUE(module.IsValid());
        if (i % 2) {
            auto probe = module.GetFunction<bool (*)()>("RadRayAllocatorFixture");
            ASSERT_NE(probe, nullptr);
            ASSERT_TRUE(probe());
        }
    }
    EXPECT_LE(VirtualBytes(), baseline + 64ull * 1024 * 1024);
}
#endif
}  // namespace radray
