set(RADRAY_RUNTIME_SHADER_UNITS
    material
    material_parameter_binding_map
    pipeline_layout_registry
    pso_cache
    scene
    shader_asset)
file(GLOB RADRAY_RUNTIME_INC CONFIGURE_DEPENDS "include/radray/runtime/*.h")
file(GLOB RADRAY_RUNTIME_SRC CONFIGURE_DEPENDS "src/*.cpp")
if (NOT RADRAY_BUILD_SHADER)
    foreach(unit IN LISTS RADRAY_RUNTIME_SHADER_UNITS)
        list(REMOVE_ITEM RADRAY_RUNTIME_INC "${CMAKE_CURRENT_SOURCE_DIR}/include/radray/runtime/${unit}.h")
        list(REMOVE_ITEM RADRAY_RUNTIME_SRC "${CMAKE_CURRENT_SOURCE_DIR}/src/${unit}.cpp")
    endforeach()
endif()

add_library(radrayruntime STATIC ${RADRAY_RUNTIME_SRC} ${RADRAY_RUNTIME_INC})
add_library(RadRay::runtime ALIAS radrayruntime)
set_target_properties(radrayruntime PROPERTIES EXPORT_NAME runtime)
target_include_directories(radrayruntime PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
if (RADRAY_BUILD_SHADER)
    target_compile_definitions(radrayruntime PUBLIC RADRAY_RUNTIME_HAS_SHADER=1)
    target_link_libraries(radrayruntime
        PUBLIC RadRay::gpu RadRay::shader
        PRIVATE RadRay::gpu_impl $<$<PLATFORM_ID:Windows>:dxgi;user32>)
else()
    target_compile_definitions(radrayruntime PUBLIC RADRAY_RUNTIME_HAS_SHADER=0)
    target_link_libraries(radrayruntime
        PUBLIC RadRay::gpu
        PRIVATE RadRay::gpu_impl $<$<PLATFORM_ID:Windows>:dxgi;user32>)
endif()
radray_default_compile_flags(radrayruntime)
radray_enable_unity_build(radrayruntime)
radray_optimize_flags_library(radrayruntime)
radray_set_build_path(radrayruntime)

if (RADRAY_BUILD_TESTS AND RADRAY_BUILD_SHADER)
    add_subdirectory(tests)
endif()
