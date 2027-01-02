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
#include <cinttypes>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <iterator>
#include <unordered_map>
#include <utility>

#include <unistd.h>

namespace ombra {

namespace {

// For the desktop and PipeWire to agree on a picture format, which no dialog is part of. Not measured.
constexpr auto kFormatWait = std::chrono::seconds(5);

// After that, for the first picture, whose size the slots take. A desktop is believed to send it at once; one
// that doesn't is set up by the format's size. Not measured.
constexpr auto kPictureWait = std::chrono::seconds(1);
// For the GPU to have read a shared picture, which is under a millisecond unless a game keeps it busy (believed).
// Past it the desktop gets the memory back anyway, and that one picture may be torn.
constexpr auto kReadWait = std::chrono::milliseconds(100);

constexpr uint32_t kMaxSide = 16384;

constexpr uint32_t Fourcc(const char (&name)[5]) {
    return static_cast<uint32_t>(name[0]) | static_cast<uint32_t>(name[1]) << 8 | static_cast<uint32_t>(name[2]) << 16 |
           static_cast<uint32_t>(name[3]) << 24;
}

// The same four layouts as each API names them, the best first.
struct PixelFormat {
    spa_video_format spa;
    GLenum           channels;
    uint32_t         fourcc;
};
constexpr PixelFormat kFormats[] = {{SPA_VIDEO_FORMAT_BGRx, GL_BGRA, Fourcc("XR24")},
                                    {SPA_VIDEO_FORMAT_BGRA, GL_BGRA, Fourcc("AR24")},
                                    {SPA_VIDEO_FORMAT_RGBx, GL_RGBA, Fourcc("XB24")},
                                    {SPA_VIDEO_FORMAT_RGBA, GL_RGBA, Fourcc("AB24")}};

const PixelFormat* Known(uint32_t spa) {
    const auto* const f = std::ranges::find(kFormats, spa, [](const PixelFormat& p) { return static_cast<uint32_t>(p.spa); });
    return f == std::end(kFormats) ? nullptr : f;
}

// Each drawn pixel is the source's at `origin` + x * `right` + y * `down`.
constexpr const char* kPlace = R"(#version 330 core
uniform sampler2D src;
uniform ivec2 origin, right, down;
out vec4 colour;
void main() {
    ivec2 at = ivec2(gl_FragCoord.xy);
    colour = texelFetch(src, origin + at.x * right + at.y * down, 0);
}
)";

// How a turned picture is read, by SPA_META_TRANSFORMATION_*. `last_*`: read from the far edge.
struct Turn {
    bool last_x, last_y;
    int  right_x, right_y, down_x, down_y;
    bool Sideways() const { return right_x == 0; }
};
constexpr Turn kTurns[] = {{false, false, 1, 0, 0, 1},  {false, true, 0, -1, 1, 0},  {true, true, -1, 0, 0, -1},
                           {true, false, 0, 1, -1, 0},  {true, false, -1, 0, 0, 1},  {false, false, 0, 1, 1, 0},
                           {false, true, 1, 0, 0, -1},  {true, true, 0, -1, -1, 0}};

}  // namespace

struct PipeWireCapture::Picture {
    const uint8_t*    pixels   = nullptr;  // in memory: the first one shown
    uint32_t          stride   = 0;        // in bytes, a multiple of 4
    GLenum            channels = 0;
    const GpuTexture* shared   = nullptr;  // on the GPU: all of it
    uint32_t          x = 0, y = 0, width = 0, height = 0;  // the part shown
    uint32_t          turn = 0;  // kTurns

    uint32_t ShownWidth() const { return kTurns[turn].Sideways() ? height : width; }
    uint32_t ShownHeight() const { return kTurns[turn].Sideways() ? width : height; }
};

// Everything here but Start and the destructor runs on the loop's thread.
struct PipeWireCapture::Stream {
    Stream(PipeWireCapture& owner_in, uint32_t node_in, bool share_in) : owner(owner_in), node(node_in), share(share_in) {}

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
            e.remove_buffer = [](void* self, pw_buffer* b) { static_cast<Stream*>(self)->shared.erase(b); };
            e.process       = [](void* self) { static_cast<Stream*>(self)->Process(); };
            return e;
        }();
        pw_stream_add_listener(stream, &stream_listener, &stream_events, this);

        for (size_t i = 0; share && i < std::size(kFormats); ++i) {
            modifiers[i] = owner.device_->ImportableModifiers(kFormats[i].fourcc);
            if (modifiers[i].size() > kMaxModifiers) modifiers[i].resize(kMaxModifiers);
        }
        reoffer = pw_loop_add_event(pw_thread_loop_get_loop(loop), [](void* self, uint64_t) {
            auto* const s      = static_cast<Stream*>(self);
            const int   result = s->Offer([&](const spa_pod** params, uint32_t count) {
                return pw_stream_update_params(s->stream, params, count);
            });
            if (result < 0) s->owner.Broken(std::string("PipeWire took no other picture formats: ") + spa_strerror(result));
        }, this);
        const int connected = Offer([&](const spa_pod** params, uint32_t count) {
            return pw_stream_connect(stream, PW_DIRECTION_INPUT, node,
                                     static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS),
                                     params, count);
        });
        if (connected < 0) return owner.Broken(std::string("PipeWire refused the stream: ") + spa_strerror(connected));
        if (pw_thread_loop_start(loop) < 0) owner.Broken("PipeWire's thread didn't start");
    }

    ~Stream() {
        if (loop) pw_thread_loop_stop(loop);
        if (stream) pw_stream_destroy(stream);
        if (reoffer) pw_loop_destroy_source(pw_thread_loop_get_loop(loop), reoffer);
        if (registry) pw_proxy_destroy(reinterpret_cast<pw_proxy*>(registry));
        if (core) pw_core_disconnect(core);
        if (context) pw_context_destroy(context);
        if (loop) pw_thread_loop_destroy(loop);
    }

    // Every picture format that will do, the best first: on the GPU in each layout it can read, then in memory.
    template <typename Use>
    int Offer(const Use& use) {
        std::vector<uint8_t> room(1024 + std::size(kFormats) * (512 + kMaxModifiers * sizeof(int64_t)));
        spa_pod_builder      pod     = SPA_POD_BUILDER_INIT(room.data(), static_cast<uint32_t>(room.size()));
        const spa_rectangle  usual   = SPA_RECTANGLE(1920, 1080);
        const spa_rectangle  least   = SPA_RECTANGLE(2, 2);
        const spa_rectangle  most    = SPA_RECTANGLE(kMaxSide, kMaxSide);
        const spa_fraction   rate    = SPA_FRACTION(60, 1);
        const spa_fraction   slowest = SPA_FRACTION(0, 1);  // 0: only when something changed
        const spa_fraction   fastest = SPA_FRACTION(1000, 1);
        const auto           offer   = [&](const PixelFormat& format, const std::vector<uint64_t>& layouts) {
            spa_pod_frame object, choice;
            spa_pod_builder_push_object(&pod, &object, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
            spa_pod_builder_add(&pod, SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype,
                                SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), SPA_FORMAT_VIDEO_format, SPA_POD_Id(format.spa), 0);
            if (!layouts.empty()) {
                spa_pod_builder_prop(&pod, SPA_FORMAT_VIDEO_modifier, SPA_POD_PROP_FLAG_MANDATORY | SPA_POD_PROP_FLAG_DONT_FIXATE);
                spa_pod_builder_push_choice(&pod, &choice, SPA_CHOICE_Enum, 0);
                spa_pod_builder_long(&pod, static_cast<int64_t>(layouts[0]));  // the default, then all of them
                for (const uint64_t layout : layouts) spa_pod_builder_long(&pod, static_cast<int64_t>(layout));
                spa_pod_builder_pop(&pod, &choice);
            }
            spa_pod_builder_add(&pod, SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&usual, &least, &most),
                                SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&rate, &slowest, &fastest), 0);
            return static_cast<const spa_pod*>(spa_pod_builder_pop(&pod, &object));
        };
        std::vector<const spa_pod*> params;
        for (size_t i = 0; i < std::size(kFormats); ++i)
            if (!modifiers[i].empty()) params.push_back(offer(kFormats[i], modifiers[i]));
        offered_shared = !params.empty();
        for (const PixelFormat& format : kFormats) params.push_back(offer(format, {}));
        return use(params.data(), static_cast<uint32_t>(params.size()));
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
            subtype != SPA_MEDIA_SUBTYPE_raw || spa_format_video_raw_parse(param, &format) < 0 || !Known(format.format) ||
            format.size.width < 2 || format.size.height < 2 || format.size.width > kMaxSide || format.size.height > kMaxSide) {
            format = {};
            return owner.Broken("the desktop chose a picture format that wasn't offered");
        }
        on_gpu = spa_pod_find_prop(param, nullptr, SPA_FORMAT_VIDEO_modifier) != nullptr;
        char layout[32] = "in memory";
        if (on_gpu) std::snprintf(layout, sizeof layout, "layout 0x%" PRIx64, static_cast<uint64_t>(format.modifier));
        Log::Info("capture  PipeWire stream %u: %ux%u, format %u, at most %u/%u fps, %s", node, format.size.width,
                  format.size.height, static_cast<unsigned>(format.format), format.max_framerate.num, format.max_framerate.denom,
                  layout);
        if (!on_gpu && offered_shared)
            Log::Warn("capture  the desktop shares no picture with the GPU that records: each one is copied through memory");

        uint8_t         room[1024];
        spa_pod_builder pod      = SPA_POD_BUILDER_INIT(room, sizeof room);
        const spa_pod*  params[] = {
            static_cast<const spa_pod*>(spa_pod_builder_add_object(
                &pod, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_dataType,
                SPA_POD_CHOICE_FLAGS_Int(on_gpu ? 1 << SPA_DATA_DmaBuf : (1 << SPA_DATA_MemPtr) | (1 << SPA_DATA_MemFd)))),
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
        const PixelFormat* const pixel = Known(format.format);
        if (buffer.n_datas == 0 || !pixel) return false;
        const spa_data& data = buffer.datas[0];
        if (!data.chunk || data.chunk->size == 0 || (data.chunk->flags & SPA_CHUNK_FLAG_CORRUPTED)) return false;
        if (on_gpu ? data.type != SPA_DATA_DmaBuf : !data.data) return false;

        uint32_t          x = 0, y = 0;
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
        const auto* const turned = static_cast<const spa_meta_videotransform*>(
            spa_buffer_find_meta_data(&buffer, SPA_META_VideoTransform, sizeof(spa_meta_videotransform)));
        picture = {.channels = pixel->channels, .x = x, .y = y, .width = w, .height = h,
                   .turn = turned && turned->transform < std::size(kTurns) ? turned->transform : 0};
        if (on_gpu) return true;  // Share brings the texture, once this is the newest
        // 0: not said, so tightly packed. Below 0, a picture stored from its bottom up, ends up too large to fit.
        const uint64_t stride = data.chunk->stride ? static_cast<uint32_t>(data.chunk->stride) : uint64_t{format.size.width} * 4;
        // Another program's numbers: nothing outside its memory is read.
        const uint64_t first = data.chunk->offset + y * stride + uint64_t{x} * 4;
        if (stride % 4 || stride < uint64_t{format.size.width} * 4 || first + (h - 1) * stride + uint64_t{w} * 4 > data.maxsize) {
            if (!std::exchange(bad_logged, true))
                Log::Warn("capture  PipeWire stream %u: a picture that doesn't fit its memory (stride %d, %u bytes)", node,
                          data.chunk->stride, data.maxsize);
            return false;
        }
        picture.pixels = static_cast<const uint8_t*>(data.data) + first;
        picture.stride = static_cast<uint32_t>(stride);
        return true;
    }

    // The texture over a shared buffer's memory, made once per buffer. Null: this GPU can't read that layout after
    // all, so the desktop is asked for another.
    const GpuTexture* Share(pw_buffer* b) {
        const spa_buffer& buffer = *b->buffer;
        std::string       error;
        if (buffer.n_datas > DmaBuf::kMaxPlanes) error = std::to_string(buffer.n_datas) + " planes";
        DmaBuf memory{.fourcc = Known(format.format)->fourcc, .modifier = format.modifier, .width = format.size.width,
                      .height = format.size.height, .plane_count = (std::min)(buffer.n_datas, DmaBuf::kMaxPlanes)};
        for (uint32_t i = 0; i < memory.plane_count; ++i) {
            const spa_data& data = buffer.datas[i];
            if (data.type != SPA_DATA_DmaBuf || !data.chunk) error = "a plane that isn't shared";
            else memory.planes[i] = {static_cast<int>(data.fd), data.chunk->offset, static_cast<uint32_t>(data.chunk->stride)};
        }
        const auto same = [](const DmaBuf::Plane& p, const DmaBuf::Plane& q) {
            return p.fd == q.fd && p.offset == q.offset && p.pitch == q.pitch;
        };
        if (const auto known = shared.find(b); known != shared.end() && std::ranges::equal(known->second.planes, memory.planes, same))
            return known->second.texture.get();
        auto texture = error.empty() ? GpuTexture::Import(*owner.device_, GL_RGBA8, memory, error, true) : nullptr;
        if (texture) {
            Shared& kept = shared[b];
            std::ranges::copy(memory.planes, kept.planes);
            kept.texture = std::move(texture);
            return kept.texture.get();
        }
        unreadable.store(true, std::memory_order_release);
        // Once per layout: the pictures still on their way fail the same.
        if (std::erase(modifiers[Known(format.format) - kFormats], static_cast<uint64_t>(format.modifier))) {
            Log::Warn("capture  a shared picture in layout 0x%" PRIx64 " can't be read (%s): asking for another",
                      static_cast<uint64_t>(format.modifier), error.c_str());
            pw_loop_signal_event(pw_thread_loop_get_loop(loop), reoffer);
        }
        return nullptr;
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
        if (on_gpu) picture.shared = Share(newest);
        if (picture.pixels || picture.shared) {
            // OpenGL has copied what came from memory. A shared picture may be drawn over once it is given back.
            const auto read = owner.OnPicture(picture);
            if (read && !read->Wait(kReadWait) && !std::exchange(slow_logged, true))
                Log::Warn("capture  the GPU hadn't read a picture after %d ms (EGL 0x%04X)",
                          static_cast<int>(kReadWait.count()), static_cast<unsigned>(eglGetError()));
        }
        pw_stream_queue_buffer(stream, newest);
    }

    static constexpr size_t kMaxModifiers = 128;

    PipeWireCapture&   owner;
    const uint32_t     node;
    const bool         share;  // pictures on the GPU are asked for, where it can read any
    pw_thread_loop*    loop     = nullptr;
    pw_context*        context  = nullptr;
    pw_core*           core     = nullptr;
    pw_registry*       registry = nullptr;
    pw_stream*         stream   = nullptr;
    spa_hook           core_listener{}, registry_listener{}, stream_listener{};
    spa_source*        reoffer  = nullptr;
    spa_video_info_raw format{};
    bool               on_gpu = false;  // `format` is for shared pictures
    int                listed = 0;
    bool               seen   = false;
    bool               offered_shared = false, bad_logged = false, slow_logged = false;

    std::vector<uint64_t>                                          modifiers[std::size(kFormats)];
    struct Shared {
        DmaBuf::Plane               planes[DmaBuf::kMaxPlanes];
        std::shared_ptr<GpuTexture> texture;
    };
    std::unordered_map<const pw_buffer*, Shared> shared;
    std::atomic<bool>                            unreadable{false};  // a shared picture came that the GPU can't read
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
    if (!device_ || !place_.emplace().Open(*device_, "place", kPlace, fault_reason_)) return false;
    for (const bool share : {true, false}) {
        const Remote remote = connect_(capture_cursor, target);
        if (remote.fd < 0) {
            fault_reason_ = remote.why;
            waiting_      = remote.waiting;
            break;
        }
        stream_ = std::make_unique<Stream>(*this, remote.node, share);
        stream_->Start(remote.fd);
        {
            std::unique_lock<std::mutex> lock(mutex_);
            const bool answered = changed_.wait_for(lock, kFormatWait, [&] { return format_w_ || broken_; });
            if (answered) changed_.wait_for(lock, kPictureWait, [&] { return slots_[0] || broken_; });
            // The only picture of a desktop that stands still may have been one the GPU can't read, and nothing says
            // that asking for another layout brings a second one. A new stream gets its first picture again.
            if (share && !slots_[0] && !broken_ && stream_->unreadable.load(std::memory_order_acquire)) {
                Log::Warn("capture  no picture the GPU can read: starting again with pictures through memory");
                lock.unlock();
                stream_   = nullptr;  // joins its thread, which takes the lock
                format_w_ = format_h_ = 0;
                continue;
            }
            if (!answered) fault_reason_ = "the desktop's stream agreed on no picture format";
            else if (broken_) fault_reason_ = issue_;
            else if (slots_[0] || MakeSlots(format_w_, format_h_, fault_reason_)) return true;
        }
        break;
    }
    Close();
    return false;
}

void PipeWireCapture::Close() {
    stream_ = nullptr;  // joins its thread
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& slot : slots_) slot = nullptr;
    resized_ = upload_ = nullptr;
    place_.reset();
    format_w_ = format_h_ = 0;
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
    {
        std::lock_guard<std::mutex> lock(mutex_);
        format_w_ = w & ~1u;
        format_h_ = h & ~1u;
    }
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

bool PipeWireCapture::DrawInto(const GpuTexture& target, const Picture& picture, std::string& error) {
    const auto upload = [&](const GpuTexture& to) {
        glBindTexture(GL_TEXTURE_2D, to.id);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, static_cast<GLint>(picture.stride / 4));
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>((std::min)(to.width, picture.width)),
                        static_cast<GLsizei>((std::min)(to.height, picture.height)), picture.channels, GL_UNSIGNED_BYTE, picture.pixels);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        glBindTexture(GL_TEXTURE_2D, 0);
    };
    if (!picture.shared && picture.turn == 0) {
        upload_ = nullptr;
        upload(target);
        return !GlFailed("copying a frame to the GPU", error);
    }
    const GpuTexture* source = picture.shared;
    int               x = static_cast<int>(picture.x), y = static_cast<int>(picture.y);
    if (!source) {
        if (!upload_ || upload_->width != picture.width || upload_->height != picture.height)
            upload_ = GpuTexture::Create(*device_, GL_RGBA8, picture.width, picture.height, error);
        if (!upload_) return false;
        upload(*upload_);
        source = upload_.get();
        x = y = 0;
    }
    const Turn& turn = kTurns[picture.turn];
    place_->Set("origin", x + (turn.last_x ? static_cast<int>(picture.width) - 1 : 0),
                y + (turn.last_y ? static_cast<int>(picture.height) - 1 : 0));
    place_->Set("right", turn.right_x, turn.right_y);
    place_->Set("down", turn.down_x, turn.down_y);
    place_->Draw(*source, target);
    return !GlFailed("drawing a frame", error);
}

std::unique_ptr<GpuFence> PipeWireCapture::OnPicture(const Picture& picture) {
    std::unique_ptr<GpuFence> read;
    std::string               error;
    bool                      started = false;  // a new size
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const uint32_t forced = forced_w_.load(std::memory_order_acquire);
        const uint32_t w      = forced ? forced : picture.ShownWidth() & ~1u;
        const uint32_t h      = forced ? forced_h_.load(std::memory_order_acquire) : picture.ShownHeight() & ~1u;
        uint32_t       slot   = kNoSlot;
        GpuTexture*    target = nullptr;
        if (slots_[0] || MakeSlots(w, h, error)) {
            started = pending_resize_.OnFrame(w, h, Width(), Height()) == PendingResize::Step::Started;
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
        }
        if (target) {
            const GpuUse use(*device_);
            if (!use.Ok()) return nullptr;  // IsHealthy says it
            if (DrawInto(*target, picture, error) && slot != kNoSlot) {
                latest_slot_ = slot;
                ++frames_published_;
                has_frame_.store(true, std::memory_order_release);
            }
            if (picture.shared) read = std::make_unique<GpuFence>(*device_);
        }
    }
    changed_.notify_all();
    if (started) Log::Info("capture  the picture is %ux%u now", PendingWidth(), PendingHeight());
    if (!error.empty()) Broken(error, true);
    return read;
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
