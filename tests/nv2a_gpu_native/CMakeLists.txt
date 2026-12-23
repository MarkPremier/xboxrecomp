cmake_minimum_required(VERSION 3.20)
project(nv2a_gpu_native_test CXX)
find_package(PkgConfig REQUIRED)
pkg_check_modules(DXVK REQUIRED dxvk-d3d11)   # its headers only
find_package(SDL2 REQUIRED)
set(XBOXRECOMP_DXC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../deps/dxc" CACHE PATH "DirectXShaderCompiler's Linux release")
add_executable(nv2a_gpu_native_test test_main.cpp ../../src/kernel/nv2a_gpu_native.cpp
    ../../src/kernel/vulkan/nv2a_vulkan_shader.cpp ../../src/kernel/vulkan/nv2a_vulkan_dxc_linux.cpp)
target_include_directories(nv2a_gpu_native_test PRIVATE ../../src/kernel ${DXVK_INCLUDE_DIRS})
set_property(SOURCE ../../src/kernel/vulkan/nv2a_vulkan_dxc_linux.cpp APPEND PROPERTY
    INCLUDE_DIRECTORIES "${XBOXRECOMP_DXC_DIR}/include")
target_compile_features(nv2a_gpu_native_test PRIVATE cxx_std_17)
target_link_libraries(nv2a_gpu_native_test PRIVATE SDL2::SDL2 ${CMAKE_DL_LIBS})
set_target_properties(nv2a_gpu_native_test PROPERTIES BUILD_RPATH "${XBOXRECOMP_DXC_DIR}/lib")
enable_testing()
add_test(NAME nv2a_gpu_native_test COMMAND nv2a_gpu_native_test)
set_tests_properties(nv2a_gpu_native_test PROPERTIES TIMEOUT 45)
