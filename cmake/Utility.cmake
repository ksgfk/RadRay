include_guard(GLOBAL)

include(CheckCXXCompilerFlag)
include(CheckIPOSupported)

if (RADRAY_ENABLE_AUTO_OPTIMIZATION)
    set(RADRAY_CPU_FLAGS "")
    set(_target_arch "${CMAKE_SYSTEM_PROCESSOR}")
    if (CMAKE_OSX_ARCHITECTURES)
        set(_target_arch "${CMAKE_OSX_ARCHITECTURES}")
    elseif (MSVC AND CMAKE_CXX_COMPILER_ARCHITECTURE_ID)
        set(_target_arch "${CMAKE_CXX_COMPILER_ARCHITECTURE_ID}")
    endif()
    string(TOLOWER "${_target_arch}" _target_arch)
    if (NOT CMAKE_CROSSCOMPILING AND _target_arch MATCHES "^(x86_64|amd64|x64|i[3-6]86|x86)$")
        include(CheckCXXSourceRuns)
        check_cxx_source_runs([=[
            #if defined(_MSC_VER)
            #include <intrin.h>
            #include <windows.h>
            int main() {
                int info[4];
                __cpuid(info, 1);
                return !(IsProcessorFeaturePresent(PF_AVX2_INSTRUCTIONS_AVAILABLE) && (info[2] & (1 << 12)));
            }
            #else
            int main() {
                return !(__builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma"));
            }
            #endif
        ]=] RADRAY_HOST_HAS_AVX2_FMA)
        if (RADRAY_HOST_HAS_AVX2_FMA)
            if (MSVC)
                set(_avx2_flags /arch:AVX2)
            else()
                set(_avx2_flags -mavx2 -mfma -mno-avx512f)
            endif()
            check_cxx_compiler_flag("${_avx2_flags}" RADRAY_HAVE_AVX2_FMA_FLAGS)
            if (RADRAY_HAVE_AVX2_FMA_FLAGS)
                set(RADRAY_CPU_FLAGS ${_avx2_flags})
            endif()
        endif()
    elseif (NOT CMAKE_CROSSCOMPILING AND _target_arch MATCHES "^(arm64|aarch64)$" AND
            CMAKE_HOST_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64|ARM64)$" AND NOT MSVC)
        check_cxx_compiler_flag("-mcpu=native" RADRAY_HAVE_MCPU_NATIVE)
        if (RADRAY_HAVE_MCPU_NATIVE)
            set(RADRAY_CPU_FLAGS -mcpu=native)
        endif()
    endif()

    check_ipo_supported(RESULT RADRAY_IPO_SUPPORTED)
    message(STATUS "Release interprocedural optimization (IPO) supported: ${RADRAY_IPO_SUPPORTED}")
endif()

function(radray_set_build_path TARGET)
    set_target_properties(${TARGET} PROPERTIES
        ARCHIVE_OUTPUT_DIRECTORY "${RADRAY_BUILD_PATH}/$<CONFIG>"
        LIBRARY_OUTPUT_DIRECTORY "${RADRAY_BUILD_PATH}/$<CONFIG>"
        RUNTIME_OUTPUT_DIRECTORY "${RADRAY_BUILD_PATH}/$<CONFIG>"
        PDB_OUTPUT_DIRECTORY "${RADRAY_BUILD_PATH}/$<CONFIG>")
endfunction()

function(radray_optimize_flags_library target)
    if (NOT RADRAY_ENABLE_AUTO_OPTIMIZATION)
        return()
    endif()
    target_compile_options(${target} PRIVATE "$<$<CONFIG:Release>:${RADRAY_CPU_FLAGS}>")
    if (RADRAY_IPO_SUPPORTED)
        set_property(TARGET ${target} PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
        if (CMAKE_GENERATOR MATCHES "^Visual Studio" AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
            # VS 的 ClangCL 工具集需要显式选项才会生成 LLVM bitcode。
            target_compile_options(${target} PRIVATE $<$<CONFIG:Release>:-flto=full>)
        endif()
    endif()
endfunction()

function(radray_optimize_flags_binary target)
    radray_optimize_flags_library(${target})
endfunction()

function(radray_default_compile_flags target)
    if (NOT WIN32)
        set_property(TARGET ${target} PROPERTY POSITION_INDEPENDENT_CODE ON)
        target_compile_options(${target} PRIVATE "$<$<COMPILE_LANG_AND_ID:C,GNU>:-fno-gnu-unique>"
                                                 "$<$<COMPILE_LANG_AND_ID:CXX,GNU>:-fno-gnu-unique>")
    endif()
    if (WIN32)
        target_compile_definitions(${target} PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    endif()
    if (MSVC)
        target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
        target_compile_options(${target} PRIVATE /utf-8 /Zc:preprocessor /W4 /wd4324)
        target_compile_options(${target} PRIVATE
            $<$<COMPILE_LANGUAGE:CXX>:/permissive->
            $<$<COMPILE_LANGUAGE:CXX>:/Zc:__cplusplus>
            $<$<COMPILE_LANGUAGE:CXX>:/EHsc>
            $<$<COMPILE_LANGUAGE:CXX>:/GR>)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra $<$<COMPILE_LANGUAGE:CXX>:-frtti>)
    endif()
endfunction()

# 默认把多个 .cpp 合成一批编译；显式指定时遵从 CMAKE_UNITY_BUILD。
function(radray_enable_unity_build target)
    set(_unity_build ON)
    if (DEFINED CMAKE_UNITY_BUILD)
        set(_unity_build "${CMAKE_UNITY_BUILD}")
    endif()
    set_target_properties(${target} PROPERTIES
        UNITY_BUILD "${_unity_build}"
        UNITY_BUILD_BATCH_SIZE 32)
    if (MSVC)
        target_compile_options(${target} PRIVATE /bigobj)
    endif()
endfunction()

# Ninja/Makefile 配置完成后显式调用，不依赖任何 C++ 构建目标。
function(radray_add_compile_commands_target)
    if (NOT CMAKE_GENERATOR MATCHES "Ninja|Makefiles")
        return()
    endif()
    find_package(Python3 3.10 REQUIRED COMPONENTS Interpreter)
    add_custom_target(radray_compile_commands
        COMMAND "${Python3_EXECUTABLE}" "${RADRAY_SOURCE_ROOT}/tools/expand_unity_compile_commands.py"
            "${CMAKE_BINARY_DIR}/compile_commands.json"
            --output "${RADRAY_SOURCE_ROOT}/.vscode/compile_commands.json"
        WORKING_DIRECTORY "${RADRAY_SOURCE_ROOT}"
        COMMENT "Updating per-source compile commands for clangd"
        VERBATIM
        USES_TERMINAL)
endfunction()
