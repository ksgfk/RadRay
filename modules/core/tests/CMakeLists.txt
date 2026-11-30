# test_inline_vector.cpp 替换全局 operator new/delete，不能和其它用例共享进程映像。
set(radray_core_test_sources
    test_allocator.cpp
    test_basic_math.cpp
    test_binary_io.cpp
    test_channel.cpp
    test_coroutine.cpp
    test_enum_flags.cpp
    test_file.cpp
    test_guid.cpp
    test_hash.cpp
    test_image_data.cpp
    test_intrusive_ptr.cpp
    test_json.cpp
    test_logger.cpp
    test_memory.cpp
    test_nullable.cpp
    test_runtime_type.cpp
    test_scope_guard.cpp
    test_sparse_set.cpp
    test_structured_buffer.cpp
    test_text_encoding.cpp
    test_utility.cpp
    test_uri.cpp
    test_wavefront_obj.cpp
    test_xml.cpp)
if (RADRAY_ENABLE_LIBPNG)
    list(APPEND radray_core_test_sources test_img_rw.cpp)
endif()
if (RADRAY_ENABLE_LIBJPEG)
    list(APPEND radray_core_test_sources test_jpeg.cpp)
endif()
if (WIN32 AND RADRAY_ENABLE_MIMALLOC AND RADRAY_DEPENDENCY_TRIPLET MATCHES "-staticcrt$")
    list(APPEND radray_core_test_sources test_memory_override.cpp)
endif()

add_executable(test_radray_core ${radray_core_test_sources})
if (UNIX)
    add_library(radray_dynamic_library_fixture SHARED dynamic_library_fixture.c)
    radray_default_compile_flags(radray_dynamic_library_fixture)
    radray_set_build_path(radray_dynamic_library_fixture)
    add_dependencies(test_radray_core radray_dynamic_library_fixture)
    target_sources(test_radray_core PRIVATE test_dynamic_library.cpp)
    target_compile_definitions(test_radray_core PRIVATE
        RADRAY_DYNAMIC_LIBRARY_FIXTURE_NAME="$<TARGET_FILE_NAME:radray_dynamic_library_fixture>")
endif()
target_link_libraries(test_radray_core PRIVATE radraycore GTest::gtest_main)
radray_default_compile_flags(test_radray_core)
radray_optimize_flags_binary(test_radray_core)
radray_set_build_path(test_radray_core)
radray_load_mimalloc_early(test_radray_core)
gtest_discover_tests(test_radray_core)

# This executable owns new/delete. Build only its header and logging dependencies,
# without radraycore's transitive mimalloc override.
add_executable(test_inline_vector test_inline_vector.cpp ../src/logger.cpp)
target_include_directories(test_inline_vector PRIVATE ../include)
target_compile_features(test_inline_vector PRIVATE cxx_std_20)
target_compile_definitions(test_inline_vector PRIVATE $<$<NOT:$<CONFIG:Release>>:RADRAY_IS_DEBUG>)
target_link_libraries(test_inline_vector PRIVATE fmt::fmt spdlog::spdlog GTest::gtest_main)
radray_default_compile_flags(test_inline_vector)
radray_optimize_flags_binary(test_inline_vector)
radray_set_build_path(test_inline_vector)
gtest_discover_tests(test_inline_vector)
