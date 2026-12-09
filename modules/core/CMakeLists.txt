file(GLOB_RECURSE RADRAY_CORE_SRC CONFIGURE_DEPENDS "src/*.cpp")
file(GLOB_RECURSE RADRAY_CORE_INC CONFIGURE_DEPENDS "include/*.h")

add_library(radraycore STATIC ${RADRAY_CORE_SRC} ${RADRAY_CORE_INC})
if (RADRAY_ENABLE_LIBPNG)
    target_sources(radraycore PRIVATE src/png_codec.c)
endif()
if (RADRAY_ENABLE_LIBJPEG)
    target_sources(radraycore PRIVATE src/jpeg_codec.c)
endif()
add_library(RadRay::core ALIAS radraycore)
set_target_properties(radraycore PROPERTIES EXPORT_NAME core)
target_include_directories(radraycore PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_compile_features(radraycore PUBLIC cxx_std_20)
target_compile_definitions(radraycore PUBLIC
    $<$<NOT:$<CONFIG:Release>>:RADRAY_IS_DEBUG>)
target_link_libraries(radraycore PUBLIC
    fmt::fmt
    magic_enum::magic_enum
    Eigen3::Eigen
    Pal::Sigslot
    STDEXEC::stdexec
    ${RADRAY_MIMALLOC_LIBRARIES}
    $<$<BOOL:${RADRAY_ENABLE_PROFILER}>:Tracy::TracyClient>)
target_link_libraries(radraycore PRIVATE
    ${CMAKE_DL_LIBS}
    spdlog::spdlog
    xxHash::xxhash
    yyjson::yyjson
    pugixml::static
    $<$<PLATFORM_ID:Windows>:ole32>
    $<$<BOOL:${RADRAY_ENABLE_LIBPNG}>:PNG::PNG>
    $<$<BOOL:${RADRAY_ENABLE_LIBJPEG}>:JPEG::JPEG>)
target_compile_definitions(radraycore PUBLIC
    $<$<BOOL:${RADRAY_ENABLE_MIMALLOC}>:RADRAY_ENABLE_MIMALLOC>
    $<$<BOOL:${RADRAY_ENABLE_PROFILER}>:RADRAY_ENABLE_PROFILER>
    $<$<BOOL:${RADRAY_ENABLE_LIBPNG}>:RADRAY_ENABLE_PNG>
    $<$<BOOL:${RADRAY_ENABLE_LIBJPEG}>:RADRAY_ENABLE_JPEG>)
if (NOT WIN32)
    # Consumers instantiate C++ templates in their own image as well.
    target_compile_options(radraycore INTERFACE "$<$<COMPILE_LANG_AND_ID:CXX,GNU>:-fno-gnu-unique>")
endif()
if (RADRAY_ENABLE_MIMALLOC)
    set(shared_image "$<OR:$<STREQUAL:$<TARGET_PROPERTY:TYPE>,SHARED_LIBRARY>,$<STREQUAL:$<TARGET_PROPERTY:TYPE>,MODULE_LIBRARY>>")
    if (MSVC)
        target_link_options(radraycore INTERFACE "$<${shared_image}:/INCLUDE:radray_module_allocator>")
    elseif(APPLE)
        target_link_options(radraycore INTERFACE "$<${shared_image}:LINKER:-u,_radray_module_allocator>")
    else()
        target_link_options(radraycore INTERFACE "$<${shared_image}:LINKER:-u,radray_module_allocator>"
            "$<${shared_image}:LINKER:--exclude-libs,$<TARGET_FILE_NAME:mimalloc-static>>")
    endif()
endif()
radray_default_compile_flags(radraycore)
radray_enable_unity_build(radraycore)
radray_optimize_flags_library(radraycore)
radray_set_build_path(radraycore)

if (RADRAY_BUILD_TESTS)
    add_subdirectory(tests)
endif()
