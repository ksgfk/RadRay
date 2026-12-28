if (NOT RADRAY_INSTALL)
    return()
endif()
include(CMakePackageConfigHelpers)
set(RADRAY_INSTALL_CMAKEDIR "${CMAKE_INSTALL_LIBDIR}/cmake/RadRay")
foreach(directory CMAKE_INSTALL_INCLUDEDIR CMAKE_INSTALL_LIBDIR CMAKE_INSTALL_BINDIR CMAKE_INSTALL_DATADIR)
    if (IS_ABSOLUTE "${${directory}}")
        message(FATAL_ERROR "RadRay relocatable installation requires a relative ${directory}")
    endif()
endforeach()
set(RADRAY_AVAILABLE_COMPONENTS "")
foreach(component core gpu gpu_impl shader window runtime)
    if (TARGET radray${component})
        list(APPEND RADRAY_AVAILABLE_COMPONENTS ${component})
    endif()
endforeach()
if (TARGET radray_shader_compile)
    list(APPEND RADRAY_AVAILABLE_COMPONENTS tools)
endif()

if (TARGET radray_shader_reflect)
    list(APPEND RADRAY_AVAILABLE_COMPONENTS reflector_tools)
endif()

set(RADRAY_HAS_SHADER OFF)
if ("shader" IN_LIST RADRAY_AVAILABLE_COMPONENTS)
    set(RADRAY_HAS_SHADER ON)
endif()
# Prevent incompatible configurations from being installed into the same prefix.
set(identity "${CMAKE_CXX_COMPILER_ID};${CMAKE_CXX_COMPILER_VERSION};${CMAKE_CXX_COMPILER};${CMAKE_SYSTEM_NAME};${CMAKE_SYSTEM_PROCESSOR};${CMAKE_SIZEOF_VOID_P};${CMAKE_GENERATOR_PLATFORM};${CMAKE_MSVC_RUNTIME_LIBRARY};${CMAKE_OSX_ARCHITECTURES};${CMAKE_POSITION_INDEPENDENT_CODE};${RADRAY_AVAILABLE_COMPONENTS};${CMAKE_INSTALL_INCLUDEDIR};${CMAKE_INSTALL_LIBDIR};${CMAKE_INSTALL_BINDIR};${CMAKE_INSTALL_DATADIR};RADRAY_LTO_ENABLED=${RADRAY_LTO_ENABLED}")
get_cmake_property(variables VARIABLES)
foreach(key IN LISTS variables)
    if (key MATCHES "^RADRAY_ENABLE_" OR key MATCHES "^CMAKE_(CXX_FLAGS|C_FLAGS)($|_)")
        string(APPEND identity ";${key}=${${key}}")
    endif()
endforeach()
set(implementation_globs
    "${RADRAY_SOURCE_ROOT}/modules/*/include/*.h"
    "${RADRAY_SOURCE_ROOT}/modules/*/src/*.cpp"
    "${RADRAY_SOURCE_ROOT}/modules/*/src/*.h"
    "${RADRAY_SOURCE_ROOT}/modules/*/src/*.m"
    "${RADRAY_SOURCE_ROOT}/modules/*/src/*.mm"
    "${RADRAY_SOURCE_ROOT}/tools/shader_worker/*.cpp"
    "${RADRAY_SOURCE_ROOT}/tools/shader_compile/*.cpp"
    "${RADRAY_SOURCE_ROOT}/tools/shader_reflect/*.cpp"
    "${RADRAY_SOURCE_ROOT}/tools/shader_reflect/*.h")
if (RADRAY_HAS_SHADER)
    list(APPEND implementation_globs "${RADRAY_SOURCE_ROOT}/shaderlib/*.hlsli")
endif()
file(GLOB_RECURSE implementation_files CONFIGURE_DEPENDS ${implementation_globs})
list(SORT implementation_files)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${implementation_files})
foreach(file IN LISTS implementation_files)
    file(RELATIVE_PATH relative "${RADRAY_SOURCE_ROOT}" "${file}")
    file(SHA256 "${file}" hash)
    string(APPEND identity ";${relative}=${hash}")
endforeach()
string(SHA256 RADRAY_INSTALL_IDENTITY "${identity}")
configure_file("${CMAKE_CURRENT_LIST_DIR}/InstallGuard.cmake.in" "${RADRAY_BINARY_ROOT}/InstallGuard.cmake" @ONLY)
install(SCRIPT "${RADRAY_BINARY_ROOT}/InstallGuard.cmake")
if (TARGET radray_shader_worker)
    install(TARGETS radray_shader_worker RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}/$<CONFIG>")
endif()

set(_radray_dep_root "${RADRAY_DEPENDENCY_ROOT}")
if (NOT _radray_dep_root)
    set(_radray_dep_root "${RADRAY_SOURCE_ROOT}/SDKs")
endif()
set(RADRAY_DEPENDENCY_HINT_PATHS "")
foreach(component IN LISTS RADRAY_AVAILABLE_COMPONENTS)
    set(RADRAY_FIND_${component} "")
    if (component STREQUAL "reflector_tools")
        install(TARGETS radray_shader_reflect EXPORT RadRay_reflector_tools
            RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}/$<CONFIG>")
    elseif (component STREQUAL "tools")
        install(TARGETS radray_shader_compile EXPORT RadRay_tools
            RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}/$<CONFIG>")
    else()
        install(TARGETS radray${component} EXPORT RadRay_${component}
            ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}/$<CONFIG>")
        set(module "${component}")
        set(header_excludes "")
        if (component STREQUAL "runtime" AND NOT RADRAY_HAS_SHADER)
            get_directory_property(runtime_shader_units
                DIRECTORY "${RADRAY_SOURCE_ROOT}/modules/runtime"
                DEFINITION RADRAY_RUNTIME_SHADER_UNITS)
            string(JOIN "|" excluded_units ${runtime_shader_units})
            set(header_excludes REGEX "radray/runtime/(${excluded_units})\\.h$" EXCLUDE)
        endif()
        install(DIRECTORY "${RADRAY_SOURCE_ROOT}/modules/${module}/include/radray"
            DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}" FILES_MATCHING ${header_excludes} PATTERN "*.h")
    endif()
    install(EXPORT RadRay_${component} FILE RadRay-${component}-targets.cmake
        NAMESPACE RadRay:: DESTINATION "${RADRAY_INSTALL_CMAKEDIR}")
    foreach(name IN LISTS RADRAY_DEPENDENCIES)
        set(owner "${RADRAY_DEP_${name}_component}")
        if (owner STREQUAL component OR
            (owner STREQUAL "graphics_headers" AND
                (component STREQUAL "gpu_impl" AND RADRAY_ENABLE_D3D12)))
            string(APPEND RADRAY_FIND_${component}
                "    find_dependency(${RADRAY_DEP_${name}_package} ${RADRAY_DEP_${name}_mode})\n"
                "    radray_check_package_targets(${RADRAY_DEP_${name}_package} ${RADRAY_DEP_${name}_targets})\n")
            if (RADRAY_DEPENDENCY_TRIPLET)
                list(APPEND RADRAY_DEPENDENCY_HINT_PATHS
                    "${_radray_dep_root}/${name}/${RADRAY_DEPENDENCY_TRIPLET}/${CMAKE_BUILD_TYPE}")
            endif()
        endif()
    endforeach()
endforeach()
set(RADRAY_CONFIG_PATH_VARS "")
if (RADRAY_HAS_SHADER)
    set(RADRAY_SHADERLIB_INSTALL_DIR "${CMAKE_INSTALL_DATADIR}/RadRay/shaderlib")
    set(RADRAY_CONFIG_PATH_VARS PATH_VARS RADRAY_SHADERLIB_INSTALL_DIR)
endif()
configure_package_config_file("${CMAKE_CURRENT_LIST_DIR}/RadRayConfig.cmake.in"
    "${RADRAY_BINARY_ROOT}/RadRayConfig.cmake" INSTALL_DESTINATION "${RADRAY_INSTALL_CMAKEDIR}"
    ${RADRAY_CONFIG_PATH_VARS})
set(RADRAY_INSTALL_CMAKE_FILES
    "${RADRAY_BINARY_ROOT}/RadRayConfig.cmake"
    "${CMAKE_CURRENT_LIST_DIR}/RadRayPackageChecks.cmake")
if (RADRAY_DEPENDENCY_TRIPLET)
    list(REMOVE_DUPLICATES RADRAY_DEPENDENCY_HINT_PATHS)
    set(hint_content "# Prebuilt dependency prefixes recorded for RADRAY_DEPENDENCY_TRIPLET=${RADRAY_DEPENDENCY_TRIPLET}.\n")
    string(APPEND hint_content "set(RadRay_DEPENDENCY_PREFIX_PATHS\n")
    foreach(hint_path IN LISTS RADRAY_DEPENDENCY_HINT_PATHS)
        file(TO_CMAKE_PATH "${hint_path}" normalized_hint)
        string(APPEND hint_content "    \"${normalized_hint}\"\n")
    endforeach()
    string(APPEND hint_content ")\n")
    set(hint_file "${RADRAY_BINARY_ROOT}/RadRayDependencyHints.cmake")
    file(WRITE "${hint_file}" "${hint_content}")
    list(APPEND RADRAY_INSTALL_CMAKE_FILES "${hint_file}")
endif()
install(FILES ${RADRAY_INSTALL_CMAKE_FILES} DESTINATION "${RADRAY_INSTALL_CMAKEDIR}")
if (RADRAY_HAS_SHADER)
    install(DIRECTORY "${RADRAY_SOURCE_ROOT}/shaderlib/" DESTINATION "${RADRAY_SHADERLIB_INSTALL_DIR}")
endif()
install(FILES "${RADRAY_SOURCE_ROOT}/LICENSE" DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/RadRay")
