add_library(radraygpu STATIC
    src/types.cpp
    src/capabilities.cpp
    src/bootstrap.cpp
    src/vulkan_extension.cpp
    src/tiled_pass.cpp
    src/validation.cpp
    src/low_latency.cpp
    src/swap_chain.cpp
    src/external_resource.cpp)
add_library(RadRay::gpu ALIAS radraygpu)
set_target_properties(radraygpu PROPERTIES EXPORT_NAME gpu)
target_include_directories(radraygpu PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(radraygpu PUBLIC RadRay::core)
radray_default_compile_flags(radraygpu)
radray_enable_unity_build(radraygpu)
radray_optimize_flags_library(radraygpu)
radray_set_build_path(radraygpu)

if (RADRAY_BUILD_TESTS)
    add_subdirectory(tests)
endif()
