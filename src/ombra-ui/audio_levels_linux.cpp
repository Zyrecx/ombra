// PipeWire has no peak meter to ask, so each target gets a small listening stream. Its links are passive: it hears
// a device only while something else keeps it running, and never opens a microphone by itself.
#include "ombra-ui/audio_levels.h"

#include "ombra/log.h"
#include "ombra/util.h"

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ombra_ui {

namespace {

std::string Value(const spa_dict* props, const char* key) {
    const char* v = props ? spa_dict_lookup(props, key) : nullptr;
    return v ? v : "";
}

// Listens to one node, or to the default device.
class Tap {
public:
    // `node`: its object.serial or its name, "" for the default. `sink`: what plays there, not a source.
    Tap(pw_core* core, const std::string& node, bool sink) {
        pw_properties* props = pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Capture", PW_KEY_APP_NAME, "Ombra",
                                                 PW_KEY_NODE_PASSIVE, "true", PW_KEY_STREAM_MONITOR, "true", PW_KEY_STREAM_DONT_REMIX, "true", nullptr);
        if (!node.empty()) pw_properties_set(props, PW_KEY_TARGET_OBJECT, node.c_str());
        if (sink) pw_properties_set(props, PW_KEY_STREAM_CAPTURE_SINK, "true");
        stream_ = pw_stream_new(core, "Ombra level meter", props);
        if (!stream_) return;
        static const pw_stream_events events = [] {
            pw_stream_events e{};
            e.version = PW_VERSION_STREAM_EVENTS;
            e.process = [](void* self) { static_cast<Tap*>(self)->Process(); };
            return e;
        }();
        pw_stream_add_listener(stream_, &listener_, &events, this);
        uint8_t            room[512];
        spa_pod_builder    pod = SPA_POD_BUILDER_INIT(room, sizeof room);
        spa_audio_info_raw format{};  // the node's own rate and channels
        format.format           = SPA_AUDIO_FORMAT_F32;
        const spa_pod* params[] = {spa_format_audio_raw_build(&pod, SPA_PARAM_EnumFormat, &format)};
        pw_stream_connect(stream_, PW_DIRECTION_INPUT, PW_ID_ANY,
                          static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS), params, 1);
    }
    ~Tap() {
        if (stream_) pw_stream_destroy(stream_);
    }
    Tap(const Tap&) = delete;
    Tap& operator=(const Tap&) = delete;

    float TakePeak() { return peak_.exchange(0.0f, std::memory_order_relaxed); }  // since the last call

private:
    void Process() {
        pw_buffer* b = pw_stream_dequeue_buffer(stream_);
        if (!b) return;
        const spa_data& d = b->buffer->datas[0];
        if (d.data && d.chunk->offset <= d.maxsize) {
            const uint32_t bytes = (std::min)(d.chunk->size, d.maxsize - d.chunk->offset);
            const auto*    s     = reinterpret_cast<const float*>(static_cast<const uint8_t*>(d.data) + d.chunk->offset);
            float          peak  = 0.0f;
            for (uint32_t i = 0; i < bytes / sizeof(float); ++i) peak = (std::max)(peak, std::fabs(s[i]));
            float before = peak_.load(std::memory_order_relaxed);
            while (peak > before && !peak_.compare_exchange_weak(before, peak, std::memory_order_relaxed)) {}
        }
        pw_stream_queue_buffer(stream_, b);
    }

    pw_stream*         stream_ = nullptr;
    spa_hook           listener_{};
    std::atomic<float> peak_{0.0f};
};

class PipeWireLevelReader final : public LevelReader {
public:
    PipeWireLevelReader() {
        static const bool started = [] { pw_init(nullptr, nullptr); return true; }();
        (void)started;
        loop_    = pw_thread_loop_new("level-meters", nullptr);
        context_ = loop_ ? pw_context_new(pw_thread_loop_get_loop(loop_), nullptr, 0) : nullptr;
        core_    = context_ ? pw_context_connect(context_, nullptr, 0) : nullptr;
        if (!core_) {
            ombra::Log::Warn("audio levels: no PipeWire; the meters stay still");
            return;
        }
        static const pw_core_events core_events = [] {
            pw_core_events e{};
            e.version = PW_VERSION_CORE_EVENTS;
            e.error   = [](void* self, uint32_t id, int, int, const char* why) {
                if (id != PW_ID_CORE) return;
                auto* r = static_cast<PipeWireLevelReader*>(self);
                if (!std::exchange(r->lost_, true)) ombra::Log::Warn("audio levels: PipeWire is gone (%s)", why ? why : "");
            };
            return e;
        }();
        pw_core_add_listener(core_, &core_listener_, &core_events, this);
        registry_ = pw_core_get_registry(core_, PW_VERSION_REGISTRY, 0);
        static const pw_registry_events registry_events = [] {
            pw_registry_events e{};
            e.version       = PW_VERSION_REGISTRY_EVENTS;
            e.global        = [](void* self, uint32_t id, uint32_t, const char* type, uint32_t, const spa_dict* props) {
                static_cast<PipeWireLevelReader*>(self)->Appeared(id, type, props);
            };
            e.global_remove = [](void* self, uint32_t id) { static_cast<PipeWireLevelReader*>(self)->Gone(id); };
            return e;
        }();
        if (registry_) pw_registry_add_listener(registry_, &registry_listener_, &registry_events, this);
        pw_thread_loop_start(loop_);
    }

    ~PipeWireLevelReader() override {
        if (loop_) pw_thread_loop_stop(loop_);
        taps_.clear();
        clients_.clear();
        if (registry_) pw_proxy_destroy(reinterpret_cast<pw_proxy*>(registry_));
        if (core_) pw_core_disconnect(core_);
        if (context_) pw_context_destroy(context_);
        if (loop_) pw_thread_loop_destroy(loop_);
    }

    // PipeWire restarted while the page is open: the meters stay still until it is opened again.
    void Read(const std::vector<LevelTarget>& targets, std::vector<float>* peaks) override {
        peaks->assign(targets.size(), 0.0f);
        if (!core_) return;
        pw_thread_loop_lock(loop_);
        if (!lost_) {
            std::map<std::string, std::unique_ptr<Tap>> used;
            std::map<std::string, float>                read;  // two targets can share one
            for (size_t i = 0; i < targets.size(); ++i) {
                for (const Source& s : SourcesFor(targets[i])) {
                    const std::string key = (s.sink ? "out:" : "in:") + s.node;
                    if (!used.contains(key)) {
                        auto& tap = taps_[key];
                        if (!tap) tap = std::make_unique<Tap>(core_, s.node, s.sink);
                        read[key] = tap->TakePeak();
                        used[key] = std::move(tap);
                    }
                    (*peaks)[i] = (std::max)((*peaks)[i], read[key]);
                }
            }
            taps_ = std::move(used);  // the rest had their target taken away
        }
        pw_thread_loop_unlock(loop_);
    }

private:
    struct Source {
        std::string node;
        bool        sink = false;
    };
    struct Node {
        std::string media_class, name, serial;
        uint32_t    client = PW_ID_ANY;
    };
    // The program behind a stream is on its client, and only in the details asked for by binding it.
    struct Client {
        explicit Client(pw_client* c) : proxy(c) {
            static const pw_client_events events = [] {
                pw_client_events e{};
                e.version = PW_VERSION_CLIENT_EVENTS;
                e.info    = [](void* self, const pw_client_info* info) {
                    if (info->props) static_cast<Client*>(self)->program = Value(info->props, PW_KEY_APP_PROCESS_BINARY);
                };
                return e;
            }();
            pw_client_add_listener(proxy, &listener, &events, this);
        }
        ~Client() {
            spa_hook_remove(&listener);
            pw_proxy_destroy(reinterpret_cast<pw_proxy*>(proxy));
        }
        Client(const Client&) = delete;
        Client& operator=(const Client&) = delete;

        pw_client*  proxy;
        spa_hook    listener{};
        std::string program;
    };

    void Appeared(uint32_t id, std::string_view type, const spa_dict* props) {
        if (type == PW_TYPE_INTERFACE_Node) {
            Node n{Value(props, PW_KEY_MEDIA_CLASS), Value(props, PW_KEY_NODE_NAME), Value(props, PW_KEY_OBJECT_SERIAL)};
            if (const std::string c = Value(props, PW_KEY_CLIENT_ID); !c.empty()) n.client = static_cast<uint32_t>(std::strtoul(c.c_str(), nullptr, 10));
            nodes_[id] = std::move(n);
        } else if (type == PW_TYPE_INTERFACE_Client) {
            if (void* c = pw_registry_bind(registry_, id, PW_TYPE_INTERFACE_Client, PW_VERSION_CLIENT, 0))
                clients_[id] = std::make_unique<Client>(static_cast<pw_client*>(c));
        }
    }
    void Gone(uint32_t id) {
        nodes_.erase(id);
        clients_.erase(id);
    }

    std::vector<Source> SourcesFor(const LevelTarget& t) const {
        std::vector<Source> out;
        if (!t.app.empty()) {
            for (const auto& [id, n] : nodes_) {
                const auto c = clients_.find(n.client);
                if (n.media_class == "Stream/Output/Audio" && c != clients_.end() && ombra::SameIgnoringCase(c->second->program, t.app))
                    out.push_back({n.serial, false});
            }
            return out;
        }
        // A pinned device that's gone reads the default, as on Windows.
        const bool there = !t.device.empty() && t.device != "default" &&
                           std::any_of(nodes_.begin(), nodes_.end(), [&](const auto& n) { return n.second.name == t.device; });
        out.push_back({there ? t.device : std::string(), !t.input});
        return out;
    }

    // All below belongs to the loop's thread; others take its lock.
    pw_thread_loop*                             loop_     = nullptr;
    pw_context*                                 context_  = nullptr;
    pw_core*                                    core_     = nullptr;
    pw_registry*                                registry_ = nullptr;
    spa_hook                                    core_listener_{}, registry_listener_{};
    bool                                        lost_ = false;
    std::map<uint32_t, Node>                    nodes_;
    std::map<uint32_t, std::unique_ptr<Client>> clients_;
    std::map<std::string, std::unique_ptr<Tap>> taps_;
};

}  // namespace

std::unique_ptr<LevelReader> MakePipeWireLevelReader() { return std::make_unique<PipeWireLevelReader>(); }

}  // namespace ombra_ui
