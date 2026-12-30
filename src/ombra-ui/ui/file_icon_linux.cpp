// PNG and JPEG pictures only: a program's file has no icon of its own on Linux, so it gets none here.
#include "ombra-ui/ui/file_icon.h"

#include "ombra/util.h"

#include <gdk/gdk.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <utility>

namespace ombra_ui {

namespace {

constexpr uintmax_t kMaxImageBytes = 32 * 1024 * 1024;
constexpr uint64_t  kMaxPixels     = 40'000'000;  // an 8K picture has 33 million; GTK decodes the whole of it

// How many pixels a PNG or JPEG file says it has; 0 for anything else.
uint64_t PixelCount(std::string_view file) {
    const auto at = [&](size_t i) { return static_cast<uint64_t>(static_cast<unsigned char>(file[i])); };
    const auto be = [&](size_t i, int bytes) {
        uint64_t v = 0;
        while (bytes--) v = v << 8 | at(i++);
        return v;
    };
    if (file.starts_with("\x89PNG\r\n\x1a\n")) return file.size() < 24 ? 0 : be(16, 4) * be(20, 4);
    if (!file.starts_with("\xff\xd8")) return 0;
    for (size_t i = 2; i + 9 <= file.size();) {
        if (at(i) != 0xFF) return 0;
        const uint64_t kind = at(i + 1);
        if (kind == 0xFF) { ++i; continue; }  // padding
        // A frame header, among numbers that mean other things (C4, C8, CC).
        if (kind >= 0xC0 && kind <= 0xCF && kind != 0xC4 && kind != 0xC8 && kind != 0xCC) return be(i + 5, 2) * be(i + 7, 2);
        i += 2 + be(i + 2, 2);
    }
    return 0;
}

GdkTexture* Decode(const std::filesystem::path& at) {  // null if it can't
    std::error_code ec;
    if (!std::filesystem::is_regular_file(at, ec)) return nullptr;
    const uintmax_t size = std::filesystem::file_size(at, ec);
    if (ec || size > kMaxImageBytes) return nullptr;
    std::string   bytes(size, '\0');
    std::ifstream file(at, std::ios::binary);
    if (!file.read(bytes.data(), static_cast<std::streamsize>(size))) return nullptr;
    const uint64_t pixels = PixelCount(bytes);
    if (!pixels || pixels > kMaxPixels) return nullptr;
    GBytes* const     held    = g_bytes_new_static(bytes.data(), bytes.size());  // read only during the call below
    GdkTexture* const picture = gdk_texture_new_from_bytes(held, nullptr);
    g_bytes_unref(held);
    return picture;
}

// Premultiplied BGRA of `w` by `h`, from a picture at least that big.
std::vector<uint8_t> Pixels(GdkTexture* picture, int w, int h) {
    const int sw = gdk_texture_get_width(picture), sh = gdk_texture_get_height(picture);
    std::vector<uint8_t>        whole(static_cast<size_t>(sw) * static_cast<size_t>(sh) * 4);
    GdkTextureDownloader* const d = gdk_texture_downloader_new(picture);
    gdk_texture_downloader_set_format(d, GDK_MEMORY_B8G8R8A8_PREMULTIPLIED);
    gdk_texture_downloader_download_into(d, whole.data(), static_cast<size_t>(sw) * 4);
    gdk_texture_downloader_free(d);
    if (w == sw && h == sh) return whole;

    std::vector<uint8_t>   small(static_cast<size_t>(w) * static_cast<size_t>(h) * 4);
    cairo_surface_t* const from = cairo_image_surface_create_for_data(whole.data(), CAIRO_FORMAT_ARGB32, sw, sh, sw * 4);
    cairo_surface_t* const to   = cairo_image_surface_create_for_data(small.data(), CAIRO_FORMAT_ARGB32, w, h, w * 4);
    cairo_t* const         cr   = cairo_create(to);
    cairo_scale(cr, static_cast<double>(w) / sw, static_cast<double>(h) / sh);
    cairo_set_source_surface(cr, from, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);  // averages what falls into a pixel
    cairo_pattern_set_extend(cairo_get_source(cr), CAIRO_EXTEND_PAD);   // or the edges mix with nothing
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_paint(cr);
    const bool ok = cairo_status(cr) == CAIRO_STATUS_SUCCESS;
    cairo_destroy(cr);
    cairo_surface_destroy(to);
    cairo_surface_destroy(from);
    if (!ok) small.clear();
    return small;
}

}  // namespace

FileIcon LoadFileIcon(const std::wstring& path, unsigned px) {
    FileIcon out;
    out.path = path;
    if (path.empty() || px == 0) return out;
    GdkTexture* const picture = Decode(ombra::NarrowUtf8(path));
    if (!picture) return out;
    const int    sw = gdk_texture_get_width(picture), sh = gdk_texture_get_height(picture);
    const double k    = std::min(1.0, static_cast<double>(px) / std::max(sw, sh));  // a small one keeps its size
    const auto   side = [k](int s) { return std::max(1, static_cast<int>(s * k + 0.5)); };
    const int    w = side(sw), h = side(sh);
    out = FileIcon(path, static_cast<unsigned>(w), static_cast<unsigned>(h), Pixels(picture, w, h));
    g_object_unref(picture);
    return out;
}

}  // namespace ombra_ui
