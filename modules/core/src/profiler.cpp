#include <radray/profiler.h>

namespace radray {
bool IsProfilerStarted() noexcept {
#ifdef RADRAY_ENABLE_PROFILER
    return tracy::IsProfilerStarted();
#else
    return false;
#endif
}

void StartupProfiler() noexcept {
#ifdef RADRAY_ENABLE_PROFILER
    if (!IsProfilerStarted()) tracy::StartupProfiler();
#endif
}

void ShutdownProfiler() noexcept {
#ifdef RADRAY_ENABLE_PROFILER
    if (IsProfilerStarted()) tracy::ShutdownProfiler();
#endif
}

ScopedProfiler::ScopedProfiler() noexcept : _owner(!IsProfilerStarted()) {
    if (_owner) StartupProfiler();
}

ScopedProfiler::~ScopedProfiler() noexcept {
    if (_owner) ShutdownProfiler();
}
}  // namespace radray
