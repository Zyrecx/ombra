// set_config's hotkey validation (config.cpp) and the engine's live rebind/suspend path
// (HotkeyRegistry, hotkeys.h). Headless, no GPU. The specs themselves: hotkey_spec_tests.cpp; what sees
// the presses on Windows: hotkey_win_tests.cpp.

#include <doctest/doctest.h>

#include "ombra/config.h"
#include "ombra/hotkey_spec.h"
#include "ombra/hotkeys.h"
#include "ombra/json.h"

#include <chrono>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace ombra::test {

namespace {

JsonValue Patch(const char* key, const char* value) {
    JsonValue o = JsonValue::MakeObject();
    o.Set(key, JsonValue::MakeStr(value));
    return o;
}

bool Rejected(const ConfigPatchResult& r, const std::string& key) {
    for (const auto& issue : r.rejected) {
        if (issue.key == key) return true;
    }
    return false;
}

// Takes every binding, as polling does, and remembers what it was asked.
struct FakeBackend : HotkeyBackend {
    std::map<int, HotkeyBinding> bound;
    HotkeyPolicy policy = HotkeyPolicy::kAuto;
    int  refuse = 0;  // the id that can't be registered
    int  apply_requests = 0;
    bool lease_timer = false;

    void SetPolicy(HotkeyPolicy p) override {
        CHECK(bound.empty());
        policy = p;
    }
    HotkeyRegistration Register(int id, HotkeyBinding binding) override {
        if (id == refuse) return {};
        CHECK(bound.emplace(id, std::move(binding)).second);
        return {true, HotkeyPolicyName(policy)};
    }
    void UnregisterAll() override { bound.clear(); }
    void SetForegroundGame(const std::wstring&) override {}
    void RequestApply() override { ++apply_requests; }
    void SetLeaseTimer(bool on) override { lease_timer = on; }
};

struct FakeHotkeys {
    FakeBackend*   backend;  // the registry owns it
    HotkeyRegistry reg;
    explicit FakeHotkeys(std::vector<HotkeyActionSpec> actions) : FakeHotkeys(std::move(actions), new FakeBackend) {}

private:
    FakeHotkeys(std::vector<HotkeyActionSpec> actions, FakeBackend* b)
        : backend(b), reg(std::move(actions), std::unique_ptr<HotkeyBackend>(b), HotkeyPolicy::kPolling) {}
};

}  // namespace

TEST_CASE("config: a hotkey patch is canonicalised, and a bad or duplicate one is refused") {
    Config cfg;
    REQUIRE(cfg.hotkeys_save_replay == "Alt+F10");

    // Record's default is Alt+F9: an invalid Record goes back to it, so Save can't keep it too.
    {
        Config clash;
        const std::string record = clash.hotkeys_toggle_record, save = clash.hotkeys_save_replay;
        REQUIRE(record == "Alt+F9");
        JsonValue patch = JsonValue::MakeObject();
        patch.Set("hotkeys.save_replay", JsonValue::MakeStr(record));
        patch.Set("hotkeys.toggle_record", JsonValue::MakeStr("invalid"));
        ApplyConfigPatch(clash, patch);
        CHECK(clash.hotkeys_toggle_record == record);
        CHECK(clash.hotkeys_save_replay == save);
    }

    auto r = ApplyConfigPatch(cfg, Patch("hotkeys.save_replay", "ctrl+shift+s"));
    CHECK_FALSE(Rejected(r, "hotkeys.save_replay"));
    CHECK(cfg.hotkeys_save_replay == "Ctrl+Shift+S");

    r = ApplyConfigPatch(cfg, Patch("hotkeys.save_replay", "S"));
    CHECK(Rejected(r, "hotkeys.save_replay"));
    CHECK(cfg.hotkeys_save_replay == "Ctrl+Shift+S");

    // Same combo as the screenshot hotkey, spelled differently.
    r = ApplyConfigPatch(cfg, Patch("hotkeys.save_replay", "alt+f1"));
    CHECK(Rejected(r, "hotkeys.save_replay"));
    CHECK(cfg.hotkeys_save_replay == "Ctrl+Shift+S");

    // A swap in one patch is fine: the result has no duplicate.
    JsonValue swap = JsonValue::MakeObject();
    swap.Set("hotkeys.screenshot", JsonValue::MakeStr("Alt+F9"));
    swap.Set("hotkeys.toggle_record", JsonValue::MakeStr("Alt+F1"));
    r = ApplyConfigPatch(cfg, swap);
    CHECK(r.rejected.empty());
    CHECK(cfg.hotkeys_screenshot == "Alt+F9");
    CHECK(cfg.hotkeys_toggle_record == "Alt+F1");

    // The buffer toggle has no shortcut by default; one can be set and taken away again.
    CHECK(cfg.hotkeys_toggle_buffer.empty());
    r = ApplyConfigPatch(cfg, Patch("hotkeys.toggle_buffer", "alt+f8"));
    CHECK_FALSE(Rejected(r, "hotkeys.toggle_buffer"));
    CHECK(cfg.hotkeys_toggle_buffer == "Alt+F8");
    r = ApplyConfigPatch(cfg, Patch("hotkeys.save_replay", "Alt+F8"));
    CHECK(Rejected(r, "hotkeys.save_replay"));  // the toggle has it now
    r = ApplyConfigPatch(cfg, Patch("hotkeys.toggle_buffer", ""));
    CHECK_FALSE(Rejected(r, "hotkeys.toggle_buffer"));
    CHECK(cfg.hotkeys_toggle_buffer.empty());
    // Record has one by default and can still have none.
    r = ApplyConfigPatch(cfg, Patch("hotkeys.toggle_record", ""));
    CHECK_FALSE(Rejected(r, "hotkeys.toggle_record"));
    CHECK(cfg.hotkeys_toggle_record.empty());
    // One with a default too, and none clashes with none.
    r = ApplyConfigPatch(cfg, Patch("hotkeys.overlay", ""));
    CHECK_FALSE(Rejected(r, "hotkeys.overlay"));
    CHECK(cfg.hotkeys_overlay.empty());
    r = ApplyConfigPatch(cfg, Patch("hotkeys.save_replay", ""));
    CHECK_FALSE(Rejected(r, "hotkeys.save_replay"));
    CHECK(cfg.hotkeys_save_replay.empty());
}

TEST_CASE("migration: a config from before Record's default keeps its keys; a current one is untouched") {
    // Written in full by an older version: the toggle on Alt+F9, no Record key at all.
    JsonValue old_root = ParseJson(R"({"hotkeys": {"save_replay": "Alt+F10", "toggle_buffer": "Alt+F9"}})");
    CHECK(MigrateLegacyConfig(old_root));
    Config old_cfg;
    CHECK(ApplyConfigPatch(old_cfg, old_root).rejected.empty());
    CHECK(old_cfg.hotkeys_toggle_buffer == "Alt+F9");
    CHECK(old_cfg.hotkeys_toggle_record.empty());

    // A partial file (hand-edited) from then had the toggle on its default, Alt+F9: it keeps that.
    JsonValue sparse_root = ParseJson(R"({"buffer": {"seconds": 60}})");
    CHECK(MigrateLegacyConfig(sparse_root));
    Config sparse_cfg;
    CHECK(ApplyConfigPatch(sparse_cfg, sparse_root).rejected.empty());
    CHECK(sparse_cfg.hotkeys_toggle_buffer == "Alt+F9");
    CHECK(sparse_cfg.hotkeys_toggle_record.empty());

    // A file that has the Record key (written since it existed), even empty, stays as it is.
    JsonValue cur_root = ParseJson(R"({"config_version": 2, "hotkeys": {"toggle_buffer": "Alt+F9", "toggle_record": ""}})");
    CHECK_FALSE(MigrateLegacyConfig(cur_root));
    Config cur_cfg;
    CHECK(ApplyConfigPatch(cur_cfg, cur_root).rejected.empty());
    CHECK(cur_cfg.hotkeys_toggle_buffer == "Alt+F9");
    CHECK(cur_cfg.hotkeys_toggle_record.empty());

    // A new install writes the new defaults: Record on Alt+F9, the toggle unbound.
    const Config fresh;
    CHECK(fresh.hotkeys_toggle_record == "Alt+F9");
    CHECK(fresh.hotkeys_toggle_buffer.empty());
}

TEST_CASE("migration: the old poll default becomes auto once; a later choice of poll stays") {
    JsonValue old_root = ParseJson(R"({"hotkeys": {"backend": "poll", "toggle_record": ""}})");
    CHECK(MigrateLegacyConfig(old_root));
    Config old_cfg;
    CHECK(ApplyConfigPatch(old_cfg, old_root).rejected.empty());  // config_version is no unknown key
    CHECK(old_cfg.hotkeys_backend == "auto");

    // A migrated (or new) file, with the user picking poll afterwards: left alone.
    JsonValue chosen_root =
        ParseJson(R"({"config_version": 2, "hotkeys": {"backend": "poll", "toggle_record": ""}})");
    CHECK_FALSE(MigrateLegacyConfig(chosen_root));
    Config chosen_cfg;
    CHECK(ApplyConfigPatch(chosen_cfg, chosen_root).rejected.empty());
    CHECK(chosen_cfg.hotkeys_backend == "poll");

    // A hand-broken version counts as current: repaired, the user's poll kept.
    JsonValue broken_root =
        ParseJson(R"({"config_version": "1", "hotkeys": {"backend": "poll", "toggle_record": ""}})");
    CHECK(MigrateLegacyConfig(broken_root));
    Config broken_cfg;
    CHECK(ApplyConfigPatch(broken_cfg, broken_root).rejected.empty());
    CHECK(broken_cfg.hotkeys_backend == "poll");

    // An old file on another method keeps it.
    JsonValue ll_root = ParseJson(R"({"hotkeys": {"backend": "ll_hook", "toggle_record": ""}})");
    CHECK(MigrateLegacyConfig(ll_root));
    Config ll_cfg;
    CHECK(ApplyConfigPatch(ll_cfg, ll_root).rejected.empty());
    CHECK(ll_cfg.hotkeys_backend == "ll_hook");
}

TEST_CASE("migration: the old p4 default becomes auto once; a later choice of p4 stays") {
    JsonValue old_root = ParseJson(R"({"config_version": 1, "encode": {"preset": "p4"}, "hotkeys": {"toggle_record": ""}})");
    CHECK(MigrateLegacyConfig(old_root));
    Config old_cfg;
    CHECK(ApplyConfigPatch(old_cfg, old_root).rejected.empty());
    CHECK(old_cfg.encode_preset == "auto");

    JsonValue chosen_root = ParseJson(R"({"config_version": 2, "encode": {"preset": "p4"}, "hotkeys": {"toggle_record": ""}})");
    CHECK_FALSE(MigrateLegacyConfig(chosen_root));
    Config chosen_cfg;
    CHECK(ApplyConfigPatch(chosen_cfg, chosen_root).rejected.empty());
    CHECK(chosen_cfg.encode_preset == "p4");

    JsonValue other_root = ParseJson(R"({"config_version": 1, "encode": {"preset": "p2"}, "hotkeys": {"toggle_record": ""}})");
    CHECK(MigrateLegacyConfig(other_root));
    Config other_cfg;
    CHECK(ApplyConfigPatch(other_cfg, other_root).rejected.empty());
    CHECK(other_cfg.encode_preset == "p2");

    CHECK(Config{}.encode_preset == "auto");
}

TEST_CASE("hotkey registry: an action with no shortcut is neither bound nor reported") {
    FakeHotkeys hotkeys({{1, "hotkeys.save_replay", "Ctrl+Alt+Shift+F20", [] {}},
                         {5, "hotkeys.toggle_record", "", [] {}}});
    HotkeyRegistry& reg = hotkeys.reg;
    reg.ApplyPending();
    REQUIRE(reg.Status().bindings.size() == 1);
    CHECK(reg.Status().bindings[0].key == "hotkeys.save_replay");

    reg.RequestBindings(HotkeyPolicy::kPolling, {{"hotkeys.toggle_record", "ctrl+alt+shift+f19"}});
    reg.ApplyPending();
    REQUIRE(reg.Status().bindings.size() == 2);
    CHECK(reg.Status().bindings[1].spec == "Ctrl+Alt+Shift+F19");
    CHECK(reg.Status().bindings[1].ok);

    // Unparseable, with no default to fall back on: no shortcut, not a guess.
    reg.RequestBindings(HotkeyPolicy::kPolling, {{"hotkeys.toggle_record", "garbage"}});
    reg.ApplyPending();
    CHECK(reg.Status().bindings.size() == 1);
    reg.RequestBindings(HotkeyPolicy::kPolling, {{"hotkeys.toggle_record", "ctrl+alt+shift+f19"}});
    reg.ApplyPending();
    reg.RequestBindings(HotkeyPolicy::kPolling, {{"hotkeys.toggle_record", ""}});
    reg.ApplyPending();
    CHECK(reg.Status().bindings.size() == 1);

    // Empty for an action with a default: none either. Unparseable: its default.
    reg.RequestBindings(HotkeyPolicy::kPolling, {{"hotkeys.save_replay", ""}});
    reg.ApplyPending();
    CHECK(reg.Status().bindings.empty());
    reg.RequestBindings(HotkeyPolicy::kPolling, {{"hotkeys.save_replay", "garbage"}});
    reg.ApplyPending();
    REQUIRE(reg.Status().bindings.size() == 1);
    CHECK(reg.Status().bindings[0].spec == "Ctrl+Alt+Shift+F20");
}

namespace {

std::vector<HotkeyActionSpec> NoopActions() {
    return {
        {1, "hotkeys.save_replay", "Ctrl+Alt+Shift+F20", [] {}},
        {2, "hotkeys.screenshot", "Ctrl+Alt+Shift+F21", [] {}},
        {3, "hotkeys.toggle_buffer", "Ctrl+Alt+Shift+F22", [] {}},
        {4, "hotkeys.overlay", "Ctrl+Alt+Shift+F23", [] {}},
    };
}

const HotkeyBindingStatus* Find(const HotkeyStatus& s, const std::string& key) {
    for (const auto& b : s.bindings) {
        if (b.key == key) return &b;
    }
    return nullptr;
}

}  // namespace

TEST_CASE("hotkey registry: live rebind, suspend and resume") {
    FakeHotkeys     hotkeys(NoopActions());
    HotkeyRegistry& reg = hotkeys.reg;
    reg.ApplyPending();
    HotkeyStatus s = reg.Status();
    CHECK(s.policy == "poll");
    CHECK_FALSE(s.suspended);
    REQUIRE(s.bindings.size() == 4);
    for (const auto& b : s.bindings) {
        CHECK(b.ok);
        CHECK(b.backend == "poll");
    }

    reg.RequestBindings(HotkeyPolicy::kPolling, {{"hotkeys.save_replay", "ctrl+alt+shift+f19"}});
    reg.ApplyPending();
    s = reg.Status();
    REQUIRE(Find(s, "hotkeys.save_replay"));
    CHECK(Find(s, "hotkeys.save_replay")->spec == "Ctrl+Alt+Shift+F19");
    CHECK(hotkeys.backend->bound.at(1).vk == key_code::kF1 + 18);
    CHECK(hotkeys.backend->bound.at(1).mods == (kHotkeyCtrl | kHotkeyAlt | kHotkeyShift));
    CHECK(hotkeys.backend->apply_requests == 1);
    CHECK(Find(s, "hotkeys.overlay")->spec == "Ctrl+Alt+Shift+F23");

    // Unparseable falls back to that action's default instead of leaving it unbound.
    reg.RequestBindings(HotkeyPolicy::kPolling, {{"hotkeys.overlay", "garbage"}});
    reg.ApplyPending();
    CHECK(Find(reg.Status(), "hotkeys.overlay")->spec == "Ctrl+Alt+Shift+F23");
    CHECK(Find(reg.Status(), "hotkeys.overlay")->ok);

    reg.RequestSuspend(true);
    reg.ApplyPending();
    s = reg.Status();
    CHECK(s.suspended);
    CHECK(s.bindings.empty());
    CHECK(hotkeys.backend->bound.empty());
    CHECK(hotkeys.backend->lease_timer);

    // A rebind while suspended waits for the resume.
    reg.RequestBindings(HotkeyPolicy::kPolling, {{"hotkeys.screenshot", "Ctrl+Alt+Shift+F18"}});
    reg.ApplyPending();
    CHECK(reg.Status().suspended);

    reg.RequestSuspend(false);
    reg.ApplyPending();
    s = reg.Status();
    CHECK_FALSE(s.suspended);
    CHECK_FALSE(hotkeys.backend->lease_timer);
    REQUIRE(s.bindings.size() == 4);
    CHECK(Find(s, "hotkeys.screenshot")->spec == "Ctrl+Alt+Shift+F18");
    CHECK(Find(s, "hotkeys.save_replay")->spec == "Ctrl+Alt+Shift+F19");
}

TEST_CASE("hotkey registry: an unknown method falls back to the default, auto") {
    bool known = true;
    CHECK(ParseHotkeyPolicy("nonsense", &known) == HotkeyPolicy::kAuto);
    CHECK_FALSE(known);
    CHECK(ParseHotkeyPolicy(Config{}.hotkeys_backend, &known) == HotkeyPolicy::kAuto);
    CHECK(known);
    CHECK(ParseHotkeyPolicy("poll", &known) == HotkeyPolicy::kPolling);
    CHECK(known);
}

TEST_CASE("hotkey registry: a combo that can't be registered is reported, the others stay") {
    FakeHotkeys hotkeys(NoopActions());
    hotkeys.backend->refuse = 2;
    hotkeys.reg.ApplyPending();
    const HotkeyStatus s = hotkeys.reg.Status();
    REQUIRE(s.bindings.size() == 4);
    CHECK_FALSE(Find(s, "hotkeys.screenshot")->ok);
    CHECK(Find(s, "hotkeys.screenshot")->backend.empty());
    CHECK(Find(s, "hotkeys.overlay")->ok);
}

TEST_CASE("hotkey registry: a suspend lapses on its own") {
    FakeHotkeys     hotkeys(NoopActions());
    HotkeyRegistry& reg = hotkeys.reg;
    reg.SetSuspendLeaseForTest(std::chrono::milliseconds(50));
    reg.RequestSuspend(true);
    reg.ApplyPending();
    CHECK(reg.Status().suspended);
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    reg.ApplyPending();  // the engine's 1 s lease timer does this
    CHECK_FALSE(reg.Status().suspended);
    CHECK(reg.Status().bindings.size() == 4);
}

}  // namespace ombra::test
