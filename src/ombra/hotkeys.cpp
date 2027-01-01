#include "ombra/hotkeys.h"

#include "ombra/hotkey_spec.h"
#include "ombra/log.h"

#include <utility>

namespace ombra {

HotkeyPolicy ParseHotkeyPolicy(const std::string& name, bool* known) {
    if (known) *known = true;
    if (name == "register_hotkey") return HotkeyPolicy::kRegisterHotKey;
    if (name == "ll_hook")         return HotkeyPolicy::kLowLevelHook;
    if (name == "poll")            return HotkeyPolicy::kPolling;
    if (name == "auto")            return HotkeyPolicy::kAuto;
    if (known) *known = false;
    return HotkeyPolicy::kAuto;
}

const char* HotkeyPolicyName(HotkeyPolicy policy) {
    switch (policy) {
        case HotkeyPolicy::kAuto:           return "auto";
        case HotkeyPolicy::kRegisterHotKey: return "register_hotkey";
        case HotkeyPolicy::kLowLevelHook:   return "ll_hook";
        case HotkeyPolicy::kPolling:        return "poll";
    }
    return "auto";
}

HotkeyRegistry::HotkeyRegistry(std::vector<HotkeyActionSpec> actions, std::unique_ptr<HotkeyBackend> backend,
                               HotkeyPolicy initial_policy)
    : actions_(std::move(actions)), backend_(std::move(backend)) {
    wanted_.policy = initial_policy;
    for (const auto& a : actions_) wanted_.specs[a.key] = a.default_spec;
}

HotkeyRegistry::~HotkeyRegistry() { Shutdown(); }

void HotkeyRegistry::RequestBindings(HotkeyPolicy policy, const std::map<std::string, std::string>& specs) {
    {
        std::lock_guard<std::mutex> lock(request_mutex_);
        wanted_.policy = policy;
        for (const auto& [key, spec] : specs) {
            if (wanted_.specs.count(key)) wanted_.specs[key] = spec;
        }
    }
    backend_->RequestApply();
}

void HotkeyRegistry::RequestSuspend(bool suspend) {
    {
        std::lock_guard<std::mutex> lock(request_mutex_);
        suspend_until_.reset();
        if (suspend) suspend_until_ = std::chrono::steady_clock::now() + suspend_lease_;
    }
    backend_->RequestApply();
}

HotkeyStatus HotkeyRegistry::Status() const {
    std::lock_guard<std::mutex> lock(status_mutex_);
    return status_;
}

void HotkeyRegistry::ApplyPending() {
    Wanted wanted;
    bool   suspended = false;
    {
        std::lock_guard<std::mutex> lock(request_mutex_);
        wanted    = wanted_;
        suspended = suspend_until_ && std::chrono::steady_clock::now() < *suspend_until_;
        if (!suspended) suspend_until_.reset();
    }
    // While suspended, a timer re-checks the lease; nothing else would wake the pump.
    backend_->SetLeaseTimer(suspended);
    if (applied_once_ && wanted == applied_ && suspended == applied_suspended_) return;

    // A full re-register even when one spec changed: unregistering everything first means a swap
    // (save <-> screenshot) never collides with itself halfway through.
    backend_->UnregisterAll();
    backend_->SetPolicy(wanted.policy);
    HotkeyStatus status;
    status.policy    = HotkeyPolicyName(wanted.policy);
    status.suspended = suspended;
    if (suspended) {
        Log::Info("hotkeys: suspended while Settings records a new combo");
    } else {
        for (const auto& a : actions_) {
            const std::string& configured = wanted.specs[a.key];
            if (configured.empty()) continue;  // no shortcut: nothing to bind or report
            HotkeyCombo combo;
            std::string spec = configured;
            if (!ParseHotkeySpec(configured, combo)) {
                if (a.default_spec.empty()) {
                    Log::Warn("config %s: could not parse \"%s\" — left without a shortcut", a.key.c_str(), configured.c_str());
                    continue;
                }
                Log::Warn("config %s: could not parse \"%s\" — falling back to %s", a.key.c_str(),
                          configured.c_str(), a.default_spec.c_str());
                spec = a.default_spec;
                ParseHotkeySpec(spec, combo);
            }
            const auto reg = backend_->Register(a.id, HotkeyBinding{a.key, combo.mods, combo.vk, a.action});
            HotkeyBindingStatus bs;
            bs.key  = a.key;
            bs.spec = FormatHotkeySpec(combo);
            bs.ok   = reg.ok;
            if (reg.ok) bs.backend = reg.backend;
            else Log::Error("hotkey %s (%s) is not registered under any backend", a.key.c_str(), spec.c_str());
            status.bindings.push_back(std::move(bs));
        }
        if (applied_suspended_) Log::Info("hotkeys: resumed");
    }
    applied_once_      = true;
    applied_           = std::move(wanted);
    applied_suspended_ = suspended;
    std::lock_guard<std::mutex> lock(status_mutex_);
    status_ = std::move(status);
}

void HotkeyRegistry::Shutdown() {
    backend_->UnregisterAll();
    backend_->SetLeaseTimer(false);
}

}  // namespace ombra
