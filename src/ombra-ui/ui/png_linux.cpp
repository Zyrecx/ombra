#include "ombra-ui/ui/png.h"

#include "ombra/util.h"

#include <gdk/gdk.h>

namespace ombra_ui {

bool ReadPng(const std::wstring& path, uint32_t& width, uint32_t& height, std::vector<uint8_t>& bgra, std::string* error) {
    GError*     why     = nullptr;
    GdkTexture* picture = gdk_texture_new_from_filename(ombra::NarrowUtf8(path).c_str(), &why);
    if (!picture) {
        if (error) *error = why->message;
        g_error_free(why);
        return false;
    }
    width  = static_cast<uint32_t>(gdk_texture_get_width(picture));
    height = static_cast<uint32_t>(gdk_texture_get_height(picture));
    bgra.resize(size_t{width} * height * 4);
    GdkTextureDownloader* const d = gdk_texture_downloader_new(picture);
    gdk_texture_downloader_set_format(d, GDK_MEMORY_B8G8R8A8);
    gdk_texture_downloader_download_into(d, bgra.data(), size_t{width} * 4);
    gdk_texture_downloader_free(d);
    g_object_unref(picture);
    return true;
}

bool WritePng(const std::wstring& path, int width, int height, const uint8_t* bgra, size_t row_pitch) {
    if (!bgra || width <= 0 || height <= 0 || row_pitch < static_cast<size_t>(width) * 4) return false;
    // Only read here, and only until the picture is gone again: no copy.
    GBytes* const     bytes   = g_bytes_new_static(bgra, row_pitch * static_cast<size_t>(height - 1) + static_cast<size_t>(width) * 4);
    GdkTexture* const picture = gdk_memory_texture_new(width, height, GDK_MEMORY_B8G8R8A8, bytes, row_pitch);
    const bool        ok      = gdk_texture_save_to_png(picture, ombra::NarrowUtf8(path).c_str());
    g_object_unref(picture);
    g_bytes_unref(bytes);
    return ok;
}

}  // namespace ombra_ui
