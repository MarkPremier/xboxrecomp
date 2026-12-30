cmake_minimum_required(VERSION 3.20)
project(nv2a_zpass_regression C CXX)
enable_testing()
# The renderer (in test_main.cpp) with all three of its backends.
set(KERNEL ${CMAKE_CURRENT_SOURCE_DIR}/../../src/kernel)
set(XBOXRECOMP_DEPS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../deps" CACHE PATH "Vulkan-Headers and dxc")
add_executable(nv2a_zpass_test test_main.cpp ${KERNEL}/texture_image.c ${KERNEL}/texture_loader.cpp
    ${KERNEL}/nv2a_gfx_d3d11.cpp ${KERNEL}/nv2a_gfx_d3d12.cpp ${KERNEL}/d3d12/nv2a_d3d12_engine.cpp
    ${KERNEL}/nv2a_gfx_vulkan.cpp ${KERNEL}/vulkan/nv2a_vulkan_shader.cpp ${KERNEL}/vulkan/nv2a_vulkan_engine.cpp)
target_include_directories(nv2a_zpass_test PRIVATE ${KERNEL}/.. ${XBOXRECOMP_DEPS_DIR}/Vulkan-Headers/include
    ${XBOXRECOMP_DEPS_DIR}/dxc/inc)
target_compile_features(nv2a_zpass_test PRIVATE cxx_std_17)
target_compile_definitions(nv2a_zpass_test PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
if(MSVC)
  target_compile_options(nv2a_zpass_test PRIVATE /Gy /W4)
  target_link_options(nv2a_zpass_test PRIVATE /OPT:REF)
endif()
target_link_libraries(nv2a_zpass_test PRIVATE d3d11 d3d12 d3dcompiler dxgi user32)
# Vulkan's shaders are compiled by DXC, which has to be beside the program.
foreach(dll dxcompiler.dll dxil.dll)
  if(EXISTS "${XBOXRECOMP_DEPS_DIR}/dxc/bin/x64/${dll}")
    add_custom_command(TARGET nv2a_zpass_test POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "${XBOXRECOMP_DEPS_DIR}/dxc/bin/x64/${dll}" $<TARGET_FILE_DIR:nv2a_zpass_test>)
  endif()
endforeach()
foreach(renderer d3d11 d3d12 vulkan)
  add_test(NAME nv2a-zpass-${renderer} COMMAND nv2a_zpass_test)
  add_test(NAME nv2a-shader-cache-restart-${renderer}
    COMMAND ${CMAKE_COMMAND} -DEXE=$<TARGET_FILE:nv2a_zpass_test>
      -DCACHE_ROOT=${CMAKE_CURRENT_BINARY_DIR} -P ${CMAKE_CURRENT_SOURCE_DIR}/cache_restart.cmake)
  set_tests_properties(nv2a-zpass-${renderer} nv2a-shader-cache-restart-${renderer} PROPERTIES
    ENVIRONMENT "RECOMP_RENDERER=${renderer}" TIMEOUT 120)
endforeach()
