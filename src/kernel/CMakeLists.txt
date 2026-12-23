cmake_minimum_required(VERSION 3.20)

# Xbox Kernel Replacement Layer
# Replaces 147 Xbox kernel imports with Win32 equivalents.
# Memory layout, file I/O, threading, synchronization, crypto, HAL.

set(KERNEL_SOURCES
    kernel_path.c
    kernel_pool.c
    kernel_rtl.c
    kernel_memory.c
    kernel_file.c
    kernel_thread.c
    kernel_sync.c
    kernel_hal.c
    kernel_xbox.c
    kernel_ob.c
    kernel_io.c
    kernel_crypto.c
    kernel_thunks.c
    kernel_bridge.c
    xbox_memory_layout.c
    guest_vmem.c
    icall_feedback.c
    recomp_trace.c
    nv2a_pb_scan.c
    nv2a_pb_exec.c
    nv2a_vsh_interp.c
    nv2a_combiner.c
)

add_library(xbox_kernel STATIC ${KERNEL_SOURCES})

# See src/platform/CMakeLists.txt: resolve src/ relative to this file, not via
# CMAKE_SOURCE_DIR, which is the consuming project's root under add_subdirectory().
get_filename_component(XBOXRECOMP_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)

target_include_directories(xbox_kernel PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${XBOXRECOMP_SRC_DIR}
)

if(WIN32)
    target_sources(xbox_kernel PRIVATE nv2a_gpu.cpp
        # The renderer's GPU interface (nv2a_gfx.h) on Direct3D 11 and Direct3D 12.
        nv2a_gfx_d3d11.cpp nv2a_gfx_d3d12.cpp d3d12/nv2a_d3d12_engine.cpp)
    # ... and on Vulkan (RECOMP_RENDERER=vulkan): vulkan-1.dll is loaded at run
    # time, so only the headers are needed here; shaders go through DXC, whose
    # dxcompiler.dll ships beside the program (the Windows SDK's has no SPIR-V).
    set(XBOXRECOMP_DEPS_DIR "${XBOXRECOMP_SRC_DIR}/../../deps" CACHE PATH
        "Where Vulkan-Headers (Khronos, v1.4.304) and dxc (DirectXShaderCompiler v1.8.2505.1 release) are")
    if(EXISTS "${XBOXRECOMP_DEPS_DIR}/Vulkan-Headers/include/vulkan/vulkan.h" AND
       EXISTS "${XBOXRECOMP_DEPS_DIR}/dxc/inc/dxcapi.h")
        target_sources(xbox_kernel PRIVATE nv2a_gfx_vulkan.cpp vulkan/nv2a_vulkan_shader.cpp vulkan/nv2a_vulkan_engine.cpp)
        target_include_directories(xbox_kernel PRIVATE "${XBOXRECOMP_DEPS_DIR}/Vulkan-Headers/include"
            "${XBOXRECOMP_DEPS_DIR}/dxc/inc")
    else()
        target_sources(xbox_kernel PRIVATE vulkan/nv2a_vulkan_none.cpp)
        message(STATUS "Vulkan-Headers or dxc not found under ${XBOXRECOMP_DEPS_DIR}: built without the Vulkan renderer")
    endif()
    target_compile_features(xbox_kernel PRIVATE cxx_std_17)
    target_link_libraries(xbox_kernel PRIVATE d3d11 d3d12 dxgi d3dcompiler)
    # platform is an INTERFACE target on Windows: it contributes the src/
    # include path that "platform/xbox_winnt.h" resolves against.
    target_link_libraries(xbox_kernel PUBLIC platform kernel32 bcrypt)
    target_link_libraries(xbox_kernel PRIVATE dbghelp)
else()
    # Linux: platform layer (POSIX host primitives) + OpenSSL for crypto.
    find_package(OpenSSL REQUIRED)
    target_link_libraries(xbox_kernel PUBLIC platform OpenSSL::Crypto)
    if(XBOXRECOMP_GPU_NATIVE)
        find_package(PkgConfig REQUIRED)
        pkg_check_modules(DXVK REQUIRED IMPORTED_TARGET dxvk-d3d11 dxvk-dxgi)
        pkg_check_modules(VKD3D_SHADER REQUIRED IMPORTED_TARGET libvkd3d-shader)
        find_package(SDL2 REQUIRED)
        # The shared renderer on its Direct3D 11 backend, which DXVK runs on
        # Vulkan, and on its own Vulkan one (RECOMP_RENDERER=vulkan), whose
        # shaders DXC's libdxcompiler.so makes. No Direct3D 12.
        target_sources(xbox_kernel PRIVATE nv2a_gpu.cpp nv2a_gfx_d3d11.cpp nv2a_gpu_native.cpp
            d3d12/nv2a_d3d12_none.cpp)
        set(XBOXRECOMP_DXC_DIR "${XBOXRECOMP_SRC_DIR}/../../deps/dxc" CACHE PATH
            "Where the Linux release of DirectXShaderCompiler v1.8.2505.1 is (include/, lib/)")
        find_path(XBOXRECOMP_VULKAN_INCLUDE vulkan/vulkan.h)
        if(XBOXRECOMP_VULKAN_INCLUDE AND EXISTS "${XBOXRECOMP_DXC_DIR}/include/dxc/dxcapi.h")
            target_sources(xbox_kernel PRIVATE nv2a_gfx_vulkan.cpp vulkan/nv2a_vulkan_shader.cpp
                vulkan/nv2a_vulkan_engine.cpp vulkan/nv2a_vulkan_dxc_linux.cpp)
            target_include_directories(xbox_kernel PRIVATE "${XBOXRECOMP_VULKAN_INCLUDE}")
            set_property(SOURCE vulkan/nv2a_vulkan_dxc_linux.cpp APPEND PROPERTY
                INCLUDE_DIRECTORIES "${XBOXRECOMP_DXC_DIR}/include")
        else()
            target_sources(xbox_kernel PRIVATE vulkan/nv2a_vulkan_none.cpp)
            message(STATUS "Vulkan headers or DXC (${XBOXRECOMP_DXC_DIR}) not found: built without the Vulkan renderer")
        endif()
        target_compile_features(xbox_kernel PRIVATE cxx_std_17)
        target_compile_definitions(xbox_kernel PUBLIC RECOMP_GPU_NATIVE=1)
        target_link_libraries(xbox_kernel PRIVATE PkgConfig::DXVK PkgConfig::VKD3D_SHADER SDL2::SDL2 ${CMAKE_DL_LIBS})
        set_property(SOURCE nv2a_pb_exec.c APPEND PROPERTY COMPILE_OPTIONS -msse4.2)
    endif()
endif()

if(MSVC)
    target_compile_options(xbox_kernel PRIVATE /W4 /WX- /GS- /Gy)
    target_compile_definitions(xbox_kernel PRIVATE _CRT_SECURE_NO_WARNINGS)
    set_property(SOURCE nv2a_pb_exec.c nv2a_gpu.cpp APPEND PROPERTY
        COMPILE_OPTIONS "$<$<CONFIG:Debug>:/O2>" "$<$<CONFIG:Debug>:/Ob2>")
    set_property(SOURCE nv2a_pb_exec.c nv2a_gpu.cpp APPEND PROPERTY
        VS_SETTINGS "BasicRuntimeChecks=Default")
else()
    target_compile_options(xbox_kernel PRIVATE -Wall -Wextra -Wno-unused-parameter -O2)
endif()

target_compile_definitions(xbox_kernel PRIVATE $<$<CONFIG:Debug>:_DEBUG>)
