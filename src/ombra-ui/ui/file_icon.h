#pragma once

// A program's icon, for widgets that draw a real app icon (the Games list) or
// an add-on's picture. The source is a file on disk: an .exe/.dll/.ico gives its first icon resource
// at the size asked for (SHDefExtractIconW picks the closest image the file has); anything else
// (Steam's cached .jpg) is decoded by WIC, a bigger one scaled down. On Linux only pictures give one.
// Decoding happens off the UI thread (ScreenHost::RequestFileIconsAsync); an icon is drawn on the UI
// thread only. The loader is in file_icon_win.cpp and file_icon_linux.cpp.

#include "ombra-ui/ui/canvas.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace ombra_ui {

struct FileIcon {
    FileIcon() = default;
    // `bgra`: premultiplied, w*4 stride. Too short for its size: no icon.
    FileIcon(std::wstring path, unsigned w, unsigned h, std::vector<uint8_t> bgra);

    std::wstring           path;
    std::shared_ptr<Image> image;           // null = no icon (failure or none in the file)
    float                  luminance = -1;  // PictureLuminance
};

// The mean WCAG luminance of what a premultiplied BGRA picture paints; -1 when it is opaque all
// over or paints nothing: what is behind it doesn't matter then.
float PictureLuminance(const std::vector<uint8_t>& bgra);

// On Windows it needs COM initialised on the calling thread (WIC). `px` is the wanted edge in device pixels.
FileIcon LoadFileIcon(const std::wstring& path, unsigned px);

}  // namespace ombra_ui
