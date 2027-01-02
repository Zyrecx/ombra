// Screenshots as PNG files: the system's own encoder (WIC) on Windows, FFmpeg's on Linux.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace ombra {

// Writes BGRA pixels, 8 bits each, as an opaque PNG at `path`. `row_pitch` is the distance between rows in
// bytes, which a mapped texture may make wider than the picture; `bgra` holds at least `row_pitch * height`.
//
// Opaque whatever the alpha says: captured frames are not guaranteed to be, and such a picture looks right in
// some viewers and see-through in others.
//
// On Windows the calling thread needs COM.
bool WriteBgraPng(const std::wstring& path, uint32_t width, uint32_t height, uint32_t row_pitch,
                   const std::vector<uint8_t>& bgra);

// Windows, test-only (capture_gpu_tests.cpp): decodes `path` back to tightly-packed BGRA8, converting to
// GUID_WICPixelFormat32bppBGRA regardless of the file's stored format, so a test can fill a known
// colour, screenshot it, decode the PNG and compare.
bool ReadPngAsBgra(const std::wstring& path, uint32_t& out_width, uint32_t& out_height,
                    std::vector<uint8_t>& out_bgra);

}  // namespace ombra
