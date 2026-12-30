#pragma once

// PNG files to pixels and back. One .cpp per platform: png_win.cpp, png_linux.cpp.
// Pixels are BGRA, 8 bits each, straight alpha. On Windows the calling thread needs COM.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace ombra_ui {

// `error`, if given, says why it failed, in the system's own words or code.
bool ReadPng(const std::wstring& path, uint32_t& width, uint32_t& height, std::vector<uint8_t>& bgra, std::string* error = nullptr);

// Rows are `row_pitch` bytes apart. The folder must exist.
bool WritePng(const std::wstring& path, int width, int height, const uint8_t* bgra, size_t row_pitch);

}  // namespace ombra_ui
