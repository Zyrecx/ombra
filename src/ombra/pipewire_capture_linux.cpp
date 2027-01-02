#include "ombra/pipewire_capture_linux.h"

#include "ombra/crash.h"
#include "ombra/log.h"

#include <pipewire/pipewire.h>
#include <spa/param/buffers.h>
#include <spa/param/format-utils.h>
#include <spa/param/video/format-utils.h>
#include <spa/pod/builder.h>
#include <spa/utils/result.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <iterator>
#include <utility>

#include <unistd.h>

namespace ombra {

namespace {

// For the desktop and PipeWire to agree on a picture format, which no dialog is part of. Not measured.
constexpr auto kFormatWait = std::chrono::seconds(5);

constexpr uint32_t kMaxSide = 16384;

GLenum Channels(uint32_t format) {
    return format == SPA_VIDEO_FORMAT_BGRx || format == SPA_VIDEO_FORMAT_BGRA ? GL_BGRA
         : format == SPA_VIDEO_FORMAT_RGBx || format == SPA_VIDEO_FORMAT_RGBA ? GL_RGBA
                                                                              : 0;
}

}  // namespace

struct PipeWireCapture::Picture {
    const uint8_t* pixels   = nullptr;  // its first
    uint32_t       stride   = 0;        // in bytes, a multiple of 4
    GLenum         channels = 0;
    uint32_t       width = 0, height = 0;
};

// Everything here but Start and the destructor runs on the loop's thread.
struct PipeWireCapture::Stream {
    Stream(PipeWireCapture& owner_in, uint32_t node_in) : owner(owner_in), node(node_in) {}

    // What goes wrong, here or later, is the owner's Broken.
    void Start(int fd) {
        static const bool started = [] { pw_init(nullptr, nullptr); return true; }();
        (void)started;
        loop    = pw_thread_loop_new("screen-capture", nullptr);
        context = loop ? pw_context_new(pw_thread_loop_get_loop(loop), nullptr, 0) : nullptr;
        if (!context) {
            close(fd);
            return owner.Broken("PipeWire doesn't start here");
        }
        core = pw_context_connect_fd(context, fd, nullptr, 0);  // closes it, whatever comes of it
        if (!core) return owner.Broken("couldn't connect to PipeWire");

        static const pw_core_events core_events = [] {
            pw_core_events e{};
            e.version = PW_VERSION_CORE_EVENTS;
            e.done    = [](void* self, uint32_t id, int seq) { static_cast<Stream*>(self)->Listed(id, seq); };
            e.error   = [](void* self, uint32_t id, int, int result, const char* why) {
                // The stream reports its own (StateChanged); only a lost connection ends it from here.
                if (id == PW_ID_CORE && result == -EPIPE) static_cast<Stream*>(self)->owner.Broken("PipeWire is gone");
                else Log::Warn("capture  PipeWire object %u: %s (%d)", id, why ? why : "error", result);
            };
            return e;
        }();
        pw_core_add_listener(core, &core_listener, &core_events, this);

        // A stream whose source goes away only pauses, as one with nothing to show does.
        static const pw_registry_events registry_events = [] {
            pw_registry_events e{};
            e.version       = PW_VERSION_REGISTRY_EVENTS;
            e.global        = [](void* self, uint32_t id, uint32_t, const char*, uint32_t, const spa_dict*) {
                auto* s = static_cast<Stream*>(self);
                if (id == s->node) s->seen = true;
            };
            e.global_remove = [](void* self, uint32_t id) {
                auto* s = static_cast<Stream*>(self);
                if (id == s->node) s->owner.Broken("the desktop ended the stream");
            };
            return e;
        }();
        registry = pw_core_get_registry(core, PW_VERSION_REGISTRY, 0);
        if (!registry) return owner.Broken("PipeWire doesn't list its streams");
        pw_registry_add_listener(registry, &registry_listener, &registry_events, this);
        listed = pw_core_sync(core, PW_ID_CORE, 0);

        stream = pw_stream_new(core, "Ombra screen capture",
                               pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture",
                                                 PW_KEY_MEDIA_ROLE, "Screen", PW_KEY_APP_NAME, "Ombra",
                                                 PW_KEY_NODE_NAME, "ombra-screen-capture", nullptr));
        if (!stream) return owner.Broken("PipeWire made no stream");
        static const pw_stream_events stream_events = [] {
            pw_stream_events e{};
            e.version       = PW_VERSION_STREAM_EVENTS;
            e.state_changed = [](void* self, pw_stream_state old, pw_stream_state now, const char* why) {
                static_cast<Stream*>(self)->StateChanged(old, now, why);
            };
            e.param_changed = [](void* self, uint32_t id, const spa_pod* param) {
                if (id == SPA_PARAM_Format && param) static_cast<Stream*>(self)->FormatChanged(param);
            };
            e.process = [](void* self) { static_cast<Stream*>(self)->Process(); };
            return e;
        }();
        pw_stream_add_listener(stream, &stream_listener, &stream_events, this);

        uint8_t             room[1024];
        spa_pod_builder     pod     = SPA_POD_BUILDER_INIT(room, sizeof room);
        const spa_rectangle usual   = SPA_RECTANGLE(1920, 1080);
        const spa_rectangle least   = SPA_RECTANGLE(2, 2);
        const spa_rectangle most    = SPA_RECTANGLE(kMaxSide, kMaxSide);
        const spa_fraction  rate    = SPA_FRACTION(60, 1);
        const spa_fraction  slowest = SPA_FRACTION(0, 1);  // 0: only when something changed
        const spa_fraction  fastest = SPA_FRACTION(1000, 1);
        const spa_pod*      params[] = {static_cast<const spa_pod*>(spa_pod_builder_add_object(
            &pod, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
            SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
            SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
            SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(5, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRx,
                                                            SPA_VIDEO_FORMAT_BGRA, SPA_VIDEO_FORMAT_RGBx, SPA_VIDEO_FORMAT_RGBA),
            SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&usual, &least, &most),
            SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&rate, &slowest, &fastest)))};
        const int connected = pw_stream_connect(
            stream, PW_DIRECTION_INPUT, node,
            static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS), params, 1);
        if (connected < 0) return owner.Broken(std::string("PipeWire refused the stream: ") + spa_strerror(connected));
        if (pw_thread_loop_start(loop) < 0) owner.Broken("PipeWire's thread didn't start");
    }

    ~Stream() {
        if (loop) pw_thread_loop_stop(loop);
        if (stream) pw_stream_destroy(stream);
        if (registry) pw_proxy_destroy(reinterpret_cast<pw_proxy*>(registry));
        if (core) pw_core_disconnect(core);
        if (context) pw_context_destroy(context);
        if (loop) pw_thread_loop_destroy(loop);
    }

    // PipeWire has named everything that was there when asked.
    void Listed(uint32_t id, int seq) {
        if (id == PW_ID_CORE && seq == listed && !seen) owner.Broken("the desktop's stream isn't there");
    }

    void StateChanged(pw_stream_state old, pw_stream_state now, const char* why) {
        Log::Info("capture  PipeWire stream %u: %s", node, pw_stream_state_as_string(now));
        if (now == PW_STREAM_STATE_ERROR) owner.Broken(std::string("the stream failed: ") + (why ? why : ""));
        else if (now == PW_STREAM_STATE_UNCONNECTED && old != now) owner.Broken("the stream was disconnected");
    }

    void FormatChanged(const spa_pod* param) {
        format = {};
        uint32_t type = 0, subtype = 0;
        if (spa_format_parse(param, &type, &subtype) < 0 || type != SPA_MEDIA_TYPE_video ||
            subtype != SPA_MEDIA_SUBTYPE_raw || spa_format_video_raw_parse(param, &format) < 0 || !Channels(format.format) ||
            format.size.width < 2 || format.size.height < 2 || format.size.width > kMaxSide || format.size.height > kMaxSide) {
            format = {};
            return owner.Broken("the desktop chose a picture format that wasn't offered");
        }
        Log::Info("capture  PipeWire stream %u: %ux%u, format %u, at most %u/%u fps, in memory", node, format.size.width,
                  format.size.height, static_cast<unsigned>(format.format), format.max_framerate.num, format.max_framerate.denom);

        uint8_t         room[1024];
        spa_pod_builder pod      = SPA_POD_BUILDER_INIT(room, sizeof room);
        const spa_pod*  params[] = {
            static_cast<const spa_pod*>(spa_pod_builder_add_object(
                &pod, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_dataType,
                SPA_POD_CHOICE_FLAGS_Int((1 << SPA_DATA_MemPtr) | (1 << SPA_DATA_MemFd)))),
            static_cast<const spa_pod*>(spa_pod_builder_add_object(
                &pod, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header),
                SPA_PARAM_META_size, SPA_POD_Int(sizeof(spa_meta_header)))),
            static_cast<const spa_pod*>(spa_pod_builder_add_object(
                &pod, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_VideoCrop),
                SPA_PARAM_META_size, SPA_POD_Int(sizeof(spa_meta_region)))),
            static_cast<const spa_pod*>(spa_pod_builder_add_object(
                &pod, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_VideoTransform),
                SPA_PARAM_META_size, SPA_POD_Int(sizeof(spa_meta_videotransform)))),
        };
        pw_stream_update_params(stream, params, 4);
        owner.OnFormat(format.size.width, format.size.height);
    }

    // False for a buffer with nothing to show: a desktop sends those too, when only the cursor moved.
    bool Read(const spa_buffer& buffer, Picture& picture) {
        const auto* const header =
            static_cast<const spa_meta_header*>(spa_buffer_find_meta_data(&buffer, SPA_META_Header, sizeof(spa_meta_header)));
        if (header && (header->flags & SPA_META_HEADER_FLAG_CORRUPTED)) return false;
        if (buffer.n_datas == 0 || !Channels(format.format)) return false;
        const spa_data& data = buffer.datas[0];
        if (!data.data || !data.chunk || data.chunk->size == 0 || (data.chunk->flags & SPA_CHUNK_FLAG_CORRUPTED)) return false;

        // The first picture being cropped costs a reopen (the slots have the format's size): believed to be windows only.
        uint64_t          x = 0, y = 0;
        uint32_t          w = format.size.width, h = format.size.height;
        const auto* const crop =
            static_cast<const spa_meta_region*>(spa_buffer_find_meta_data(&buffer, SPA_META_VideoCrop, sizeof(spa_meta_region)));
        if (crop && spa_meta_region_is_valid(crop)) {
            const spa_region& r = crop->region;
            if (r.position.x < 0 || r.position.y < 0 || uint64_t{r.size.width} + static_cast<uint32_t>(r.position.x) > w ||
                uint64_t{r.size.height} + static_cast<uint32_t>(r.position.y) > h)
                return false;
            x = static_cast<uint32_t>(r.position.x);
            y = static_cast<uint32_t>(r.position.y);
            w = r.size.width;
            h = r.size.height;
        }
        if (w < 2 || h < 2) return false;
        // 0: not said, so tightly packed. Below 0, a picture stored from its bottom up, ends up too large to fit.
        const uint64_t stride = data.chunk->stride ? static_cast<uint32_t>(data.chunk->stride) : uint64_t{format.size.width} * 4;
        // Another program's numbers: nothing outside its memory is read.
        const uint64_t first = data.chunk->offset + y * stride + x * 4;
        if (stride % 4 || stride < uint64_t{format.size.width} * 4 || first + (h - 1) * stride + uint64_t{w} * 4 > data.maxsize) {
            if (!std::exchange(bad_logged, true))
                Log::Warn("capture  PipeWire stream %u: a picture that doesn't fit its memory (stride %d, %u bytes)", node,
                          data.chunk->stride, data.maxsize);
            return false;
        }
        const auto* const turned = static_cast<const spa_meta_videotransform*>(
            spa_buffer_find_meta_data(&buffer, SPA_META_VideoTransform, sizeof(spa_meta_videotransform)));
        if (turned && turned->transform != SPA_META_TRANSFORMATION_None && !std::exchange(turned_logged, true))
            Log::Warn("capture  PipeWire stream %u: the monitor is turned (%u); it is recorded as it lies", node, turned->transform);
        picture = {static_cast<const uint8_t*>(data.data) + first, static_cast<uint32_t>(stride), Channels(format.format), w, h};
        return true;
    }

    void Process() {
        pw_buffer* newest = nullptr;
        Picture    picture;
        while (pw_buffer* const b = pw_stream_dequeue_buffer(stream)) {
            Picture read;
            if (!Read(*b->buffer, read)) {
                pw_stream_queue_buffer(stream, b);
                continue;
            }
            if (newest) pw_stream_queue_buffer(stream, newest);
            newest  = b;
            picture = read;
        }
        if (!newest) return;
        owner.OnPicture(picture);
        pw_stream_queue_buffer(stream, newest);  // OpenGL has copied what it was given
    }

    PipeWireCapture&   owner;
    const uint32_t     node;
    pw_thread_loop*    loop     = nullptr;
    pw_context*        context  = nullptr;
    pw_core*           core     = nullptr;
    pw_registry*       registry = nullptr;
    pw_stream*         stream   = nullptr;
    spa_hook           core_listener{}, registry_listener{}, stream_listener{};
    spa_video_info_raw format{};
    int                listed        = 0;
    bool               seen          = false;
    bool               bad_logged    = false;
    bool               turned_logged = false;
};

PipeWireCapture::PipeWireCapture(Connect connect) : connect_(std::move(connect)) {}

PipeWireCapture::~PipeWireCapture() { Close(); }

bool PipeWireCapture::Open(bool capture_cursor, const CaptureTarget& target, const AdapterId& adapter) {
    if (TryOpen(capture_cursor, target, adapter)) return true;
    crash::Fatal(fault_reason_.c_str());
}

bool PipeWireCapture::TryOpen(bool capture_cursor, const CaptureTarget& target, const AdapterId& adapter) {
    Close();
    fault_reason_.clear();
    waiting_ = false;
    cursor_  = capture_cursor;
    device_  = GpuDevice::Open(adapter, fault_reason_);
    if (!device_) return false;
    const Remote remote = connect_(capture_cursor, target);
    if (remote.fd < 0) {
        fault_reason_ = remote.why;
        waiting_      = remote.waiting;
        return false;
    }
    stream_ = std::make_unique<Stream>(*this, remote.node);
    stream_->Start(remote.fd);
    {
        std::unique_lock<std::mutex> lock(mutex_);
        const bool answered = changed_.wait_for(lock, kFormatWait, [&] { return slots_[0] || broken_; });
        if (!answered) fault_reason_ = "the desktop's stream agreed on no picture format";
        else if (broken_) fault_reason_ = issue_;
        else return true;
    }
    Close();
    return false;
}

void PipeWireCapture::Close() {
    stream_ = nullptr;  // joins its thread
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& slot : slots_) slot = nullptr;
    resized_ = nullptr;
    has_frame_.store(false, std::memory_order_release);
    broken_.store(false, std::memory_order_release);
    pending_resize_.Clear();
}

void PipeWireCapture::SetCursorCaptureEnabled(bool enabled) {
    if (enabled != cursor_) Broken("the cursor setting changed");
}

void PipeWireCapture::Broken(const std::string& why, bool gpu) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (broken_) return;
        issue_  = why;
        health_ = gpu ? why : "capture item closed: " + why;  // the supervisor matches that: no GPU is at fault
        broken_.store(true, std::memory_order_release);
    }
    changed_.notify_all();
}

void PipeWireCapture::OnFormat(uint32_t w, uint32_t h) {
    std::string error;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // Later ones show in the frames themselves (OnPicture).
        if (slots_[0] || MakeSlots(w & ~1u, h & ~1u, error)) error.clear();
    }
    if (!error.empty()) return Broken(error, true);
    changed_.notify_all();
}

bool PipeWireCapture::MakeSlots(uint32_t w, uint32_t h, std::string& error) {
    std::shared_ptr<GpuTexture> made[kSlots];
    for (auto& slot : made) {
        slot = GpuTexture::Create(*device_, GL_RGBA8, w, h, error);
        if (!slot) return false;
    }
    std::move(std::begin(made), std::end(made), std::begin(slots_));
    width_.store(w, std::memory_order_release);
    height_.store(h, std::memory_order_release);
    latest_slot_ = 0;
    encoding_slot_.store(kNoSlot, std::memory_order_release);
    has_frame_.store(false, std::memory_order_release);
    return true;
}

void PipeWireCapture::OnPicture(const Picture& picture) {
    std::string error;
    bool        started = false;  // a new size
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!slots_[0]) return;
        const uint32_t forced = forced_w_.load(std::memory_order_acquire);
        const uint32_t w      = forced ? forced : picture.width & ~1u;
        const uint32_t h      = forced ? forced_h_.load(std::memory_order_acquire) : picture.height & ~1u;
        started = pending_resize_.OnFrame(w, h, Width(), Height()) == PendingResize::Step::Started;

        uint32_t    slot   = kNoSlot;
        GpuTexture* target = nullptr;
        if (w == Width() && h == Height()) {
            resized_ = nullptr;
            slot     = (latest_slot_ + 1) % kSlots;
            if (slot == encoding_slot_.load(std::memory_order_acquire)) slot = (slot + 1) % kSlots;
            target = slots_[slot].get();
        } else {
            if (!resized_ || resized_->width != w || resized_->height != h)
                resized_ = GpuTexture::Create(*device_, GL_RGBA8, w, h, error);
            target = resized_.get();
        }
        if (target) {
            const GpuUse use(*device_);
            if (!use.Ok()) return;  // IsHealthy says it
            glBindTexture(GL_TEXTURE_2D, target->id);
            glPixelStorei(GL_UNPACK_ROW_LENGTH, static_cast<GLint>(picture.stride / 4));
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>((std::min)(w, picture.width)),
                            static_cast<GLsizei>((std::min)(h, picture.height)), picture.channels, GL_UNSIGNED_BYTE, picture.pixels);
            glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
            glBindTexture(GL_TEXTURE_2D, 0);
            if (!GlFailed("copying a frame to the GPU", error) && slot != kNoSlot) {
                latest_slot_ = slot;
                ++frames_published_;
                has_frame_.store(true, std::memory_order_release);
            }
        }
    }
    if (started) Log::Info("capture  the picture is %ux%u now", PendingWidth(), PendingHeight());
    if (!error.empty()) Broken(error, true);
}

ICaptureSource::SlotClaim PipeWireCapture::ClaimSlotForEncoding() {
    std::lock_guard<std::mutex> lock(mutex_);
    encoding_slot_.store(latest_slot_, std::memory_order_release);
    return {latest_slot_, frames_published_};
}

bool PipeWireCapture::Recreate(uint32_t w, uint32_t h) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::string                 error;
    auto                        newest = resized_ ? resized_ : has_frame_ ? slots_[latest_slot_] : nullptr;
    if (!MakeSlots(w, h, error)) {
        Log::Warn("capture  couldn't change to %ux%u: %s", w, h, error.c_str());
        return false;
    }
    resized_ = nullptr;
    pending_resize_.Clear();
    if (newest && newest->width == w && newest->height == h) {
        slots_[0] = std::move(newest);
        ++frames_published_;
        has_frame_.store(true, std::memory_order_release);
    } else if (newest) {  // it changed again meanwhile, and maybe no other frame comes to say so
        pending_resize_.OnFrame(newest->width, newest->height, w, h);
        resized_ = std::move(newest);
    }
    return true;
}

bool PipeWireCapture::IsHealthy() const { return !broken_.load(std::memory_order_acquire) && device_ && !device_->Lost(); }

const char* PipeWireCapture::HealthIssue() const {
    if (broken_.load(std::memory_order_acquire)) return health_.c_str();
    return device_ && device_->Lost() ? "the GPU was reset" : "healthy";
}

void PipeWireCapture::ReadSlotRegionBGRA(uint32_t slot, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                         std::vector<uint8_t>& out_bgra, uint32_t& out_row_pitch) {
    out_row_pitch = w * 4;
    out_bgra.resize(static_cast<size_t>(w) * h * 4);
    std::string error;
    if (slots_[slot] && slots_[slot]->ReadPixels(x, y, w, h, out_bgra.data(), error)) return;
    out_bgra.clear();
    out_row_pitch = 0;
}

void PipeWireCapture::TestForceContentSize(uint32_t w, uint32_t h) {
    forced_h_.store(h & ~1u, std::memory_order_release);
    forced_w_.store(w & ~1u, std::memory_order_release);
}

}  // namespace ombra
