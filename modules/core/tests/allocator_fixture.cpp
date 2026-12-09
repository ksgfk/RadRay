#include <radray/memory.h>
#include <radray/platform.h>
#include <mimalloc.h>

#ifdef RADRAY_PLATFORM_WINDOWS
#define FIXTURE_EXPORT __declspec(dllexport)
#else
#define FIXTURE_EXPORT __attribute__((visibility("default")))
#endif

extern "C" FIXTURE_EXPORT bool RadRayAllocatorFixture() {
    auto* block = radray::Malloc(4096);
    bool owned = mi_any_heap_contains(block);
    radray::Free(block);
    return owned && mi_option_is_enabled(mi_option_destroy_on_exit);
}
