add_executable(radray_shader_worker
    shader_worker.cpp
    "${RADRAY_SOURCE_ROOT}/modules/shader/src/diagnostic_result.cpp"
    "${RADRAY_SOURCE_ROOT}/modules/shader/src/dxc_compiler.cpp")
target_link_libraries(radray_shader_worker PRIVATE RadRay::gpu RadRayDXC::Headers)
target_include_directories(radray_shader_worker PRIVATE "${RADRAY_SOURCE_ROOT}/modules/shader/src"
    "${RADRAY_SOURCE_ROOT}/modules/shader/include")
radray_default_compile_flags(radray_shader_worker)
radray_set_build_path(radray_shader_worker)
add_dependencies(radrayshader radray_shader_worker)
