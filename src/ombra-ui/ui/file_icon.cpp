#include "ombra-ui/ui/file_icon.h"

#include "ombra-ui/ui/color.h"

#include <shellapi.h>
#include <shlobj.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>

namespace ombra_ui {

namespace {

using Microsoft::WRL::ComPtr;

bool HasExtension(const std::wstring& path, std::initializer_list<const wchar_t*> exts) {
    const size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos) return false;
    for (const wchar_t* e : exts)
        if (_wcsicmp(path.c_str() + dot, e) == 0) return true;
    return false;
}

// Converted to premultiplied BGRA, and scaled down to fit `px` if it is bigger (a small icon is
// kept at its own size: the widget scales it at draw time).
bool CopyPbgra(IWICImagingFactory* wic, IWICBitmapSource* src, UINT px, FileIcon& out) {
    UINT sw = 0, sh = 0;
    if (FAILED(src->GetSize(&sw, &sh)) || sw == 0 || sh == 0) return false;
    ComPtr<IWICBitmapScaler> scaler;
    if (sw > px || sh > px) {
        const double k = static_cast<double>(px) / (sw > sh ? sw : sh);
        const UINT   dw = (std::max)(1u, static_cast<UINT>(sw * k + 0.5)), dh = (std::max)(1u, static_cast<UINT>(sh * k + 0.5));
        if (FAILED(wic->CreateBitmapScaler(&scaler)) ||
            FAILED(scaler->Initialize(src, dw, dh, WICBitmapInterpolationModeFant))) {
            return false;
        }
        src = scaler.Get();
    }
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(&conv)) ||
        FAILED(conv->Initialize(src, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                WICBitmapPaletteTypeCustom))) {
        return false;
    }
    UINT w = 0, h = 0;
    if (FAILED(conv->GetSize(&w, &h)) || w == 0 || h == 0) return false;
    std::vector<uint8_t> pixels(static_cast<size_t>(w) * h * 4);
    if (FAILED(conv->CopyPixels(nullptr, w * 4, static_cast<UINT>(pixels.size()), pixels.data()))) return false;
    out = FileIcon(std::move(out.path), w, h, std::move(pixels));
    return true;
}

// The whole file, closed again before anything decodes it: a decoder holding an add-on's picture
// open would keep the engine from moving or deleting its folder. Empty past `kMaxImageBytes`.
constexpr LONGLONG kMaxImageBytes = 32 * 1024 * 1024;
std::vector<uint8_t> ReadImageFile(const std::wstring& path) {
    std::vector<uint8_t> bytes;
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return bytes;
    LARGE_INTEGER size{};
    if (GetFileSizeEx(file, &size) && size.QuadPart > 0 && size.QuadPart <= kMaxImageBytes) {
        bytes.resize(static_cast<size_t>(size.QuadPart));
        DWORD got = 0;
        if (!ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &got, nullptr) || got != bytes.size()) bytes.clear();
    }
    CloseHandle(file);
    return bytes;
}

}  // namespace

float PictureLuminance(const std::vector<uint8_t>& bgra) {
    double sum = 0, cover = 0;
    for (size_t i = 0; i + 3 < bgra.size(); i += 4) {
        const float a = bgra[i + 3] / 255.0f;
        if (a <= 0) continue;
        sum += a * Luminance(Rgb{bgra[i + 2] / 255.0f / a, bgra[i + 1] / 255.0f / a, bgra[i] / 255.0f / a});
        cover += a;
    }
    // 0.999: an edge pixel or two that scaling left not quite opaque.
    return cover <= 0 || cover >= 0.999 * static_cast<double>(bgra.size() / 4) ? -1.0f : static_cast<float>(sum / cover);
}

FileIcon::FileIcon(std::wstring p, UINT w, UINT h, std::vector<uint8_t> bgra) : path(std::move(p)), luminance(PictureLuminance(bgra)) {
    image = Image::FromPixels(w, h, std::move(bgra), false, true);
}

FileIcon LoadFileIcon(const std::wstring& path, UINT px) {
    FileIcon out;
    out.path = path;
    if (path.empty() || px == 0) return out;
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))))
        return out;

    if (HasExtension(path, {L".exe", L".dll", L".ico"})) {
        // S_FALSE: the file has no icon resource. The caller draws its own placeholder then, not
        // Windows' generic exe icon.
        HICON icon = nullptr;
        if (SHDefExtractIconW(path.c_str(), 0, 0, &icon, nullptr, px) == S_OK && icon) {
            ComPtr<IWICBitmap> bmp;
            if (SUCCEEDED(wic->CreateBitmapFromHICON(icon, &bmp))) CopyPbgra(wic.Get(), bmp.Get(), px, out);
            DestroyIcon(icon);
        }
        return out;
    }

    std::vector<uint8_t> bytes = ReadImageFile(path);  // the stream reads from it
    if (bytes.empty()) return out;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (SUCCEEDED(wic->CreateStream(&stream)) &&
        SUCCEEDED(stream->InitializeFromMemory(bytes.data(), static_cast<DWORD>(bytes.size()))) &&
        SUCCEEDED(wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec)) &&
        SUCCEEDED(dec->GetFrame(0, &frame))) {
        CopyPbgra(wic.Get(), frame.Get(), px, out);
    }
    return out;
}

}  // namespace ombra_ui
