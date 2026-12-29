#include "ombra-ui/strip_thumbs.h"

#include "ombra/log.h"

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <new>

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

// The keyframe before at_s, or, with `on`, the frame at at_s read on from where the last one ended.
bool ReadPicture(IMFSourceReader* reader, double at_s, bool on, uint32_t w, uint32_t h, const std::atomic<bool>& stop, StripThumbs::Picture& out) {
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

}  // namespace

void StripThumbs::Run(Job& job, const std::wstring& path, const std::vector<double>& times, uint32_t w, uint32_t h,
                      const std::vector<double>& keys) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    try {
        Read(job, path, times, w, h, keys);
    } catch (const std::bad_alloc&) {  // pictures are a nicety: the strip stays plain
        ombra::Log::Warn("timeline pictures: out of memory");
    }
    job.done = true;
}

void StripThumbs::Read(Job& job, const std::wstring& path, const std::vector<double>& times, uint32_t w, uint32_t h,
                       const std::vector<double>& keys) {
    const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    if (SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        const ULONGLONG t0 = GetTickCount64();
        size_t got = 0;
        ULONGLONG first_ms = 0;
        if (ComPtr<IMFSourceReader> reader = OpenReader(path, w, h)) {
            const auto shares = [&](size_t i) {  // the keyframe of the picture before it
                const auto key = [&](double t) { return std::upper_bound(keys.begin(), keys.end(), t); };
                return i > 0 && !keys.empty() && key(times[i]) == key(times[i - 1]);
            };
            const auto put = [&](size_t i, Picture pic) {
                const std::lock_guard hold(job.lock);
                job.pictures[i] = std::move(pic);
                job.news = true;
            };
            // Keyframes first: AV1 decodes in software, and reading on to a time takes it about a second.
            Picture last;
            for (size_t i = 0; i < times.size() && !job.stop; ++i) {
                if (!shares(i) && !ReadPicture(reader.Get(), times[i], false, w, h, job.stop, last)) last = {};
                if (last.bgra.empty()) continue;
                put(i, last);
                ++got;
            }
            first_ms = GetTickCount64() - t0;
            // Then the frame at its own time for each picture that repeats the one before it.
            for (size_t i = 1; i < times.size() && !job.stop; ++i) {
                if (!shares(i)) continue;
                Picture pic;
                if (!shares(i - 1) && !ReadPicture(reader.Get(), times[i - 1], false, w, h, job.stop, pic)) continue;
                if (ReadPicture(reader.Get(), times[i], true, w, h, job.stop, pic)) put(i, std::move(pic));
            }
        }
        if (!job.stop) ombra::Log::Info("timeline pictures: %zu of %zu in %llu ms, own frames by %llu ms", got, times.size(),
                                              first_ms, GetTickCount64() - t0);
        MFShutdown();
    }
    if (com) CoUninitialize();
}

void StripThumbs::Load(const std::wstring& path, std::vector<double> times, uint32_t w, uint32_t h, std::vector<double> keys) {
    Drop();
    job_ = std::make_unique<Job>();
    job_->pictures.resize(times.size());
    job_->thread = std::thread([job = job_.get(), path, times = std::move(times), w, h, keys = std::move(keys)] { Run(*job, path, times, w, h, keys); });
}

void StripThumbs::Drop() {
    if (job_) {
        job_->stop = true;
        ending_.push_back(std::move(job_));
    }
    Sweep(false);
}

void StripThumbs::Release() {
    Drop();
    Sweep(true);
}

void StripThumbs::Sweep(bool wait) {
    std::erase_if(ending_, [wait](const std::unique_ptr<Job>& j) {
        if (!wait && !j->done) return false;
        j->thread.join();
        return true;
    });
}

bool StripThumbs::Take(size_t i, Picture& out) {
    if (!job_) return false;
    const std::lock_guard hold(job_->lock);
    if (i >= job_->pictures.size() || job_->pictures[i].bgra.empty()) return false;
    out = std::move(job_->pictures[i]);
    job_->pictures[i] = {};
    return true;
}

bool StripThumbs::News() { return job_ && job_->news.exchange(false); }

}  // namespace ombra_ui
