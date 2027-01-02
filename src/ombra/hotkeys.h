// The engine's global hotkeys: which action has which combo, changed live from Settings. What sees the
// presses is a HotkeyBackend, one per system (hotkeys_win.h).
#pragma once

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace ombra {

// config's hotkeys.backend. What each does on Windows: hotkeys_win.h.
enum class HotkeyPolicy { kAuto, kRegisterHotKey, kLowLevelHook, kPolling };

// "auto|register_hotkey|ll_hook|poll" (config's hotkeys.backend). Unknown -> kAuto, *known = false.
HotkeyPolicy ParseHotkeyPolicy(const std::string& name, bool* known = nullptr);
const char*  HotkeyPolicyName(HotkeyPolicy policy);

struct HotkeyBinding {
    std::string           name;  // for logging, e.g. "hotkeys.save_replay"
    unsigned              mods = 0;  // hotkey_spec.h's kHotkeyAlt | kHotkeyCtrl | ...
    unsigned              vk   = 0;
    std::function<void()> action;  // must return quickly: it runs on the pump thread
};

struct HotkeyRegistration {
    bool        ok = false;
    std::string backend;  // which one ended up live: "register_hotkey" | "ll_hook" | "poll"; empty when not ok
};

// What sees the key presses. Pump thread only, except where noted.
class HotkeyBackend {
public:
    virtual ~HotkeyBackend() = default;

    // Only between UnregisterAll() and the next Register(): bindings keep the way they got.
    virtual void SetPolicy(HotkeyPolicy policy) = 0;
    // `id` must be unique per instance, > 0.
    virtual HotkeyRegistration Register(int id, HotkeyBinding binding) = 0;
    virtual void UnregisterAll() = 0;
    // Any thread. The focused game's name, empty when the focus isn't on a game.
    virtual void SetForegroundGame(const std::wstring& name) = 0;
    // Any thread. Have the pump thread call HotkeyRegistry::ApplyPending() soon.
    virtual void RequestApply() = 0;
    // While on, have it called every second too, so a suspend that lapses is noticed.
    virtual void SetLeaseTimer(bool on) = 0;
};

// One engine action a hotkey triggers.
struct HotkeyActionSpec {
    int                   id = 0;        // > 0, unique; RegisterHotKey's id
    std::string           key;           // config key, "hotkeys.save_replay"
    std::string           default_spec;  // used when the configured spec doesn't parse
    std::function<void()> action;
};

struct HotkeyBindingStatus {
    std::string key;
    std::string spec;     // what's actually bound (the default if the configured one didn't parse)
    bool        ok = false;
    std::string backend;  // "register_hotkey" | "ll_hook" | "poll"; empty when not registered
};

struct HotkeyStatus {
    std::string                      policy;
    bool                             suspended = false;
    std::vector<HotkeyBindingStatus> bindings;  // empty while suspended
};

// Owns the engine's hotkeys for its whole run, so Settings can change them live. Registration only
// ever happens on the pump thread, so other threads only record what they want and have the backend
// wake it; ApplyPending() there reads the latest request. A burst of requests coalesces, and nothing
// heap-allocated rides in a message that could be dropped.
//
// Suspend exists for Settings' capture control: while it listens for a new combo, the live ones
// must neither fire nor be swallowed before the overlay sees them. It is a lease: it lapses
// kSuspendLease after the last RequestSuspend(true) unless renewed, so an overlay that crashes
// mid-capture can't leave Alt+Z dead.
class HotkeyRegistry {
public:
    static constexpr std::chrono::milliseconds kSuspendLease{10000};

    HotkeyRegistry(std::vector<HotkeyActionSpec> actions, std::unique_ptr<HotkeyBackend> backend,
                   HotkeyPolicy initial_policy = HotkeyPolicy::kAuto);
    virtual ~HotkeyRegistry();

    HotkeyRegistry(const HotkeyRegistry&)            = delete;
    HotkeyRegistry& operator=(const HotkeyRegistry&) = delete;

    void SetSuspendLeaseForTest(std::chrono::milliseconds lease) { suspend_lease_ = lease; }

    // Any thread. `specs` maps config key -> spec; missing keys keep their current spec.
    void RequestBindings(HotkeyPolicy policy, const std::map<std::string, std::string>& specs);
    void RequestSuspend(bool suspend);
    HotkeyStatus Status() const;
    void SetForegroundGame(const std::wstring& name) { backend_->SetForegroundGame(name); }

    // Pump thread only.
    void ApplyPending();
    void Shutdown();

protected:
    HotkeyBackend& Backend() { return *backend_; }

private:
    struct Wanted {
        HotkeyPolicy                       policy = HotkeyPolicy::kAuto;
        std::map<std::string, std::string> specs;
        bool operator==(const Wanted&) const = default;
    };

    std::vector<HotkeyActionSpec>  actions_;
    std::unique_ptr<HotkeyBackend> backend_;

    mutable std::mutex request_mutex_;  // guards wanted_, suspend_until_
    Wanted             wanted_;
    std::optional<std::chrono::steady_clock::time_point> suspend_until_;  // none: not suspended
    std::chrono::milliseconds suspend_lease_ = kSuspendLease;

    // Pump thread only.
    bool   applied_once_      = false;
    bool   applied_suspended_ = false;
    Wanted applied_;

    mutable std::mutex status_mutex_;
    HotkeyStatus       status_;
};

}  // namespace ombra
