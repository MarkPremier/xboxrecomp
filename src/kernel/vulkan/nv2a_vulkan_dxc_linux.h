/* DXC on Linux (libdxcompiler.so). Its headers bring their own Windows types
 * (WinAdapter.h), which DXVK's collide with, so they are used in one file of
 * their own (nv2a_vulkan_dxc_linux.cpp) behind these. */
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

/* Whether libdxcompiler.so is there. */
bool nv2a_dxc_present();
/* Runs DXC with `args`: SPIR-V into `words`, its messages into `errors`. */
bool nv2a_dxc_compile(const void *source, size_t size, const wchar_t **args, unsigned count,
                      std::vector<uint32_t> &words, std::string &errors);
