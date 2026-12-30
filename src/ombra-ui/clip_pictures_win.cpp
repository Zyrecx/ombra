#include "ombra-ui/clip_pictures.h"

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ombra_ui {

using Microsoft::WRL::ComPtr;

namespace {

constexpr DWORD kVideo = static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM);

// A reader that hands out small BGRA pictures covering w x h; their real size goes to w and h.
ComPtr<IMFSourceReader> OpenReader(const std::wstring& path, uint32_t& w, uint32_t& h) {
    ComPtr<IMFAttributes> attr;
    if (FAILED(MFCreateAttributes(&attr, 2))) return nullptr;
    attr->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);  // scales and converts
    attr->SetUINT32(MF_LOW_LATENCY, TRUE);  // a keyframe comes out before the frames after it go in
    ComPtr<IMFSourceReader> reader;
    if (FAILED(MFCreateSourceReaderFromURL(path.c_str(), attr.Get(), &reader))) return nullptr;
    reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
    reader->SetStreamSelection(kVideo, TRUE);
    ComPtr<IMFMediaType> native, type;
    UINT32 nw = 0, nh = 0;
    if (FAILED(reader->GetNativeMediaType(kVideo, 0, &native)) || FAILED(MFGetAttributeSize(native.Get(), MF_MT_FRAME_SIZE, &nw, &nh)) ||
        !nw || !nh || FAILED(MFCreateMediaType(&type)))
        return nullptr;
    const double k = (std::min)(1.0, (std::max)(static_cast<double>(w) / nw, static_cast<double>(h) / nh));
    w = (std::max)(2u, static_cast<uint32_t>(std::ceil(nw * k / 2.0)) * 2);
    h = (std::max)(2u, static_cast<uint32_t>(std::ceil(nh * k / 2.0)) * 2);
    type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, w, h);
    if (FAILED(reader->SetCurrentMediaType(kVideo, nullptr, type.Get()))) return nullptr;
    return reader;
}

}  // namespace

struct ClipPictureReader::Impl {
    bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    bool mf  = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
    ComPtr<IMFSourceReader> reader;
    uint32_t w = 0, h = 0;

    ~Impl() {
        reader.Reset();  // before what it runs on
        if (mf) MFShutdown();
        if (com) CoUninitialize();
    }
};

ClipPictureReader::ClipPictureReader(const std::wstring& path, uint32_t w, uint32_t h) : impl_(std::make_unique<Impl>()) {
    impl_->w = w;
    impl_->h = h;
    if (impl_->mf) impl_->reader = OpenReader(path, impl_->w, impl_->h);
}

ClipPictureReader::~ClipPictureReader() = default;

bool ClipPictureReader::IsOpen() const { return impl_->reader != nullptr; }

bool ClipPictureReader::Read(double at_s, bool on, const std::atomic<bool>& stop, ClipPicture& out) {
    out = {};
    IMFSourceReader* reader = impl_->reader.Get();
    if (!reader) return false;
    const uint32_t w = impl_->w, h = impl_->h;
    if (!on) {
        PROPVARIANT pos;
        PropVariantInit(&pos);
        pos.vt = VT_I8;
        pos.hVal.QuadPart = static_cast<LONGLONG>(at_s * 1e7);
        if (FAILED(reader->SetCurrentPosition(GUID_NULL, pos))) return false;
    }
    ComPtr<IMFSample> sample;
    for (LONGLONG ts = -1; !sample || (on && ts < static_cast<LONGLONG>(at_s * 1e7));) {
        DWORD flags = 0;
        ComPtr<IMFSample> next;
        if (stop || FAILED(reader->ReadSample(kVideo, 0, nullptr, &flags, &ts, &next)) || (flags & MF_SOURCE_READERF_ERROR)) return false;
        if (next) sample = std::move(next);
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
    }
    if (!sample) return false;
    ComPtr<IMFMediaBuffer> buffer;
    if (FAILED(sample->ConvertToContiguousBuffer(&buffer))) return false;
    const DWORD row = w * 4;
    out.bgra.resize(static_cast<size_t>(row) * h);
    bool ok = false;
    ComPtr<IMF2DBuffer> flat;
    BYTE* data = nullptr;
    LONG pitch = 0;
    DWORD size = 0;
    if (SUCCEEDED(buffer.As(&flat)) && SUCCEEDED(flat->Lock2D(&data, &pitch))) {
        ok = SUCCEEDED(MFCopyImage(out.bgra.data(), static_cast<LONG>(row), data, pitch, row, h));
        flat->Unlock2D();
    } else if (SUCCEEDED(buffer->Lock(&data, nullptr, &size))) {
        ok = size >= out.bgra.size();
        if (ok) std::memcpy(out.bgra.data(), data, out.bgra.size());
        buffer->Unlock();
    }
    if (!ok) out.bgra.clear();
    out.w = w;
    out.h = h;
    return ok;
}

// Explorer's cache answers in a few ms per clip.
bool ClipThumbnail(const std::wstring& path, uint32_t w, uint32_t h, ClipPicture& out) {
    out = {};
    ComPtr<IShellItemImageFactory> factory;
    if (FAILED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&factory)))) return false;
    HBITMAP bmp = nullptr;
    if (FAILED(factory->GetImage(SIZE{static_cast<LONG>(w), static_cast<LONG>(h)}, SIIGBF_THUMBNAILONLY | SIIGBF_BIGGERSIZEOK, &bmp)) ||
        !bmp) {
        return false;
    }
    BITMAP bm{};
    GetObjectW(bmp, sizeof(bm), &bm);
    bool ok = false;
    if (bm.bmWidth > 0 && bm.bmHeight > 0) {
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = bm.bmWidth;
        bi.bmiHeader.biHeight = -bm.bmHeight;  // top-down
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        out.bgra.resize(size_t(bm.bmWidth) * bm.bmHeight * 4);
        HDC dc = GetDC(nullptr);
        ok = GetDIBits(dc, bmp, 0, bm.bmHeight, out.bgra.data(), &bi, DIB_RGB_COLORS) == bm.bmHeight;
        ReleaseDC(nullptr, dc);
        out.w = static_cast<uint32_t>(bm.bmWidth);
        out.h = static_cast<uint32_t>(bm.bmHeight);
    }
    if (!ok) out.bgra.clear();
    DeleteObject(bmp);
    return ok;
}

void LowerThreadPriority() { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL); }

}  // namespace ombra_ui
