#include "support/pipewire_linux.h"

#include <doctest/doctest.h>

#include <pipewire/pipewire.h>
#include <spa/param/buffers.h>
#include <spa/param/format-utils.h>
#include <spa/param/video/format-utils.h>
#include <spa/pod/builder.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string_view>
#include <thread>

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

namespace ombra::test {

namespace {

constexpr auto kLimit = std::chrono::seconds(5);

int Dial(const std::string& path) {
    const int   fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::strncpy(address.sun_path, path.c_str(), sizeof(address.sun_path) - 1);
    if (connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof address) == 0) return fd;
    close(fd);
    return -1;
}

}  // namespace

TestPipeWire::TestPipeWire() {
    char folder[] = "/tmp/ombra-pw-XXXXXX";  // short: a socket's path has a limit
    REQUIRE(mkdtemp(folder));
    folder_ = folder;
    const std::string runtime = "XDG_RUNTIME_DIR=" + folder_;
    pid_ = fork();
    if (pid_ == 0) {
        // Only what is allowed between fork and exec in a program with threads.
        const char* const arguments[] = {"/usr/bin/pipewire", nullptr};
        const char* const environment[] = {runtime.c_str(), "PATH=/usr/bin:/bin", nullptr};
        execve(arguments[0], const_cast<char**>(arguments), const_cast<char**>(environment));
        _exit(127);
    }
    REQUIRE(pid_ > 0);
    // Its socket is there once it listens.
    for (const auto end = std::chrono::steady_clock::now() + kLimit; std::chrono::steady_clock::now() < end;) {
        if (const int fd = Connect(); fd >= 0) {
            close(fd);
            return;
        }
        int status = 0;
        if (waitpid(pid_, &status, WNOHANG) == pid_) {
            pid_ = -1;
            if (WIFEXITED(status) && WEXITSTATUS(status) == 127) return;
            FAIL("PipeWire ended at its start, status " << status);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    FAIL("PipeWire didn't listen");
}

TestPipeWire::~TestPipeWire() {
    Stop();
    std::error_code ignored;
    std::filesystem::remove_all(folder_, ignored);
}

void TestPipeWire::Stop() {
    if (pid_ <= 0) return;
    kill(pid_, SIGKILL);
    waitpid(pid_, nullptr, 0);
    pid_ = -1;
}

// The socket whose clients may do everything: no session manager is there to allow more on the other.
int TestPipeWire::Connect() const { return Dial(folder_ + "/pipewire-0-manager"); }

struct PictureSource::Impl {
    pw_thread_loop* loop     = nullptr;
    pw_context*     context  = nullptr;
    pw_core*        core     = nullptr;
    pw_registry*    registry = nullptr;
    pw_stream*      stream   = nullptr;
    pw_proxy*       link     = nullptr;
    spa_hook        registry_listener{}, stream_listener{};

    // All under the loop's lock.
    uint32_t w = 0, h = 0, colour = 0;
    uint32_t capture = PW_ID_ANY;  // the capturing node
    bool     streaming = false;
    bool     owed      = true;  // a picture not sent yet
    bool     empty     = false;
    uint32_t   turn = 0;
    spa_region crop{};

    std::mutex              mutex;
    std::condition_variable changed;
    uint32_t                node = PW_ID_ANY;

    const spa_pod* Format(spa_pod_builder& pod) const {
        const spa_rectangle size = SPA_RECTANGLE(w, h);
        const spa_fraction  rate = SPA_FRACTION(0, 1), least = SPA_FRACTION(0, 1), most = SPA_FRACTION(60, 1);
        return static_cast<const spa_pod*>(spa_pod_builder_add_object(
            &pod, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat, SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
            SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), SPA_FORMAT_VIDEO_format, SPA_POD_Id(SPA_VIDEO_FORMAT_BGRx),
            SPA_FORMAT_VIDEO_size, SPA_POD_Rectangle(&size), SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction(&rate),
            SPA_FORMAT_VIDEO_maxFramerate, SPA_POD_CHOICE_RANGE_Fraction(&most, &least, &most)));
    }

    uint32_t Stride() const { return w * 4 + 64; }  // not the width's: a reader must go by it

    void Appeared(uint32_t id, const char* type, const spa_dict* props) {
        const auto value = [&](const char* key) {
            const char* const v = props ? spa_dict_lookup(props, key) : nullptr;
            return std::string_view(v ? v : "");
        };
        if (type == std::string_view(PW_TYPE_INTERFACE_Node) && value(PW_KEY_NODE_NAME) == "ombra-screen-capture") capture = id;
        if (type != std::string_view(PW_TYPE_INTERFACE_Port) || value(PW_KEY_NODE_ID) != std::to_string(capture)) return;
        if (link) pw_proxy_destroy(link);
        pw_properties* const ends = pw_properties_new(nullptr, nullptr);
        pw_properties_setf(ends, PW_KEY_LINK_OUTPUT_NODE, "%u", pw_stream_get_node_id(stream));
        pw_properties_setf(ends, PW_KEY_LINK_INPUT_NODE, "%u", capture);
        link = static_cast<pw_proxy*>(pw_core_create_object(core, "link-factory", PW_TYPE_INTERFACE_Link, PW_VERSION_LINK, &ends->dict, 0));
        pw_properties_free(ends);
        owed = true;  // a new viewer gets the picture, as from a real desktop (believed)
    }

    void Send() {
        if (streaming && owed) pw_stream_trigger_process(stream);
    }

    void Process() {
        if (!owed) return;
        pw_buffer* const b = pw_stream_dequeue_buffer(stream);
        if (!b) return;
        spa_data& data = b->buffer->datas[0];
        if (!data.data || data.maxsize < Stride() * h) {  // one of the size before
            data.chunk->size = 0;
            pw_stream_queue_buffer(stream, b);
            return;
        }
        for (uint32_t y = 0; y < h; ++y) {
            auto* const row = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(data.data) + y * Stride());
            std::fill(row, row + w, colour);
            std::fill(row + w, row + Stride() / 4, 0x00FF00FFu);  // must not show
        }
        *static_cast<uint32_t*>(data.data) = 0x00FFFFFF;
        data.chunk->offset = 0;
        data.chunk->stride = static_cast<int32_t>(Stride());
        data.chunk->size   = empty ? 0 : Stride() * h;
        data.chunk->flags  = 0;
        if (auto* const meta = static_cast<spa_meta_videotransform*>(
                spa_buffer_find_meta_data(b->buffer, SPA_META_VideoTransform, sizeof(spa_meta_videotransform))))
            meta->transform = turn;
        if (auto* const meta =
                static_cast<spa_meta_region*>(spa_buffer_find_meta_data(b->buffer, SPA_META_VideoCrop, sizeof(spa_meta_region))))
            meta->region = crop;
        owed = empty = false;
        pw_stream_queue_buffer(stream, b);
        pw_thread_loop_signal(loop, false);
    }
};

PictureSource::PictureSource(const TestPipeWire& daemon, uint32_t w, uint32_t h) : impl_(std::make_unique<Impl>()) {
    static const bool started = [] { pw_init(nullptr, nullptr); return true; }();
    (void)started;
    Impl& s   = *impl_;
    s.w       = w;
    s.h       = h;
    s.loop    = pw_thread_loop_new("pictures", nullptr);
    s.context = pw_context_new(pw_thread_loop_get_loop(s.loop), nullptr, 0);
    s.core    = pw_context_connect_fd(s.context, daemon.Connect(), nullptr, 0);
    REQUIRE(s.core);
    s.stream = pw_stream_new(s.core, "pictures", pw_properties_new(PW_KEY_MEDIA_CLASS, "Video/Source", nullptr));
    static const pw_stream_events events = [] {
        pw_stream_events e{};
        e.version       = PW_VERSION_STREAM_EVENTS;
        e.state_changed = [](void* self, pw_stream_state, pw_stream_state now, const char* why) {
            auto& s = *static_cast<Impl*>(self);
            if (why) MESSAGE("the test's picture stream: " << why);
            s.streaming = now == PW_STREAM_STATE_STREAMING;
            {
                std::lock_guard<std::mutex> lock(s.mutex);
                s.node = pw_stream_get_node_id(s.stream);
            }
            s.changed.notify_all();
            s.Send();
        };
        e.param_changed = [](void* self, uint32_t id, const spa_pod* param) {
            auto& s = *static_cast<Impl*>(self);
            if (id != SPA_PARAM_Format || !param) return;
            uint8_t         room[512];
            spa_pod_builder pod      = SPA_POD_BUILDER_INIT(room, sizeof room);
            const spa_pod*  params[] = {static_cast<const spa_pod*>(spa_pod_builder_add_object(
                &pod, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 8),
                SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1), SPA_PARAM_BUFFERS_size, SPA_POD_Int(static_cast<int>(s.Stride() * s.h)),
                SPA_PARAM_BUFFERS_stride, SPA_POD_Int(static_cast<int>(s.Stride())), SPA_PARAM_BUFFERS_dataType,
                SPA_POD_CHOICE_FLAGS_Int(1 << SPA_DATA_MemFd))),
                static_cast<const spa_pod*>(spa_pod_builder_add_object(
                    &pod, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_VideoTransform),
                    SPA_PARAM_META_size, SPA_POD_Int(sizeof(spa_meta_videotransform)))),
                static_cast<const spa_pod*>(spa_pod_builder_add_object(
                    &pod, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_VideoCrop),
                    SPA_PARAM_META_size, SPA_POD_Int(sizeof(spa_meta_region))))};
            pw_stream_update_params(s.stream, params, 3);
        };
        e.add_buffer = [](void* self, pw_buffer*) { static_cast<Impl*>(self)->owed = true; };
        e.process    = [](void* self) { static_cast<Impl*>(self)->Process(); };
        return e;
    }();
    pw_stream_add_listener(s.stream, &s.stream_listener, &events, &s);
    uint8_t         room[512];
    spa_pod_builder pod      = SPA_POD_BUILDER_INIT(room, sizeof room);
    const spa_pod*  params[] = {s.Format(pod)};
    REQUIRE(pw_stream_connect(s.stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
                              static_cast<pw_stream_flags>(PW_STREAM_FLAG_DRIVER | PW_STREAM_FLAG_MAP_BUFFERS), params, 1) >= 0);
    s.registry = pw_core_get_registry(s.core, PW_VERSION_REGISTRY, 0);
    static const pw_registry_events registry_events = [] {
        pw_registry_events e{};
        e.version = PW_VERSION_REGISTRY_EVENTS;
        e.global  = [](void* self, uint32_t id, uint32_t, const char* type, uint32_t, const spa_dict* props) {
            static_cast<Impl*>(self)->Appeared(id, type, props);
        };
        return e;
    }();
    pw_registry_add_listener(s.registry, &s.registry_listener, &registry_events, &s);
    REQUIRE(pw_thread_loop_start(s.loop) >= 0);
    std::unique_lock<std::mutex> lock(s.mutex);
    REQUIRE(s.changed.wait_for(lock, kLimit, [&] { return s.node != PW_ID_ANY; }));
}

PictureSource::~PictureSource() {
    Impl& s = *impl_;
    pw_thread_loop_stop(s.loop);
    if (s.link) pw_proxy_destroy(s.link);
    pw_proxy_destroy(reinterpret_cast<pw_proxy*>(s.registry));
    pw_stream_destroy(s.stream);
    pw_core_disconnect(s.core);
    pw_context_destroy(s.context);
    pw_thread_loop_destroy(s.loop);
}

uint32_t PictureSource::Node() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->node;
}

void PictureSource::Show(uint32_t bgrx) {
    pw_thread_loop_lock(impl_->loop);
    impl_->colour = bgrx;
    impl_->owed   = true;
    impl_->Send();
    pw_thread_loop_unlock(impl_->loop);
}

void PictureSource::Place(uint32_t turn, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    pw_thread_loop_lock(impl_->loop);
    impl_->turn = turn;
    impl_->crop = {{static_cast<int32_t>(x), static_cast<int32_t>(y)}, {w, h}};
    impl_->owed = true;
    impl_->Send();
    pw_thread_loop_unlock(impl_->loop);
}

void PictureSource::SendEmpty() {
    pw_thread_loop_lock(impl_->loop);
    impl_->owed = impl_->empty = true;
    impl_->Send();
    while (impl_->empty && pw_thread_loop_timed_wait(impl_->loop, 5) == 0) {}
    CHECK_FALSE(impl_->empty);
    pw_thread_loop_unlock(impl_->loop);
}

void PictureSource::Resize(uint32_t w, uint32_t h, uint32_t bgrx) {
    pw_thread_loop_lock(impl_->loop);
    impl_->w      = w;
    impl_->h      = h;
    impl_->colour = bgrx;
    uint8_t         room[512];
    spa_pod_builder pod      = SPA_POD_BUILDER_INIT(room, sizeof room);
    const spa_pod*  params[] = {impl_->Format(pod)};
    pw_stream_update_params(impl_->stream, params, 1);  // the new buffers bring the picture (add_buffer)
    pw_thread_loop_unlock(impl_->loop);
}

}  // namespace ombra::test
