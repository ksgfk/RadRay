add_executable(test_radray_gpu_impl
    gpu_test_fixture.cpp
    test_device.cpp
    test_buffer.cpp
    test_compute_binding.cpp
    test_render_pass.cpp
    test_texture_view.cpp
    test_texture_upload.cpp
    test_sampler_table.cpp
    test_external_resource.cpp
    test_vulkan_device_features.cpp
    test_swapchain.cpp
    test_vulkan_swapchain.cpp)
target_link_libraries(test_radray_gpu_impl PRIVATE radraygpu_impl radray_gtest_main $<$<BOOL:${RADRAY_ENABLE_D3D12}>:d3d11>)
if (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND TARGET radraywindow AND RADRAY_ENABLE_VULKAN)
    target_link_libraries(test_radray_gpu_impl PRIVATE radraywindow)
    if (RADRAY_ENABLE_XCB AND RADRAY_ENABLE_XLIB)
        pkg_check_modules(RadRayXlibTest REQUIRED IMPORTED_TARGET x11)
        target_link_libraries(test_radray_gpu_impl PRIVATE PkgConfig::RadRayXlibTest)
        target_compile_definitions(test_radray_gpu_impl PRIVATE RADRAY_ENABLE_XLIB)
        set_source_files_properties(test_swapchain.cpp PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)
    endif()
    target_compile_definitions(test_radray_gpu_impl PRIVATE
        RADRAY_TEST_LINUX_WINDOW
        $<$<BOOL:${RADRAY_ENABLE_XCB}>:RADRAY_ENABLE_XCB>
        $<$<BOOL:${RADRAY_ENABLE_WAYLAND}>:RADRAY_ENABLE_WAYLAND>)
endif()
radray_default_compile_flags(test_radray_gpu_impl)
radray_optimize_flags_binary(test_radray_gpu_impl)
radray_set_build_path(test_radray_gpu_impl)
radray_use_test_shaders(test_radray_gpu_impl)
target_precompile_headers(test_radray_gpu_impl PRIVATE <radray/gpu/types.h>)
gtest_discover_tests(test_radray_gpu_impl)
