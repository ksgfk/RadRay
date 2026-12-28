#pragma once

// Instrumentation entry point for the whole codebase. Business code uses only these macros and never
// includes the profiler backend directly, so the backend can be swapped or compiled out per configuration.
//
// Contract:
// - RADRAY_PROFILE_SCOPE()          zone named after the enclosing function.
// - RADRAY_PROFILE_SCOPE_N("lit")   zone with a string-literal name (must have static storage).
// - RADRAY_PROFILE_SCOPE_DYN(sv)    zone whose name is a runtime std::string_view (copied by the profiler).
// - RADRAY_PROFILE_FRAME()          marks the end of one frame on the calling thread.
// - RADRAY_PROFILE_PLOT("name", v)  plots a numeric value under a string-literal series name.
// - RADRAY_PROFILE_THREAD("name")   names the calling thread (string literal).
// - RADRAY_PROFILE_MESSAGE(sv)      appends a text message to the timeline.
// All macros expand to nothing when RADRAY_ENABLE_PROFILER is undefined. Zones are cheap (tens of ns)
// but not free; keep them at the granularity of frame stages, passes and per-draw batches, not per element.

#include <cstring>
#include <string_view>

namespace radray {
// Serialize startup/shutdown outside the loader lock, with instrumented threads stopped.
void StartupProfiler() noexcept;
void ShutdownProfiler() noexcept;
bool IsProfilerStarted() noexcept;

class ScopedProfiler {
public:
    ScopedProfiler() noexcept;
    ~ScopedProfiler() noexcept;
    ScopedProfiler(const ScopedProfiler&) = delete;
    ScopedProfiler& operator=(const ScopedProfiler&) = delete;

private:
    bool _owner;
};
}  // namespace radray

#ifdef RADRAY_ENABLE_PROFILER

#include <tracy/Tracy.hpp>

#define RADRAY_PROFILE_SCOPE() ZoneScoped
#define RADRAY_PROFILE_SCOPE_N(name) ZoneScopedN(name)
// ZoneTransient copies the runtime name into the zone event. ZoneScoped+ZoneName keeps the
// function name as the exported identity, so csvexport/stats collapse every pass together.
#define RADRAY_PROFILE_SCOPE_DYN(name)                                                                                          \
    const std::string_view radray_profile_dyn_name_{name};                                                                     \
    SuppressVarShadowWarning(tracy::ScopedZone ___tracy_scoped_zone(                                                          \
        TracyLine, TracyFile, strlen(TracyFile), TracyFunction, strlen(TracyFunction),                                           \
        radray_profile_dyn_name_.data() != nullptr ? radray_profile_dyn_name_.data() : "",                                      \
        radray_profile_dyn_name_.size(), TRACY_CALLSTACK, true))
#define RADRAY_PROFILE_FRAME() FrameMark
#define RADRAY_PROFILE_PLOT(name, value) TracyPlot(name, value)
#define RADRAY_PROFILE_COUNTER_INC(value) (++(value))
#define RADRAY_PROFILE_COUNTER_DEC(value) (--(value))
#define RADRAY_PROFILE_COUNTER_ADD(value, amount) ((value) += (amount))
#define RADRAY_PROFILE_THREAD(name) tracy::SetThreadName(name)
#define RADRAY_PROFILE_MESSAGE(text)                                          \
    do {                                                                      \
        const std::string_view radray_profile_msg_{text};                     \
        TracyMessage(radray_profile_msg_.data(), radray_profile_msg_.size()); \
    } while (false)

#else

#define RADRAY_PROFILE_SCOPE()
#define RADRAY_PROFILE_SCOPE_N(name)
#define RADRAY_PROFILE_SCOPE_DYN(name) ((void)0)
#define RADRAY_PROFILE_FRAME()
#define RADRAY_PROFILE_PLOT(name, value) ((void)0)
#define RADRAY_PROFILE_COUNTER_INC(value) ((void)0)
#define RADRAY_PROFILE_COUNTER_DEC(value) ((void)0)
#define RADRAY_PROFILE_COUNTER_ADD(value, amount) ((void)0)
#define RADRAY_PROFILE_THREAD(name) ((void)0)
#define RADRAY_PROFILE_MESSAGE(text) ((void)0)

#endif
