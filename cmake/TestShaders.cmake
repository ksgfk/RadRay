include_guard(GLOBAL)

set(RADRAY_TEST_SHADER_DIR "${RADRAY_SOURCE_ROOT}/build/test_shaders" CACHE PATH
    "Directory of locally generated test shader fixtures")

function(radray_use_test_shaders target)
    target_compile_definitions(${target} PRIVATE RADRAY_TEST_SHADER_DIR="${RADRAY_TEST_SHADER_DIR}")
endfunction()

# Keep an explicitly selected compiler ahead of the default SDK in the preset.
# Headers-only configurations still support offline reflection without the runtime.
function(radray_discover_shader_tests target)
    if (RADRAY_DXC_ROOT AND TARGET RadRayDXC::Compiler)
        get_target_property(compiler RadRayDXC::Compiler IMPORTED_LOCATION)
        if (EXISTS "${compiler}")
            get_filename_component(runtime_dir "${compiler}" DIRECTORY)
            if (WIN32)
                set(search_path PATH)
            elseif (APPLE)
                set(search_path DYLD_LIBRARY_PATH)
            else()
                set(search_path LD_LIBRARY_PATH)
            endif()
            gtest_discover_tests(${target} PROPERTIES ENVIRONMENT_MODIFICATION "${search_path}=path_list_prepend:${runtime_dir}")
            return()
        endif()
    endif()
    gtest_discover_tests(${target})
endfunction()
