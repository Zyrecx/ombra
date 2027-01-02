// Headless UI tests: SettingsScreen/HomeScreen against a FakeScreenHost + FakePipeClient that serve
// canned JSON instead of a real ombra.exe over a real pipe. Layout()/InitSchema()/RebuildGroupRows
// take no ID2D1DeviceContext, so this runs with no window, no GPU, no engine.

//
// What's NOT covered here: anything a widget only computes inside Draw() (ModalDialog's button
// rects, ...) -- those stay zero until a real dc
// runs, so asserting on them here would pass or fail vacuously. See widget.h's own comments on each.

#include <doctest/doctest.h>

#include <cmath>

#include "ombra-ui/hud_screen.h"
#include "ombra-ui/clips_screen.h"
#include "ombra-ui/desktop.h"
#include "ombra-ui/marker_icon.h"
#include "ombra-ui/overlay_host.h"
#include "ombra-ui/panel_window.h"
#include "ombra-ui/screens.h"
#include "ombra-ui/setup_screen.h"
#include "ombra-ui/popup_window.h"
#include "ombra-ui/toast_window.h"
#include "ombra-ui/pipe_client.h"
#include "ombra-ui/ui/canvas_d2d.h"
#include "ombra-ui/ui/attached_panel.h"
#include "ombra-ui/ui/containers.h"
#include "ombra-ui/ui/disk_location.h"
#include "ombra-ui/ui/flex.h"
#include "ombra-ui/ui/notes_sheet.h"
#include "ombra-ui/ui/panel_view.h"
#include "ombra-ui/ui/theme.h"
#include "support/h264_fixture.h"
#include "support/test_env.h"
#include "ombra/clip_file.h"
#include "ombra/clip_ops.h"
#include "ombra/config.h"
#include "ombra/displays_down.h"
#include "ombra/mux.h"
#include "ombra/json.h"
#include "ombra/paths.h"
#include "ombra/screenshot.h"
#include "ombra/sent_records.h"
#include "ombra/toast_events.h"
#include "ombra/util.h"

#include <d2d1_1.h>
#include <d2d1_3.h>
#include <d2d1svg.h>
#include <shlwapi.h>

#include "ombra/brand_mark.h"
#include <d3d11.h>
#include <dwrite_3.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <cstdio>
#include <deque>
#include <map>
#include <typeinfo>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace ombra_ui::test {

namespace {

using ombra::JsonValue;

// The modifiers every key handler here sees (MOD_*), never the real keyboard's: SetKeyboardState
// doesn't hold, a key pressed in another app while the tests run overwrites it.
UINT g_test_mods = 0;
[[maybe_unused]] const bool g_test_mods_set = (SetHeldModsSourceForTest([] { return g_test_mods; }), true);
void HoldShift(bool on) { g_test_mods = on ? MOD_SHIFT : 0; }

// Overrides PipeClient::Request (made virtual for exactly this) to serve fixed responses per
// request "type" instead of touching a real pipe, and counts calls per type so tests can assert
// on request volume -- the "no pipe calls on the UI thread" half of the item, read as a
// census rather than a blanket zero (RebuildGroupRows does make a handful of synchronous pipe
// calls today; that is a separate navigation stall, not
// something to paper over here).
class FakePipeClient : public PipeClient {
public:
    std::map<std::string, int> counts;
    JsonValue last_set_config;
    bool        set_config_ok = true;
    bool        set_config_no_answer = false;
    std::string set_config_error;
    std::map<std::string, JsonValue> canned;  // a test's own answer for a type, before the ones below
    std::map<std::string, JsonValue> last;    // the latest request of each type

    std::optional<JsonValue> Request(JsonValue req, DWORD /*timeout_ms*/) override {
        const auto* type_v = req.Find("type");
        const std::string type = (type_v && type_v->type == JsonValue::Type::String) ? type_v->str : "";
        ++counts[type];
        last[type] = req;
        if (const auto it = canned.find(type); it != canned.end()) return it->second;

        if (type == "preview_config") {
            JsonValue resp = JsonValue::MakeObject();
            resp.Set("ring_bytes", JsonValue::MakeNum(60.0 * 1024 * 1024));
            resp.Set("mb_per_minute", JsonValue::MakeNum(60.0));
            resp.Set("bitrate_kbps", JsonValue::MakeNum(25000.0));
            return resp;
        }
        if (type == "get_status") {
            JsonValue resp = JsonValue::MakeObject();
            resp.Set("armed", JsonValue::MakeBool(false));
            return resp;
        }
        if (type == "list_monitors") {
            JsonValue mon = JsonValue::MakeObject();
            mon.Set("device", JsonValue::MakeStr("\\\\.\\DISPLAY1"));
            mon.Set("label", JsonValue::MakeStr("Built-in Display"));
            mon.Set("width", JsonValue::MakeNum(1920));
            mon.Set("height", JsonValue::MakeNum(1080));
            mon.Set("primary", JsonValue::MakeBool(true));
            JsonValue arr = JsonValue::MakeArray();
            arr.arr.push_back(std::move(mon));
            JsonValue resp = JsonValue::MakeObject();
            resp.Set("monitors", std::move(arr));
            return resp;
        }
        if (type == "capture_monitor_thumbnail") {
            // ok:false -- BuildMonitorRows treats a miss here as "no thumbnail yet," not a
            // failure, so this exercises that path without needing a real PNG fixture.
            JsonValue resp = JsonValue::MakeObject();
            resp.Set("ok", JsonValue::MakeBool(false));
            return resp;
        }
        if (type == "list_processes") {
            JsonValue proc = JsonValue::MakeObject();
            proc.Set("name", JsonValue::MakeStr("game.exe"));
            proc.Set("display_name", JsonValue::MakeStr("Some Game"));
            JsonValue arr = JsonValue::MakeArray();
            arr.arr.push_back(std::move(proc));
            JsonValue resp = JsonValue::MakeObject();
            resp.Set("processes", std::move(arr));
            return resp;
        }
        if (type == "list_audio_sessions") {
            JsonValue sess = JsonValue::MakeObject();
            sess.Set("name", JsonValue::MakeStr("discord.exe"));
            sess.Set("display_name", JsonValue::MakeStr("Discord"));
            JsonValue arr = JsonValue::MakeArray();
            arr.arr.push_back(std::move(sess));
            JsonValue resp = JsonValue::MakeObject();
            resp.Set("sessions", std::move(arr));
            return resp;
        }
        if (type == "set_config") {
            last_set_config = req;
            if (set_config_no_answer) return std::nullopt;
            JsonValue resp = JsonValue::MakeObject();
            resp.Set("ok", JsonValue::MakeBool(set_config_ok));
            if (!set_config_error.empty()) resp.Set("error", JsonValue::MakeStr(set_config_error));
            return resp;
        }
        return std::nullopt;
    }
};

// Shared fake host for the UI tests. Its async list calls resolve *synchronously with an empty
// reply* by design, and that is load-bearing: other cases in this file depend on the empty
// result (a non-empty one makes row builders call back into RebuildGroupRows, which made
// unrelated cases hang when this was tried). Need real data? Subclass it for that one test,
// the way ReentrantFakeScreenHost below does -- don't change the defaults here.
class FakeScreenHost : public ScreenHost {
public:
    FakePipeClient pipe;
    Theme          theme;
    int            repaint_count = 0;
    int            modal_count = 0;  // how many times ShowModal was invoked -- lets a test pin "one
                                      // confirm for a whole batch," not just that it eventually fires

    std::unique_ptr<ModalDialog> sheet;  // the last ShowSheet, left for the test to drive
    void ShowSheet(std::unique_ptr<ModalDialog> s) override { sheet = std::move(s); }

    std::vector<bool> hotkey_suspends;  // every SetHotkeysSuspended call, in order
    void SetHotkeysSuspended(bool suspended) override { hotkey_suspends.push_back(suspended); }

    void RequestRepaint() override { ++repaint_count; }
    void SwitchScreen(ActiveScreen) override {}
    ModalButtons   last_modal_buttons;
    std::wstring   last_modal_note;
    std::function<void()> while_modal_open;  // what happens before the answer
    void ShowModal(const std::wstring&, const std::wstring&, bool, std::function<void()> on_confirm,
                   std::function<void()>, ModalButtons buttons, const std::wstring& note) override {
        ++modal_count;
        last_modal_note = note;
        if (while_modal_open) while_modal_open();
        last_modal_buttons = std::move(buttons);
        // Tests never need to decline a confirm-gated path -- auto-confirming keeps
        // StageAudioGainForTest-style tests simple.
        if (on_confirm) on_confirm();
    }
    // The last menu asked for; a test picks from it with `pick` and closes it with `close`.
    std::vector<std::wstring> dropdown_options;
    int dropdown_selected = -1;
    std::function<void(int)> dropdown_pick;
    std::function<void()> dropdown_close;
    void ShowDropdown(const Rect&, const std::vector<std::wstring>& options, int selected,
                      std::function<void(int)> on_select, std::function<void()> on_close) override {
        dropdown_options = options;
        dropdown_selected = selected;
        dropdown_pick = std::move(on_select);
        dropdown_close = std::move(on_close);
    }
    // The last action menu asked for; a test picks with `menu_pick(row, child)`.
    std::vector<MenuItem> menu_items;
    Rect menu_anchor{};
    std::function<void(int, int)> menu_pick;
    int menu_count = 0;
    void ShowMenu(const Rect& anchor, std::vector<MenuItem> items, std::function<void(int, int)> on_select,
                  std::function<void()>, bool) override {
        ++menu_count;
        menu_anchor = anchor;
        menu_items = std::move(items);
        menu_pick = std::move(on_select);
    }
    // The last popup asked for, kept open until a test drives it and drops it once it Closed().
    std::unique_ptr<Popup> popup;
    Rect popup_anchor{};
    void ShowPopup(std::unique_ptr<Popup> p, const Rect& anchor) override {
        popup_anchor = anchor;
        if (p) p->Place(anchor, Rect{0, 0, 1920, 1080}, theme, 1.0f);
        popup = std::move(p);
    }
    void RequestWindowListAsync(std::function<void(std::vector<WindowEntry>)> on_result) override {
        if (on_result) on_result({});
    }
    void RequestMonitorListAsync(std::function<void(std::vector<MonitorEntry>)> on_result) override {
        if (on_result) on_result({});
    }
    void RequestMonitorThumbnailsAsync(
        std::vector<std::string> devices,
        std::function<void(std::string, bool, UINT, UINT, std::vector<uint8_t>)> on_result) override {
        for (auto& device : devices) {
            if (on_result) on_result(std::move(device), false, 0, 0, {});
        }
    }
    void RequestWindowThumbnailsAsync(
        std::vector<uint64_t> hwnds,
        std::function<void(uint64_t, bool, UINT, UINT, std::vector<uint8_t>)> on_result) override {
        for (uint64_t h : hwnds) {
            if (on_result) on_result(h, false, 0, 0, {});
        }
    }
    // Same "resolve synchronously" contract as RequestWindowListAsync/RequestMonitorListAsync above
    // -- SettingsScreen's re-entrancy guards (process_list_pending_/audio_sessions_pending_,
    // screens.h) exist specifically so this doesn't recurse into RebuildGroupRows unboundedly.
    void RequestProcessListAsync(std::function<void(std::vector<ProcessEntry>)> on_result) override {
        if (on_result) on_result({});
    }
    void RequestAudioSessionListAsync(
        std::function<void(std::vector<AudioSessionEntry>)> on_result) override {
        if (on_result) on_result({});
    }
    void RequestAudioDeviceListAsync(
        std::function<void(std::vector<AudioDeviceEntry>)> on_result) override {
        if (on_result) on_result({});
    }
    // Recorded, and answered only when a test flushes `pending_file_icons`: answering from inside
    // the page build would rebuild the page in the middle of building it.
    std::vector<std::vector<std::wstring>> file_icon_requests;
    std::vector<std::function<void()>>     pending_file_icons;
    void RequestFileIconsAsync(std::vector<std::wstring> paths, UINT px,
                               std::function<void(std::vector<FileIcon>)> on_result) override {
        file_icon_requests.push_back(paths);
        pending_file_icons.push_back([paths = std::move(paths), px, on_result = std::move(on_result)]() {
            std::vector<FileIcon> icons;
            for (const auto& p : paths) icons.push_back(LoadFileIcon(p, px));
            if (on_result) on_result(std::move(icons));
        });
    }
    // Resolves synchronously through the same FakePipeClient every other request in this fake goes
    // through, same "resolve synchronously" contract as the other Async methods above -- real
    // set_config/preview_config/get_status parsing, just not off a real worker thread. Unless
    // `defer_set_config_replies` is set (below): a synchronously-resolving fake can otherwise never
    // have two set_config calls to the same key genuinely overlap, which is exactly the case
    // set_config_seq_by_key_/audio_sources_generation_ (screens.h) exist to guard -- deferring lets
    // a test call two requests, then flush their replies in whichever order it wants to simulate the
    // real out-of-order-arrival hazard async introduces.
    bool                          defer_set_config_replies = false;
    std::vector<std::function<void()>> pending_set_config_replies;
    std::string defer_type;  // requests of this type wait in `deferred` for the test to run them
    std::vector<std::function<void()>> deferred;
    void RequestAsync(JsonValue req, uint32_t timeout_ms,
                      std::function<void(std::optional<JsonValue>)> on_result) override {
        const JsonValue* type = req.Find("type");
        const bool is_set_config = type && type->str == "set_config";
        auto run = [this, req, timeout_ms, on_result]() {
            auto resp = pipe.Request(req, timeout_ms);
            if (on_result) on_result(resp);
        };
        if (type && !defer_type.empty() && type->str == defer_type) {
            deferred.push_back(std::move(run));
        } else if (defer_set_config_replies && is_set_config) {
            pending_set_config_replies.push_back(std::move(run));
        } else {
            run();
        }
    }
    void RequestPreviewAsync(
        const JsonValue& config,
        std::function<void(std::optional<JsonValue>, std::optional<JsonValue>)> on_result) override {
        JsonValue req = JsonValue::MakeObject();
        req.Set("type", JsonValue::MakeStr("preview_config"));
        req.Set("config", config);
        auto preview_resp = pipe.Request(req, 3000);
        JsonValue status_req = JsonValue::MakeObject();
        status_req.Set("type", JsonValue::MakeStr("get_status"));
        auto status_resp = pipe.Request(status_req, 1500);
        if (on_result) on_result(preview_resp, status_resp);
    }
    void CloseOverlay() override {}
    PipeClient& GetPipeClient() override { return pipe; }
    Theme& GetTheme() override { return theme; }
};

// Real schema/default-config JSON -- same ombra::AllSettings()-backed payload the real UI gets
// over get_schema/get_config, not a fabricated subset that could drift from the real schema shape.
std::vector<FieldSpec> RealSpecs() {
    return ParseSchema(ombra::SerializeSettingsSchema());
}

JsonValue DefaultConfigJson() {
    ombra::Config cfg{};
    return ombra::SerializeConfigFlat(cfg);
}


}  // namespace

TEST_CASE("ui: a scrollbar's thumb drags, its track pages, and both stop at the ends") {
    using namespace ombra_ui;
    // A 100 px track over 400 px of content: a 25 px thumb with 75 px of travel for 300 px of scroll.
    ScrollBar bar;
    bar.Place(10, 0, 100, 400, 20, 5);
    float y = 0;
    CHECK_FALSE(bar.Press(Point{30, 10}, y));  // beside the strip
    REQUIRE(bar.Press(Point{10, 10}, y));      // on the thumb
    CHECK(bar.Dragging());
    CHECK(bar.Drag(Point{10, 40}, y));  // 30 px of thumb is 120 px of scroll
    CHECK(y == doctest::Approx(120.0f));
    CHECK(bar.Drag(Point{10, -500}, y));  // past the window's top, as a captured drag goes
    CHECK(y == 0.0f);
    CHECK(bar.Release());
    CHECK_FALSE(bar.Drag(Point{10, 90}, y));
    REQUIRE(bar.Press(Point{10, 90}, y));  // below the thumb: one view down
    CHECK(y == doctest::Approx(100.0f));
    CHECK_FALSE(bar.Dragging());
    y = 290;
    REQUIRE(bar.Press(Point{10, 5}, y));  // above it: one view up
    CHECK(y == doctest::Approx(190.0f));
    bar.Place(10, 0, 100, 90, 20, 5);  // it all fits: no thumb, no bar
    CHECK_FALSE(bar.Press(Point{10, 50}, y));
}

TEST_CASE("ui: an edit made while a Save is on its way stays staged") {
    FakeScreenHost host;
    host.defer_set_config_replies = true;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailReplay);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    screen.ApplySettingChangeForTest("buffer.seconds", JsonValue::MakeNum(90.0));
    screen.SaveAllForTest();
    REQUIRE(host.pending_set_config_replies.size() == 1);
    screen.ApplySettingChangeForTest("buffer.seconds", JsonValue::MakeNum(150.0));  // no second Save
    host.pending_set_config_replies[0]();

    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    CHECK(screen.SettingsBarForTest().visible);  // this reply used to erase the 150
    CHECK_FALSE(screen.SettingsBarForTest().failed);
}

// The Now card's Use Auto saves encode.preset itself: a preset still staged here must not undo it.
TEST_CASE("ui: a value saved outside Settings drops the edit staged for it") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs  = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailAdvanced);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    screen.ApplySettingChangeForTest("encode.preset", JsonValue::MakeStr("p7"));
    REQUIRE(screen.HasPendingChangesForTest());
    screen.AdoptSavedValue("encode.preset", JsonValue::MakeStr("auto"));
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    CHECK_FALSE(screen.HasPendingChangesForTest());
    CHECK_FALSE(screen.SettingsBarForTest().visible);
}

TEST_CASE("ui: an edit put back to the saved value while a Save is on its way isn't lost") {
    FakeScreenHost host;
    host.defer_set_config_replies = true;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailReplay);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    const double original = config.Find("buffer.seconds")->num;

    SUBCASE("the Save lands: the put-back is the next change") {
        screen.ApplySettingChangeForTest("buffer.seconds", JsonValue::MakeNum(original + 30.0));
        screen.SaveAllForTest();
        REQUIRE(host.pending_set_config_replies.size() == 1);
        screen.ApplySettingChangeForTest("buffer.seconds", JsonValue::MakeNum(original));
        host.pending_set_config_replies[0]();
        screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
        CHECK(screen.HasPendingChangesForTest());  // the engine has +30, the user asked for the original
    }
}

TEST_CASE("ui: Discard after a Save's reply goes back to the audio that was sent, not a later edit") {
    FakeScreenHost host;
    host.defer_set_config_replies = true;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailCapture);
    screen.SetActiveSubTab(1);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    screen.StageAudioGainForTest(-6.0);
    screen.SaveAudioSourcesForTest();
    REQUIRE(host.pending_set_config_replies.size() == 1);
    screen.StageAudioGainForTest(-9.0);
    host.pending_set_config_replies[0]();
    screen.DiscardAudioSourcesForTest();
    CHECK(screen.FirstAudioGainForTest() == doctest::Approx(-6.0));
}

TEST_CASE("ui: a Save that fails says why in the bar and keeps the edits") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailReplay);
    const auto layout = [&] { screen.Layout(Rect{0, 0, 1280, 800}, 1.0f); };
    layout();
    const auto& bar = screen.SettingsBarForTest();

    screen.ApplySettingChangeForTest("output.root", JsonValue::MakeStr("D:\\Clips"));
    SUBCASE("the engine refuses") {
        host.pipe.set_config_ok = false;
        host.pipe.set_config_error = "can't keep the buffer on disk there: no room";
        screen.SaveAllForTest();
        layout();
        CHECK(bar.detail == L"Can't keep the buffer on disk there: no room");
    }
    SUBCASE("the engine is gone") {
        host.pipe.set_config_no_answer = true;
        screen.SaveAllForTest();
        layout();
        CHECK(bar.detail.find(L"didn't answer") != std::wstring::npos);
    }
    SUBCASE("live, but config.json wasn't written") {
        host.pipe.set_config_error = "applied, but config.json could not be written";
        screen.SaveAllForTest();
        layout();
        CHECK(bar.detail == L"Applied, but config.json could not be written");
    }
    CHECK(bar.visible);
    CHECK(bar.failed);
    CHECK(bar.title == L"Couldn't save");

    // A retry that works clears it all.
    host.pipe.set_config_ok = true;
    host.pipe.set_config_no_answer = false;
    host.pipe.set_config_error.clear();
    screen.SaveAllForTest();
    layout();
    CHECK_FALSE(bar.visible);
}

TEST_CASE("ui: setup finishes with one set_config of the recommendation, and marks itself seen") {
    FakeScreenHost host;
    DeleteFileW(FirstRunMarkerPath().c_str());
    DeleteFileW(ombra::SetupCompletedPath().c_str());
    REQUIRE_FALSE(FirstRunComplete());
    REQUIRE_FALSE(ombra::SetupCompleted());
    SetupScreen setup(&host);
    setup.Open(nullptr, nullptr);
    setup.FinishForTest();
    CHECK(ombra::SetupCompleted());
    DeleteFileW(ombra::SetupCompletedPath().c_str());
    CHECK(host.pipe.counts["set_config"] == 1);
    const JsonValue* patch = host.pipe.last_set_config.Find("config");
    REQUIRE(patch);
    CHECK(patch->Find("encode.quality_preset")->str == "high");
    CHECK(patch->Find("buffer.seconds")->num == 60.0);
    CHECK(patch->Find("audio.sources")->arr.size() == 2);
    CHECK(FirstRunComplete());
    DeleteFileW(FirstRunMarkerPath().c_str());
}

// The engine tests the clip folder; the setup warns only on its answer, never on a guess.
TEST_CASE("ui: setup asks the engine about the clip folder and keeps its answer") {
    FakeScreenHost host;
    {
        SetupScreen setup(&host);
        setup.Open(nullptr, nullptr);  // the fake has no answer for check_folder
        CHECK(host.pipe.counts["check_folder"] == 1);
        const JsonValue* root = host.pipe.last["check_folder"].Find("root");
        REQUIRE(root);
        CHECK(root->str == ombra::Config{}.output_root);  // as the config holds it, unresolved
        CHECK(setup.FolderState().writable);
    }
    JsonValue refused = JsonValue::MakeObject();
    refused.Set("ok", JsonValue::MakeBool(true));
    refused.Set("writable", JsonValue::MakeBool(false));
    refused.Set("reason", JsonValue::MakeStr("read_only"));
    refused.Set("instead", JsonValue::MakeStr("D:\\Ombra"));
    host.pipe.canned["check_folder"] = refused;
    SetupScreen setup(&host);
    setup.Open(nullptr, nullptr);
    CHECK_FALSE(setup.FolderState().writable);
    CHECK(setup.FolderState().reason == "read_only");
    CHECK(setup.FolderState().instead == L"D:\\Ombra");
    CHECK(setup.FolderState().instead_known);
    refused.Set("instead", JsonValue::MakeStr(""));
    refused.Set("instead_unchecked", JsonValue::MakeBool(true));
    host.pipe.canned["check_folder"] = refused;
    setup.Open(nullptr, nullptr);
    CHECK(setup.FolderState().instead.empty());
    CHECK_FALSE(setup.FolderState().instead_known);  // the warning can't say nowhere takes clips
    CHECK_FALSE(setup.FolderState().cfa);
    // Controlled Folder Access: block mode plus the error it gives a blocked create.
    refused.Set("reason", JsonValue::MakeStr("blocked"));
    refused.Set("controlled_folder_access", JsonValue::MakeStr("block"));
    refused.Set("error_code", JsonValue::MakeNum(2));
    host.pipe.canned["check_folder"] = refused;
    setup.Open(nullptr, nullptr);
    CHECK(setup.FolderState().cfa);
    refused.Set("error_code", JsonValue::MakeNum(5));  // denied by something else while CFA is on
    host.pipe.canned["check_folder"] = refused;
    setup.Open(nullptr, nullptr);
    CHECK_FALSE(setup.FolderState().cfa);
    // Opening again starts from no answer: a refusal isn't kept past the request that found it.
    host.pipe.canned["check_folder"] = JsonValue::MakeObject();
    setup.Open(nullptr, nullptr);
    CHECK(setup.FolderState().writable);
}

TEST_CASE("ui: the setup's notification places never touch each other") {
    for (const bool attached : {true, false})
        for (const float w : {234.0f, 386.0f, 520.0f}) {
            const auto slots = SetupScreen::NotifySlots(w, 160, attached);
            for (size_t i = 0; i < slots.size(); ++i) {
                CHECK(slots[i].left >= 0);
                CHECK(slots[i].right <= w);
                for (size_t j = i + 1; j < slots.size(); ++j) {
                    const auto &a = slots[i], &b = slots[j];
                    CHECK((a.right < b.left || b.right < a.left || a.bottom < b.top || b.bottom < a.top));
                }
            }
        }
}

TEST_CASE("ui: a long path keeps its drive and as many of its last folders as fit") {
    const std::wstring path = L"C:\\Users\\Someone\\Videos\\Ombra";
    const auto upto = [](size_t n) { return [n](const std::wstring& s) { return s.size() <= n; }; };
    CHECK(ShortenPath(path, upto(100)) == path);
    CHECK(ShortenPath(path, upto(20)) == L"C:\\\x2026\\Videos\\Ombra");
    CHECK(ShortenPath(path, upto(10)) == L"C:\\\x2026\\Ombra");
    CHECK(ShortenPath(path, upto(3)) == path);  // nothing shorter fits: the caller's ellipsis cuts it
    CHECK(ShortenPath(L"Ombra", upto(2)) == L"Ombra");
}

TEST_CASE("ui: an unfinished setup keeps coming back, until its last appearance") {
    const std::wstring shown = FirstRunMarkerPath() + L".shown";
    DeleteFileW(FirstRunMarkerPath().c_str());
    DeleteFileW(shown.c_str());
    for (int i = 1; i < kFirstRunMaxShows; ++i) {
        NoteFirstRunShown();
        CHECK_FALSE(FirstRunComplete());
    }
    NoteFirstRunShown();
    CHECK(FirstRunComplete());
    CHECK_FALSE(ombra::SetupCompleted());  // it stopped asking; nobody chose a diagnostics level
    CHECK(GetFileAttributesW(shown.c_str()) == INVALID_FILE_ATTRIBUTES);
    DeleteFileW(FirstRunMarkerPath().c_str());
}

TEST_CASE("ui: finishing the setup partway through the appearances ends them") {
    const std::wstring shown = FirstRunMarkerPath() + L".shown";
    DeleteFileW(FirstRunMarkerPath().c_str());
    DeleteFileW(shown.c_str());
    NoteFirstRunShown();
    FakeScreenHost host;
    SetupScreen setup(&host);
    setup.Open(nullptr, nullptr);
    setup.FinishForTest();
    CHECK(FirstRunComplete());
    CHECK(GetFileAttributesW(shown.c_str()) == INVALID_FILE_ATTRIBUTES);
    DeleteFileW(FirstRunMarkerPath().c_str());
}

TEST_CASE("ui: SettingsScreen builds non-empty rows on every rail") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);

    for (int rail : {kRailShortcuts, kRailCapture, kRailGames, kRailReplay, kRailAppearance, kRailAdvanced}) {
        screen.SetActiveRail(rail);
        screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    }

    // TotalWiredControls sums every wired row across every group regardless of which rail is
    // active (screens.h: RebuildGroupRows builds all groups up front) -- a real non-zero count
    // means the schema-driven build actually produced controls, not just compiled.
    CHECK(screen.TotalWiredControls() > 0);
    CHECK(screen.GroupHeadingCount() > 0);
}

// BuildMonitorRows/BuildAudioSourceRows only call back into RebuildGroupRows when their async
// reply actually has data ("only rebuild when there's something new to show" -- screens.cpp), so
// FakeScreenHost's normal empty replies never reach the hazard at all. This host is scoped to just
// this test (not the shared FakeScreenHost every other test uses) and returns one fake entry from
// each list call so the callback actually re-enters mid-rebuild, resolving synchronously the same
// way FakeScreenHost always has.
class ReentrantFakeScreenHost : public FakeScreenHost {
public:
    void RequestMonitorListAsync(std::function<void(std::vector<MonitorEntry>)> on_result) override {
        if (on_result) on_result({MonitorEntry{"\\\\.\\DISPLAY1", "Fake Monitor", 1920, 1080, true}});
    }
    void RequestProcessListAsync(std::function<void(std::vector<ProcessEntry>)> on_result) override {
        if (on_result) on_result({ProcessEntry{"fake.exe", "Fake App"}});
    }
    void RequestAudioSessionListAsync(
        std::function<void(std::vector<AudioSessionEntry>)> on_result) override {
        if (on_result) on_result({AudioSessionEntry{"fake.exe", "Fake App"}});
    }
};

// Pins that the re-entrancy guard (screens.h, comment above rebuilding_group_rows_) actually
// engages rather than recursing -- not just that nothing crashes, which the shipped Monitors code
// already didn't do even before this guard existed.
TEST_CASE("ui: RebuildGroupRows never re-enters its own body") {
    ReentrantFakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);

    screen.SetActiveRail(kRailCapture);
    screen.SetActiveSubTab(0);  // Monitors -- BuildMonitorRows fires RequestMonitorListAsync
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    CHECK(screen.MaxRebuildBodyDepthForTest() == 1);

    screen.SetActiveSubTab(1);  // Audio -- BuildAudioSourceRows fires RequestProcessListAsync etc.
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    CHECK(screen.MaxRebuildBodyDepthForTest() == 1);
}

// The Displays diagram has no real monitor in --selftest, so this is the only place its layout is
// exercised: screens sit where the desktop puts them, scaled together.
class MultiMonitorFakeScreenHost : public FakeScreenHost {
public:
    int count = 1;
    std::vector<MonitorEntry> layout;  // when set, replied as is
    void RequestMonitorListAsync(std::function<void(std::vector<MonitorEntry>)> on_result) override {
        std::vector<MonitorEntry> list = layout;
        if (list.empty())
            for (int i = 0; i < count; ++i)
                list.push_back(MonitorEntry{"\\\\.\\DISPLAY" + std::to_string(i + 1), "Fake Monitor", 1920, 1080, i == 0});
        if (on_result) on_result(std::move(list));
    }
};

std::vector<Rect> MonitorBoxes(MultiMonitorFakeScreenHost& host) {
    SettingsScreen screen(&host);
    const auto config = DefaultConfigJson();
    screen.InitSchema(RealSpecs(), &config);
    screen.SetActiveRail(kRailCapture);
    screen.SetActiveSubTab(0);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    return screen.MonitorCardBoundsForTest();
}

MonitorEntry PlacedMonitor(int n, int left, int top, int w, int h) {
    MonitorEntry m{"\\\\.\\DISPLAY" + std::to_string(n), "", w, h, n == 1};
    m.left = left;
    m.top = top;
    m.positioned = true;
    return m;
}

TEST_CASE("ui: Displays diagram puts screens where the desktop does") {
    MultiMonitorFakeScreenHost host;
    // A panel left of the primary (negative x), a portrait screen raised on its right (negative y).
    host.layout = {PlacedMonitor(1, 0, 0, 2560, 1440), PlacedMonitor(2, -1920, 360, 1920, 1080),
                   PlacedMonitor(3, 2560, -240, 1080, 1920)};
    const auto t = MonitorBoxes(host);
    REQUIRE(t.size() == 3);
    auto w = [](const Rect& r) { return r.right - r.left; };
    auto h = [](const Rect& r) { return r.bottom - r.top; };
    CHECK(t[1].right <= t[0].left);   // the panel is left of the primary
    CHECK(t[2].left >= t[0].right);   // the portrait one right of it
    CHECK(t[2].top < t[0].top);       // and raised above it
    CHECK(t[1].top > t[0].top);       // the panel sits lower
    CHECK(h(t[2]) > w(t[2]));         // portrait stays portrait
    CHECK(w(t[0]) / h(t[0]) == doctest::Approx(16.0f / 9.0f).epsilon(0.05));
    CHECK(w(t[0]) > w(t[1]));         // 2560 wide draws wider than 1920: one scale for all
    CHECK(t[1].left >= 0.0f);         // negative coordinates normalized into the card
    CHECK(t[2].top >= 0.0f);
}

TEST_CASE("ui: Displays diagram rows up screens without positions, one size each") {
    float lone_w = 0.0f;
    for (const int n : {1, 3}) {
        MultiMonitorFakeScreenHost host;
        host.count = n;
        const auto t = MonitorBoxes(host);
        REQUIRE(t.size() == static_cast<size_t>(n));
        CHECK(t[0].right - t[0].left > 100.0f);
        if (n == 1) { lone_w = t[0].right - t[0].left; continue; }
        CHECK(t[0].right - t[0].left <= lone_w + 0.5f);  // three share the width, never grow
        for (int i = 1; i < n; ++i) {
            CHECK(t[i].left >= t[i - 1].right);            // in a row, left to right
            CHECK(t[i].top == doctest::Approx(t[0].top));
            CHECK(t[i].right - t[i].left == doctest::Approx(t[0].right - t[0].left));
        }
    }
}

// ombra-ui is spawned per overlay open, so the only thing that survives between opens is the
// engine's last grab on disk. The tile must draw it at page build, and a failed fresh grab (the
// fake host fails every one) must not wipe it back to the placeholder.
TEST_CASE("ui: a display draws the engine's previous preview until a fresh one lands") {
    const std::string device = "\\\\.\\DISPLAY1";  // what the fake host lists
    const std::wstring path = ombra::MonitorThumbPath(device);
    REQUIRE(!path.empty());
    REQUIRE(ombra::EnsureParentDir(path));
    ombra::ComInit com;
    std::vector<uint8_t> bgra(64 * 36 * 4, 0x80);
    REQUIRE(ombra::WriteBgraPng(path, 64, 36, 64 * 4, bgra));

    MultiMonitorFakeScreenHost host;
    host.count = 1;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailCapture);
    screen.SetActiveSubTab(0);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    CHECK(screen.MonitorThumbWidthForTest(device) == 64);

    DeleteFileW(path.c_str());
}

// Capture > Video, built by hand: a Recording card, then the target's own card.
std::vector<std::wstring> RowTitles(const CardContainer& card) {
    std::vector<std::wstring> out;
    for (const auto& r : card.rows)
        if (auto row = std::dynamic_pointer_cast<SettingRow>(r)) out.push_back(row->title);
    return out;
}

// Finds the card titled `title` on the current page, and a row in it by title.
std::shared_ptr<CardContainer> ContainerTitled(const SettingsScreen& screen, const wchar_t* title) {
    for (const auto& w : screen.PageChildrenForTest())
        if (auto c = std::dynamic_pointer_cast<CardContainer>(w); c && c->title == title) return c;
    return nullptr;
}

std::shared_ptr<SettingRow> RowTitled(const CardContainer& card, const wchar_t* title) {
    for (const auto& w : card.rows)
        if (auto r = std::dynamic_pointer_cast<SettingRow>(w); r && r->title == title) return r;
    return nullptr;
}

std::vector<TileControl*> CardTiles(const std::shared_ptr<CardContainer>& card) {
    std::vector<TileControl*> out;
    if (!card) return out;
    for (const auto& r : card->rows)
        if (auto g = std::dynamic_pointer_cast<TileGrid>(r))
            for (const auto& t : g->tiles) out.push_back(t.get());
    return out;
}

std::vector<ScreenControl*> CardScreens(const std::shared_ptr<CardContainer>& card) {
    std::vector<ScreenControl*> out;
    if (!card) return out;
    for (const auto& r : card->rows)
        if (auto d = std::dynamic_pointer_cast<MonitorDiagram>(r))
            for (const auto& sc : d->screens) out.push_back(sc.get());
    return out;
}

void OpenCaptureVideo(SettingsScreen& screen) {
    screen.SetActiveRail(kRailCapture);
    screen.SetActiveSubTab(0);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
}

TEST_CASE("ui: Capture > Video is a Recording card, then the Displays card; When is in Recording") {
    MultiMonitorFakeScreenHost host;
    host.count = 2;
    SettingsScreen screen(&host);
    const auto config = DefaultConfigJson();
    screen.InitSchema(RealSpecs(), &config);
    OpenCaptureVideo(screen);

    const auto& children = screen.PageChildrenForTest();
    REQUIRE(children.size() == 2);
    auto rec = std::dynamic_pointer_cast<CardContainer>(children[0]);
    auto displays = std::dynamic_pointer_cast<CardContainer>(children[1]);
    REQUIRE(rec);
    REQUIRE(displays);
    CHECK(rec->title == L"Recording");
    CHECK(RowTitles(*rec) == std::vector<std::wstring>{L"Record", L"When to record", L"Mouse cursor"});
    auto what = std::dynamic_pointer_cast<SegmentedControl>(std::dynamic_pointer_cast<SettingRow>(rec->rows[0])->controls[0]);
    REQUIRE(what);
    CHECK(what->options.front() == L"Displays");
    CHECK(displays->title == L"Displays");
    CHECK(displays->help.find(L"restarts Ombra") != std::wstring::npos);
    CHECK(CardScreens(displays).size() == 2);

    auto when_to_record_shown = [&] {
        bool shown = false;
        for (const auto& c : screen.PageChildrenForTest())
            if (auto card = std::dynamic_pointer_cast<CardContainer>(c))
                for (const auto& t : RowTitles(*card)) shown |= t == L"When to record";
        return shown;
    };
    CHECK(when_to_record_shown());
    screen.SetActiveRail(kRailGames);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    CHECK_FALSE(when_to_record_shown());
}

TEST_CASE("ui: The game with Only in games has no displays to pick") {
    MultiMonitorFakeScreenHost host;
    host.count = 2;
    SettingsScreen screen(&host);
    auto config = DefaultConfigJson();
    config.Set("capture.target", JsonValue::MakeStr("game"));
    config.Set("capture.mode", JsonValue::MakeStr("game"));
    screen.InitSchema(RealSpecs(), &config);
    OpenCaptureVideo(screen);
    REQUIRE(screen.PageChildrenForTest().size() == 2);  // Recording, then the game alone
    auto what = std::dynamic_pointer_cast<CardContainer>(screen.PageChildrenForTest()[1]);
    REQUIRE(what);
    CHECK(what->title == L"What gets recorded");
    CHECK(screen.MonitorCardBoundsForTest().empty());
}

TEST_CASE("ui: a game tile says Recording now only when the engine records that target") {
    MultiMonitorFakeScreenHost host;
    host.count = 2;
    SettingsScreen screen(&host);
    auto config = DefaultConfigJson();
    config.Set("capture.target", JsonValue::MakeStr("game"));
    screen.InitSchema(RealSpecs(), &config);
    OpenCaptureVideo(screen);
    auto game_detail = [&] {
        auto card = std::dynamic_pointer_cast<CardContainer>(screen.PageChildrenForTest().back());
        REQUIRE(card);
        auto sources = std::dynamic_pointer_cast<RecordingSources>(card->rows.front());
        REQUIRE(sources);
        return sources->game->title + L"|" + sources->game->detail;
    };
    CHECK(game_detail() == L"No game running|Starts when a game opens");
    auto status = JsonValue::MakeObject();
    status.Set("current_game", JsonValue::MakeStr("VALORANT"));
    status.Set("target", JsonValue::MakeStr("monitor"));
    status.Set("mode", JsonValue::MakeStr("desktop"));
    status.Set("enabled", JsonValue::MakeBool(true));
    screen.SeedRunStatusForSnapshot(status);
    CHECK(game_detail() == L"VALORANT|Open now");  // staged, not saved yet
    status.Set("target", JsonValue::MakeStr("game"));
    screen.SeedRunStatusForSnapshot(status);
    CHECK(game_detail() == L"VALORANT|Recording now");
    status.Set("enabled", JsonValue::MakeBool(false));
    screen.SeedRunStatusForSnapshot(status);
    CHECK(game_detail() == L"VALORANT|Open now");
}

TEST_CASE("ui: Displays with Only in games says whether a game has it recording") {
    MultiMonitorFakeScreenHost host;
    host.count = 2;
    SettingsScreen screen(&host);
    auto config = DefaultConfigJson();
    config.Set("capture.mode", JsonValue::MakeStr("game"));
    screen.InitSchema(RealSpecs(), &config);
    OpenCaptureVideo(screen);
    auto strip_at_1 = [&] { return std::dynamic_pointer_cast<StatusStrip>(screen.PageChildrenForTest()[1]); };
    CHECK_FALSE(strip_at_1());  // no status yet: claim nothing
    auto status = JsonValue::MakeObject();
    status.Set("target", JsonValue::MakeStr("monitor"));
    status.Set("mode", JsonValue::MakeStr("game"));
    status.Set("enabled", JsonValue::MakeBool(true));
    screen.SeedRunStatusForSnapshot(status);
    REQUIRE(strip_at_1());
    CHECK(strip_at_1()->text == L"No game open: not recording");
    CHECK_FALSE(strip_at_1()->live);
    status.Set("current_game", JsonValue::MakeStr("VALORANT"));
    screen.SeedRunStatusForSnapshot(status);
    REQUIRE(strip_at_1());
    CHECK(strip_at_1()->text == L"VALORANT is open: recording your displays");
    CHECK(strip_at_1()->live);
}

TEST_CASE("ui: a staged monitor toggle survives the rebuild it triggers; the last one can't go") {
    // capture.monitors is staged, not committed. The tiles used to re-read current_config_ on the
    // rebuild ApplySettingChange runs, so a just-checked screen flipped back until Save.
    MultiMonitorFakeScreenHost host;
    host.count = 2;
    SettingsScreen screen(&host);
    auto config = DefaultConfigJson();
    JsonValue only_first = JsonValue::MakeArray();
    only_first.arr.push_back(JsonValue::MakeStr("\\\\.\\DISPLAY1"));
    config.Set("capture.monitors", only_first);
    screen.InitSchema(RealSpecs(), &config);
    OpenCaptureVideo(screen);

    auto tiles = CardScreens(ContainerTitled(screen, L"Displays"));
    REQUIRE(tiles.size() == 2);
    CHECK(tiles[0]->selected);
    CHECK_FALSE(tiles[1]->selected);
    // Unchecking the only checked display is refused and the screen stays checked.
    tiles[0]->selected = false;
    tiles[0]->on_change(false);
    CHECK(tiles[0]->selected);
    CHECK(screen.StagedValueForTest("capture.monitors") == nullptr);

    tiles[1]->selected = true;
    tiles[1]->on_change(true);
    tiles = CardScreens(ContainerTitled(screen, L"Displays"));
    REQUIRE(tiles.size() == 2);
    CHECK(tiles[0]->selected);
    CHECK(tiles[1]->selected);
}

TEST_CASE("ui: hiding a display takes it out of the diagram, which rescales to the rest") {
    MultiMonitorFakeScreenHost host;
    host.layout = {PlacedMonitor(1, 0, 0, 2560, 1440), PlacedMonitor(2, -1920, 360, 1920, 1080)};
    SettingsScreen screen(&host);
    const auto config = DefaultConfigJson();
    screen.InitSchema(RealSpecs(), &config);
    OpenCaptureVideo(screen);
    auto screens = CardScreens(ContainerTitled(screen, L"Displays"));
    REQUIRE(screens.size() == 2);
    const float before = screens[0]->bounds.right - screens[0]->bounds.left;
    REQUIRE(screens[1]->on_hide);
    screens[1]->on_hide();
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    screens = CardScreens(ContainerTitled(screen, L"Displays"));
    REQUIRE(screens.size() == 1);
    CHECK_FALSE(screens[0]->on_hide);  // the last visible one stays
    CHECK(screens[0]->bounds.right - screens[0]->bounds.left >= before);
}

// Window mode's grid: N fake windows from list_windows, synchronously.
class WindowListFakeScreenHost : public MultiMonitorFakeScreenHost {
public:
    std::vector<WindowEntry> windows;
    std::vector<uint64_t> thumbs_requested;
    void RequestWindowListAsync(std::function<void(std::vector<WindowEntry>)> on_result) override {
        if (on_result) on_result(windows);
    }
    void RequestWindowThumbnailsAsync(
        std::vector<uint64_t> hwnds,
        std::function<void(uint64_t, bool, UINT, UINT, std::vector<uint8_t>)> on_result) override {
        for (uint64_t h : hwnds) {
            thumbs_requested.push_back(h);
            if (on_result) on_result(h, false, 0, 0, {});
        }
    }
};

TEST_CASE("ui: window mode lists running windows, eight until Show all, saved one first") {
    WindowListFakeScreenHost host;
    for (int i = 0; i < 11; ++i)
        host.windows.push_back(WindowEntry{L"Window " + std::to_wstring(i), "app" + std::to_string(i) + ".exe",
                                           static_cast<uint64_t>(100 + i)});
    SettingsScreen screen(&host);
    auto config = DefaultConfigJson();
    config.Set("capture.target", JsonValue::MakeStr("window"));
    config.Set("capture.target_window", JsonValue::MakeStr("app7.exe"));
    screen.InitSchema(RealSpecs(), &config);
    OpenCaptureVideo(screen);

    auto card = ContainerTitled(screen, L"Window");
    REQUIRE(card);
    CHECK(card->help.find(L"pauses recording") != std::wstring::npos);
    REQUIRE(card->actions.size() == 1);  // Show all
    auto tiles = CardTiles(card);
    REQUIRE(tiles.size() == 8);
    CHECK(tiles[0]->detail == L"Window 7");  // the saved window leads, even from past the fold
    CHECK(tiles[0]->selected);
    CHECK_FALSE(tiles[0]->dimmed);
    for (size_t i = 1; i < tiles.size(); ++i) CHECK_FALSE(tiles[i]->selected);
    CHECK(host.thumbs_requested.size() == 8);  // thumbnails only for tiles on screen
    CHECK(ContainerTitled(screen, L"Displays") == nullptr);

    // Picking a tile stages the process name, not the (volatile) window title.
    tiles[2]->on_change(true);
    const JsonValue* staged = screen.StagedValueForTest("capture.target_window");
    REQUIRE(staged);
    CHECK(staged->str.find(".exe") != std::string::npos);
}

TEST_CASE("ui: window tiles show games, and Mark as game stages the exe's full path") {
    WindowListFakeScreenHost host;
    WindowEntry game{L"League of Legends (TM) Client", "League of Legends.exe", 1};
    game.image_path = L"E:\\Games\\Riot Games\\League of Legends\\Game\\League of Legends.exe";
    game.is_game = true;
    WindowEntry tool{L"Renderer", "renderer.exe", 2};
    tool.image_path = L"C:\\Tools\\renderer.exe";
    WindowEntry chat{L"Discord", "Discord.exe", 3};
    chat.image_path = L"C:\\Users\\Me\\AppData\\Local\\Discord\\app-1.0\\Discord.exe";
    chat.not_game = true;
    host.windows = {game, tool, chat};
    SettingsScreen screen(&host);
    auto config = DefaultConfigJson();
    config.Set("capture.target", JsonValue::MakeStr("window"));
    screen.InitSchema(RealSpecs(), &config);
    OpenCaptureVideo(screen);

    auto tiles = CardTiles(ContainerTitled(screen, L"Window"));
    REQUIRE(tiles.size() == 3);
    CHECK(tiles[0]->title_icon == IconType::Gamepad2);
    CHECK(tiles[0]->action_label.empty());
    CHECK(tiles[2]->action_label.empty());  // the list already says it isn't one
    REQUIRE(tiles[1]->on_action);
    CHECK(tiles[1]->title_icon == IconType::None);

    auto mark = tiles[1]->on_action;
    mark();
    const auto decisions = screen.StagedGameDecisions();
    REQUIRE(decisions.size() == 1);
    CHECK(decisions[0].path == L"C:\\Tools\\renderer.exe");
    CHECK(decisions[0].is_game);
    // The staged answer shows on the rebuilt tile straight away.
    tiles = CardTiles(ContainerTitled(screen, L"Window"));
    REQUIRE(tiles.size() == 3);
    CHECK(tiles[1]->title_icon == IconType::Gamepad2);
    CHECK(tiles[1]->action_label.empty());
}

TEST_CASE("ui: a saved window that isn't running stays chosen, pale, and says so") {
    WindowListFakeScreenHost host;
    host.windows.push_back(WindowEntry{L"Other", "other.exe", 1});
    SettingsScreen screen(&host);
    auto config = DefaultConfigJson();
    config.Set("capture.target", JsonValue::MakeStr("window"));
    config.Set("capture.target_window", JsonValue::MakeStr("game.exe"));
    screen.InitSchema(RealSpecs(), &config);
    OpenCaptureVideo(screen);

    auto tiles = CardTiles(ContainerTitled(screen, L"Window"));
    REQUIRE(tiles.size() == 2);
    CHECK(tiles[0]->title == L"game");
    CHECK(tiles[0]->detail == L"Not running");
    CHECK(tiles[0]->selected);
    CHECK(tiles[0]->dimmed);
    CHECK_FALSE(tiles[1]->selected);
}

TEST_CASE("ui: staging a window target swaps the display tiles out before Save") {
    MultiMonitorFakeScreenHost host;
    host.count = 2;
    SettingsScreen screen(&host);
    const auto config = DefaultConfigJson();
    screen.InitSchema(RealSpecs(), &config);
    OpenCaptureVideo(screen);
    CHECK(screen.MonitorCardBoundsForTest().size() == 2);

    screen.ApplySettingChangeForTest("capture.target", JsonValue::MakeStr("window"));
    CHECK(screen.MonitorCardBoundsForTest().empty());
    auto card = ContainerTitled(screen, L"Window");
    REQUIRE(card);
    // No window list from the fake host: the card says it's loading or empty.
    CHECK_FALSE(card->help.empty());

    // "The game" still needs the displays: they're recorded while no game is on screen.
    screen.ApplySettingChangeForTest("capture.target", JsonValue::MakeStr("game"));
    CHECK(screen.MonitorCardBoundsForTest().size() == 2);
}

TEST_CASE("ui: Advanced tab's Audio card isn't silently empty below the fold") {
    // screens.h's own comment on RowCountForGroup: the Advanced rail's Audio card sits below the
    // fold in a fixed-size snapshot, so a visual check alone wouldn't catch BuildAudioSourceRows
    // silently producing zero rows. This is the headless equivalent.
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailCapture);
    screen.SetActiveSubTab(1);  // [Monitors, Audio] -- index 1 is Audio (kMonAudioGroups[1])
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    CHECK(screen.RowCountForGroup(L"Audio") > 0);
}

// The "Add app" menu showed an app closed long ago.
// The on-click pickers (BuildAudioSourceRows' "Add app",
// BuildExclusionRows'/BuildGameOverrideRows' "Add process") used to short-circuit on
// process_list_fetched_ and hand back whatever process_list_cache_ held from the overlay's first
// fetch -- stale for the rest of that overlay session even if the picker is clicked again later,
// after the real process list changed. OpenFreshProcessPicker fixes this by always re-fetching.
class CountingProcessHost : public FakeScreenHost {
public:
    std::vector<ProcessEntry> current = {ProcessEntry{"gameA.exe", "Game A"}};
    int request_count = 0;
    void RequestProcessListAsync(std::function<void(std::vector<ProcessEntry>)> on_result) override {
        ++request_count;
        if (on_result) on_result(current);
    }
};

TEST_CASE("ui: the process picker always re-fetches, never trusts a stale cache") {
    CountingProcessHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);

    std::vector<ProcessEntry> first_result;
    screen.OpenFreshProcessPickerForTest(
        [&](const std::vector<ProcessEntry>& processes) { first_result = processes; });
    CHECK(host.request_count == 1);
    REQUIRE(first_result.size() == 1);
    CHECK(first_result[0].name == "gameA.exe");

    // Simulates time passing with the overlay still open: gameA closed, gameB launched.
    host.current = {ProcessEntry{"gameB.exe", "Game B"}};
    std::vector<ProcessEntry> second_result;
    screen.OpenFreshProcessPickerForTest(
        [&](const std::vector<ProcessEntry>& processes) { second_result = processes; });
    CHECK(host.request_count == 2);
    REQUIRE(second_result.size() == 1);
    CHECK(second_result[0].name == "gameB.exe");
}

TEST_CASE("ui: rail/card geometry is non-degenerate and scales with dpi") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailReplay);

    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    const Rect rail_1x = screen.RailBoundsForTest();
    const Rect card_1x = screen.ViewBoundsForTest();

    screen.Layout(Rect{0, 0, 1280, 800}, 1.5f);
    const Rect rail_15x = screen.RailBoundsForTest();
    const Rect card_15x = screen.ViewBoundsForTest();

    for (const auto& r : {rail_1x, card_1x, rail_15x, card_15x}) {
        CHECK(r.right > r.left);
        CHECK(r.bottom > r.top);
    }
    // The rail and the page share the panel side by side, never overlapping.
    CHECK(rail_1x.right <= card_1x.left);
    CHECK(rail_15x.right <= card_15x.left);
    // The rail's size comes from DIP tokens, so a real dpi change must widen it.
    CHECK((rail_15x.right - rail_15x.left) > (rail_1x.right - rail_1x.left));
}

TEST_CASE("ui: repeated Layout with unchanged bounds skips RebuildGroupRows (rows_dirty_ contract)") {
    // screens.h: Layout() runs every repaint, but RebuildGroupRows is skipped unless bounds/dpi
    // actually changed, so it doesn't destroy and recreate every row widget (which used to wipe
    // transient state, e.g. a text field's edit state, on the very next repaint). Asserts the
    // rebuild count directly, not a pipe-call proxy: list_monitors/list_processes/etc. are also
    // guarded by their own per-overlay-open cache flags, so a pipe-count-only check would pass even
    // if this gate broke and RebuildGroupRows ran on every Layout() call.
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailCapture);

    const Rect bounds{0, 0, 1280, 800};
    screen.Layout(bounds, 1.0f);
    const size_t count_after_first = screen.RebuildCountForTest();
    CHECK(count_after_first > 0);

    screen.Layout(bounds, 1.0f);
    screen.Layout(bounds, 1.0f);
    CHECK(screen.RebuildCountForTest() == count_after_first);

    // Changing bounds/dpi must still trigger a rebuild -- otherwise this would vacuously pass by a
    // gate that's stuck permanently closed, not one that's correctly comparing against last-seen
    // bounds.
    screen.Layout(Rect{0, 0, 1000, 700}, 1.0f);
    CHECK(screen.RebuildCountForTest() == count_after_first + 1);
}

// Capture > Audio fixtures: sources as config holds them, and the page's controls by type.
JsonValue AudioSource(const char* id, const char* kind, const char* mode = nullptr, const char* target = nullptr,
                      const char* group = nullptr) {
    JsonValue o = JsonValue::MakeObject();
    o.Set("id", JsonValue::MakeStr(id));
    o.Set("kind", JsonValue::MakeStr(kind));
    o.Set("device", JsonValue::MakeStr("default"));
    if (mode) o.Set("mode", JsonValue::MakeStr(mode));
    if (target) o.Set("target", JsonValue::MakeStr(target));
    if (group) o.Set("group_id", JsonValue::MakeStr(group));
    return o;
}
JsonValue AudioConfig(std::vector<JsonValue> list, bool per_app) {
    ombra::Config cfg{};
    JsonValue config = ombra::SerializeConfigFlat(cfg);
    JsonValue sources = JsonValue::MakeArray();
    for (auto& s : list) sources.arr.push_back(std::move(s));
    config.Set("audio.sources", std::move(sources));
    config.Set("audio.per_app_mode", JsonValue::MakeBool(per_app));
    return config;
}
void OpenAudioPage(SettingsScreen& screen, const JsonValue& config) {
    screen.InitSchema(RealSpecs(), &config);
    screen.SetActiveRail(kRailCapture);
    screen.SetActiveSubTab(1);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
}
template <class T> std::shared_ptr<T> ControlOf(const std::shared_ptr<Widget>& w) {
    if (auto row = std::dynamic_pointer_cast<SettingRow>(w))
        for (const auto& c : row->controls)
            if (auto t = std::dynamic_pointer_cast<T>(c)) return t;
    return nullptr;
}
// Opens a card's ⋯ (the fake host records the menu) and picks `label`.
bool PickFromMore(FakeScreenHost& host, const std::shared_ptr<CardContainer>& card, const std::wstring& label) {
    if (!card || card->actions.empty()) return false;
    auto more = std::dynamic_pointer_cast<IconButtonControl>(card->actions[0]);
    if (!more || !more->on_click) return false;
    more->on_click();
    for (size_t i = 0; i < host.dropdown_options.size(); ++i) {
        if (host.dropdown_options[i] != label) continue;
        auto pick = host.dropdown_pick;
        pick(static_cast<int>(i));
        return true;
    }
    return false;
}

class AudioDevicesFakeScreenHost : public FakeScreenHost {
public:
    void RequestAudioDeviceListAsync(std::function<void(std::vector<AudioDeviceEntry>)> on_result) override {
        if (on_result)
            on_result({{"out1", "Speakers", true, false},
                       {"out2", "Headphones", false, false},
                       {"in2", "Headset Mic", false, true},  // the default isn't first: the menu reorders
                       {"in1", "Mic Array", true, true}});
    }
};

class MeterTimerFakeScreenHost : public FakeScreenHost {
public:
    std::vector<bool> timer_calls;
    void SetMeterTimer(bool on) override { timer_calls.push_back(on); }
};
// The level reader factory is process-wide: put it back so other tests see no meters move.
struct LevelReaderScope {
    explicit LevelReaderScope(std::map<std::string, float> peaks) {
        SetLevelReaderFactory([peaks] { return std::make_unique<FixedLevelReader>(peaks); });
    }
    ~LevelReaderScope() { SetLevelReaderFactory(nullptr); }
};
std::shared_ptr<LevelMeter> MeterOf(const std::shared_ptr<SettingRow>& row) {
    return row ? std::dynamic_pointer_cast<LevelMeter>(row->below) : nullptr;
}

TEST_CASE("ui: a level meter lights blocks from -60 dB up to 0, none when off") {
    LevelMeter m;
    CHECK(m.LitBlocks() == 0);
    m.db = -60.0f;
    CHECK(m.LitBlocks() == 0);
    m.db = -57.5f;  // one block's worth
    CHECK(m.LitBlocks() == 1);
    m.db = -12.0f;
    CHECK(m.LitBlocks() == 20);
    m.db = 0.0f;
    CHECK(m.LitBlocks() == LevelMeter::kBlocks);
    m.db = 6.0f;  // gain past full scale stays full
    CHECK(m.LitBlocks() == LevelMeter::kBlocks);
    m.enabled = false;
    CHECK(m.LitBlocks() == 0);
}

TEST_CASE("ui: Audio page meters show each source's level after its gain; an off source stays dark") {
    LevelReaderScope levels({{"desktop", 0.25f}, {"mic", 0.5f}, {"app:discord", 0.25f}});
    MeterTimerFakeScreenHost host;
    SettingsScreen screen(&host);
    JsonValue desktop = AudioSource("desktop", "output_loopback", "all");
    desktop.Set("gain_db", JsonValue::MakeNum(6.0));
    JsonValue mic = AudioSource("mic", "input");
    mic.Set("enabled", JsonValue::MakeBool(false));
    OpenAudioPage(screen, AudioConfig({std::move(desktop), std::move(mic),
                                       AudioSource("app:discord", "output_loopback", "only", "Discord.exe")}, true));
    CHECK(host.timer_calls == std::vector<bool>{true});
    const auto d = MeterOf(screen.AudioRowForTest("desktop"));
    const auto m = MeterOf(screen.AudioRowForTest("mic"));
    const auto a = MeterOf(screen.AudioRowForTest("app:discord"));
    REQUIRE(d);
    REQUIRE(m);
    REQUIRE(a);
    CHECK(d->db == doctest::Approx(PeakToDb(0.25f) + 6.0f));
    CHECK(d->LitBlocks() == 22);
    CHECK(a->LitBlocks() == 20);
    CHECK(m->LitBlocks() == 0);
    // A staged gain edit moves the meter before Save.
    const auto gain = ControlOf<StepperControl>(screen.AudioRowForTest("app:discord"));
    REQUIRE(gain);
    gain->on_change(6.0);
    REQUIRE(MeterOf(screen.AudioRowForTest("app:discord")));
    CHECK(MeterOf(screen.AudioRowForTest("app:discord"))->LitBlocks() == 22);
    // Hidden and shown again on the same page (no rebuild): the meters start again.
    screen.StopMeters();
    CHECK(host.timer_calls == std::vector<bool>{true, false});
    screen.SyncMeters();
    CHECK(host.timer_calls == std::vector<bool>{true, false, true});
    CHECK(MeterOf(screen.AudioRowForTest("desktop"))->LitBlocks() == 22);
    // The meters stop when the page goes.
    host.timer_calls.clear();
    screen.SetActiveSubTab(0);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    CHECK(host.timer_calls == std::vector<bool>{false});
    CHECK_FALSE(screen.OnMeterTick());
}

TEST_CASE("ui: no level reader, no meter timer") {
    MeterTimerFakeScreenHost host;
    SettingsScreen screen(&host);
    OpenAudioPage(screen, AudioConfig({AudioSource("desktop", "output_loopback", "all")}, false));
    CHECK(MeterOf(screen.AudioRowForTest("desktop")) != nullptr);
    CHECK(host.timer_calls.empty());
}

// Simple records Desktop whole whatever is saved (SelectActiveAudioSources), so the page says
// nothing about a Desktop exclusion there; the mic's device applies in both modes.
TEST_CASE("ui: Simple shows only what Simple records") {
    AudioDevicesFakeScreenHost host;
    SettingsScreen screen(&host);
    OpenAudioPage(screen, AudioConfig({AudioSource("desktop", "output_loopback", "all_except", "Discord.exe"),
                                       AudioSource("mic", "input")}, false));
    const auto mic_device = ControlOf<SelectControl>(screen.AudioRowForTest("mic"));
    REQUIRE(mic_device);
    CHECK(mic_device->options.front() == L"Default: Mic Array");
    CHECK(screen.AudioRowForTest("desktop")->help.empty());
    CHECK(ControlOf<SelectControl>(screen.AudioRowForTest("desktop")) != nullptr);  // its menus stay
}

TEST_CASE("ui: Simple mode shows Desktop and Mic tracks; app sources stay hidden and unchanged") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    OpenAudioPage(screen, AudioConfig({AudioSource("desktop", "output_loopback", "all"), AudioSource("mic", "input"),
                                       AudioSource("only_game.exe", "output_loopback", "only", "game.exe")}, false));
    CHECK_FALSE(screen.AudioPerAppModeForTest());
    CHECK(screen.AudioTrackTitlesForTest() == std::vector<std::wstring>{L"Desktop", L"Mic"});
    CHECK(screen.AudioRowForTest("only_game.exe") == nullptr);
    CHECK(screen.StagedAudioFieldForTest("only_game.exe", "target") == "game.exe");
    REQUIRE(screen.AudioRowForTest("mic"));
    CHECK(screen.AudioRowForTest("mic")->title == L"Microphone");
}

TEST_CASE("ui: Audio page: Sources card first, a card per track, Saved audio last; no codec row") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    OpenAudioPage(screen, AudioConfig({AudioSource("desktop", "output_loopback", "all"),
                                       AudioSource("only_League.exe", "output_loopback", "only", "League.exe", "g1"),
                                       AudioSource("only_Discord.exe", "output_loopback", "only", "Discord.exe", "g1")}, true));
    const auto& children = screen.PageChildrenForTest();
    REQUIRE(children.size() >= 4);
    auto lead = std::dynamic_pointer_cast<CardContainer>(children.front());
    REQUIRE(lead);
    CHECK(lead->title == L"Sources");
    REQUIRE(ControlOf<SwitchControl>(lead->rows[0]));
    CHECK(ControlOf<SwitchControl>(lead->rows[0])->on);  // App tracks
    // Named as the saved file names its tracks (AudioTrackName joined in list order).
    CHECK(screen.AudioTrackTitlesForTest() == std::vector<std::wstring>{L"Desktop", L"League + Discord"});
    auto last = std::dynamic_pointer_cast<CardContainer>(children.back());
    REQUIRE(last);
    CHECK(last->title == L"Saved audio");
    std::vector<std::wstring> titles;
    for (const auto& r : last->rows)
        if (auto row = std::dynamic_pointer_cast<SettingRow>(r)) titles.push_back(row->title);
    CHECK(titles == std::vector<std::wstring>{L"Combined track", L"Bitrate"});
}

TEST_CASE("ui: audio_status sets each source's status line in place; an unreported id gets none") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    OpenAudioPage(screen, AudioConfig({AudioSource("desktop", "output_loopback", "all"),
                                       AudioSource("only_Discord.exe", "output_loopback", "only", "Discord.exe"),
                                       AudioSource("only_Riot.exe", "output_loopback", "only", "Riot.exe")}, true));
    CHECK(screen.AudioRowForTest("only_Discord.exe")->note.empty());  // nothing heard yet
    const size_t built = screen.RebuildCountForTest();

    JsonValue resp = JsonValue::MakeObject();
    JsonValue arr  = JsonValue::MakeArray();
    auto entry = [](const char* id, const char* state) {
        JsonValue e = JsonValue::MakeObject();
        e.Set("id", JsonValue::MakeStr(id));
        e.Set("state", JsonValue::MakeStr(state));
        return e;
    };
    arr.arr.push_back(entry("desktop", "quiet"));
    arr.arr.push_back(entry("only_Discord.exe", "live"));
    arr.arr.push_back(entry("only_Riot.exe", "failed"));
    resp.Set("sources", std::move(arr));
    screen.ApplyAudioStatus(&resp);

    CHECK(screen.AudioRowForTest("desktop")->note == L"Quiet");
    CHECK(screen.AudioRowForTest("only_Discord.exe")->note == L"Live");
    CHECK(screen.AudioRowForTest("only_Discord.exe")->note_tone == SettingRow::Tone::Good);
    CHECK(screen.AudioRowForTest("only_Riot.exe")->note_tone == SettingRow::Tone::Error);
    // A status line that appears needs room under the name the page was laid out without: rebuilt.
    CHECK(screen.RebuildCountForTest() == built + 1);

    // Only the text changes: in place, no rebuild.
    const size_t rebuilds = screen.RebuildCountForTest();
    JsonValue quieter = JsonValue::MakeObject();
    JsonValue arr2 = JsonValue::MakeArray();
    arr2.arr.push_back(entry("desktop", "quiet"));
    arr2.arr.push_back(entry("only_Discord.exe", "quiet"));
    arr2.arr.push_back(entry("only_Riot.exe", "failed"));
    quieter.Set("sources", std::move(arr2));
    screen.ApplyAudioStatus(&quieter);
    CHECK(screen.AudioRowForTest("only_Discord.exe")->note == L"Quiet");
    CHECK(screen.RebuildCountForTest() == rebuilds);

    screen.ApplyAudioStatus(nullptr);  // engine unreachable: the line goes, and its room with it
    CHECK(screen.AudioRowForTest("only_Discord.exe")->note.empty());
    CHECK(screen.RebuildCountForTest() == rebuilds + 1);
}

// Mic's menu lists inputs only (Desktop's outputs only); picking a device stages its id, and
// picking the current default stages "default" so the source keeps following the system default.
TEST_CASE("ui: Mic and Desktop each pick from their own direction's devices") {
    AudioDevicesFakeScreenHost host;
    SettingsScreen screen(&host);
    OpenAudioPage(screen, AudioConfig({AudioSource("desktop", "output_loopback"), AudioSource("mic", "input")}, true));

    auto device_of = [&](const char* id) -> std::shared_ptr<SelectControl> {
        auto row = screen.AudioRowForTest(id);
        if (!row) return nullptr;
        std::shared_ptr<SelectControl> last;  // Desktop's first Select is its mode, the device follows
        for (const auto& c : row->controls)
            if (auto sel = std::dynamic_pointer_cast<SelectControl>(c)) last = sel;
        return last;
    };
    auto mic = device_of("mic");
    auto desktop = device_of("desktop");
    REQUIRE(mic);
    REQUIRE(desktop);
    CHECK(mic->options == std::vector<std::wstring>{L"Default: Mic Array", L"Headset Mic"});
    CHECK(mic->selected == 0);
    CHECK(desktop->options == std::vector<std::wstring>{L"Default: Speakers", L"Headphones"});

    mic->on_change(1);
    CHECK(screen.StagedAudioFieldForTest("mic", "device") == "in2");
    CHECK(screen.StagedAudioFieldForTest("desktop", "device") == "default");
    CHECK(screen.AudioSourcesDirtyForTest());

    mic = device_of("mic");  // the staged edit rebuilt the page
    REQUIRE(mic);
    CHECK(mic->selected == 1);
    mic->on_change(0);
    CHECK(screen.StagedAudioFieldForTest("mic", "device") == "default");
}

// The page materializes Desktop when audio.sources is absent; that alone, or an edit undone, is
// not a change (it used to keep the Save bar up for good).
TEST_CASE("ui: Audio with no audio.sources in config: an undone edit leaves staging") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    OpenAudioPage(screen, DefaultConfigJson());
    CHECK_FALSE(screen.HasPendingChangesForTest());
    auto sw = ControlOf<SwitchControl>(screen.AudioRowForTest("desktop"));
    REQUIRE(sw);
    sw->on_change(false);
    CHECK(screen.AudioSourcesDirtyForTest());
    sw = ControlOf<SwitchControl>(screen.AudioRowForTest("desktop"));
    REQUIRE(sw);
    sw->on_change(true);
    CHECK_FALSE(screen.AudioSourcesDirtyForTest());
    CHECK_FALSE(screen.HasPendingChangesForTest());
}

TEST_CASE("ui: a track's more menu mixes it into another and splits it back") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    OpenAudioPage(screen, AudioConfig({AudioSource("desktop", "output_loopback", "all"), AudioSource("mic", "input")}, false));
    REQUIRE(PickFromMore(host, screen.AudioTrackCardForTest("mic"), L"Mix with Desktop"));
    CHECK(screen.AudioTrackTitlesForTest() == std::vector<std::wstring>{L"Desktop + Mic"});
    CHECK(screen.StagedAudioFieldForTest("mic", "group_id") == screen.StagedAudioFieldForTest("desktop", "group_id"));
    REQUIRE(PickFromMore(host, screen.AudioTrackCardForTest("desktop"), L"Split into separate tracks"));
    CHECK(screen.AudioTrackTitlesForTest() == std::vector<std::wstring>{L"Desktop", L"Mic"});
}

TEST_CASE("ui: dragging a source by its grip mixes it into the track it's dropped on, or out to its own") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    OpenAudioPage(screen, AudioConfig({AudioSource("desktop", "output_loopback", "all"),
                                       AudioSource("only_League.exe", "output_loopback", "only", "League.exe", "g1"),
                                       AudioSource("only_Discord.exe", "output_loopback", "only", "Discord.exe", "g1")}, true));
    auto center = [](const Rect& r) { return Point{(r.left + r.right) * 0.5f, (r.top + r.bottom) * 0.5f}; };
    auto grip_down = [&](const char* id) {
        auto row = screen.AudioRowForTest(id);
        REQUIRE(row);
        screen.OnMouseDown(center(row->GripRect()));
    };

    // Discord onto Desktop: the slot appears below the tracks, Desktop's card lights up.
    grip_down("only_Discord.exe");
    REQUIRE(screen.DraggingAudioForTest());
    CHECK(screen.AudioRowForTest("only_Discord.exe")->lifted);
    REQUIRE(screen.AudioDropSlotForTest());
    auto desktop_card = screen.AudioTrackCardForTest("desktop");
    REQUIRE(desktop_card);
    screen.OnMouseMove(center(desktop_card->bounds));
    CHECK(desktop_card->drop_target);
    screen.OnMouseUp(center(desktop_card->bounds));
    CHECK_FALSE(screen.DraggingAudioForTest());
    CHECK(screen.AudioTrackTitlesForTest() == std::vector<std::wstring>{L"Desktop + Discord", L"League"});
    CHECK(screen.AudioDropSlotForTest() == nullptr);

    // Back out onto the slot: its own track again.
    grip_down("only_Discord.exe");
    auto slot = screen.AudioDropSlotForTest();
    REQUIRE(slot);
    screen.OnMouseMove(center(slot->bounds));
    CHECK(slot->active);
    screen.OnMouseUp(center(slot->bounds));
    CHECK(screen.AudioTrackTitlesForTest() == std::vector<std::wstring>{L"Desktop", L"League", L"Discord"});

    // A source alone on its track has nowhere new to go; a drop on nothing changes nothing.
    grip_down("only_Discord.exe");
    CHECK(screen.AudioDropSlotForTest() == nullptr);
    screen.OnMouseUp(Point{1, 1});
    CHECK(screen.AudioTrackTitlesForTest() == std::vector<std::wstring>{L"Desktop", L"League", L"Discord"});
}

class PlayingAppsHost : public FakeScreenHost {
public:
    void RequestAudioSessionListAsync(std::function<void(std::vector<AudioSessionEntry>)> on_result) override {
        if (!on_result) return;
        AudioSessionEntry chrome, vlc;
        chrome.name = "chrome.exe";
        chrome.display_name = "Google Chrome";
        vlc.name = "vlc.exe";
        vlc.display_name = "VLC";
        on_result({chrome, vlc});
    }
};

// "Own track" leaves the app out of Desktop, one app at a time (process loopback excludes one tree);
// removing that track gives Desktop it back.
TEST_CASE("ui: Playing now: Own track excludes it from Desktop once; removing the track clears it") {
    PlayingAppsHost host;
    SettingsScreen screen(&host);
    OpenAudioPage(screen, AudioConfig({AudioSource("desktop", "output_loopback", "all", "")}, true));
    auto own_of = [&](const char* id) -> std::shared_ptr<ButtonControl> {
        auto row = screen.AudioRowForTest(id);
        return row ? ControlOf<ButtonControl>(row) : nullptr;
    };
    REQUIRE(own_of("live:chrome.exe"));
    own_of("live:chrome.exe")->on_click();
    CHECK(screen.StagedAudioFieldForTest("desktop", "mode") == "all_except");
    CHECK(screen.StagedAudioFieldForTest("desktop", "target") == "chrome.exe");
    CHECK(screen.AudioRowForTest("live:chrome.exe") == nullptr);  // a track now
    REQUIRE(screen.AudioRowForTest("only_chrome.exe"));
    REQUIRE(own_of("live:vlc.exe"));
    CHECK_FALSE(own_of("live:vlc.exe")->enabled);  // Desktop already leaves one out

    // Edit list puts a remove button on Chrome's row; removing it gives Desktop all its audio back.
    REQUIRE(PickFromMore(host, std::dynamic_pointer_cast<CardContainer>(screen.PageChildrenForTest().front()), L"Edit list"));
    auto remove = ControlOf<IconButtonControl>(screen.AudioRowForTest("only_chrome.exe"));
    REQUIRE(remove);
    CHECK(ControlOf<IconButtonControl>(screen.AudioRowForTest("desktop")) == nullptr);  // Desktop stays
    remove->on_click();
    CHECK(screen.StagedAudioFieldForTest("desktop", "mode") == "all");
    CHECK(screen.StagedAudioFieldForTest("desktop", "target").empty());
    CHECK_FALSE(screen.AudioSourcesDirtyForTest());
}

TEST_CASE("ui: staged audio gain is dirty until saved, restored on discard") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailCapture);
    screen.SetActiveSubTab(1);  // populates audio_sources_ui_ via BuildAudioSourceRows
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    const double committed_before = screen.CommittedDesktopGainForTest();
    CHECK_FALSE(screen.AudioSourcesDirtyForTest());

    screen.StageAudioGainForTest(-6.0);
    CHECK(screen.AudioSourcesDirtyForTest());
    CHECK(screen.CommittedDesktopGainForTest() == committed_before);  // staged, not yet committed

    screen.DiscardAudioSourcesForTest();
    CHECK_FALSE(screen.AudioSourcesDirtyForTest());
    CHECK(screen.CommittedDesktopGainForTest() == committed_before);
}

// An edit put back to the saved value by hand drops out of staging, and the
// Save bar goes with the last one.
TEST_CASE("ui: an edit set back to the saved value leaves staging") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    auto config = DefaultConfigJson();
    ombra::JsonValue desktop = ombra::JsonValue::MakeObject();
    desktop.Set("id", ombra::JsonValue::MakeStr("desktop"));
    desktop.Set("kind", ombra::JsonValue::MakeStr("output_loopback"));
    desktop.Set("device", ombra::JsonValue::MakeStr("default"));
    desktop.Set("mode", ombra::JsonValue::MakeStr("all"));
    desktop.Set("target", ombra::JsonValue::MakeStr(""));
    desktop.Set("enabled", ombra::JsonValue::MakeBool(true));
    desktop.Set("gain_db", ombra::JsonValue::MakeNum(0.0));
    ombra::JsonValue sources = ombra::JsonValue::MakeArray();
    sources.arr.push_back(desktop);
    config.Set("audio.sources", sources);
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailCapture);
    screen.SetActiveSubTab(1);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    SUBCASE("field") {
        const auto* saved = config.Find("buffer.seconds");
        REQUIRE(saved);
        const ombra::JsonValue original = *saved;
        const auto* cursor = config.Find("capture.capture_cursor");
        REQUIRE(cursor);
        screen.ApplySettingChangeForTest("buffer.seconds", ombra::JsonValue::MakeNum(original.num + 30));
        screen.ApplySettingChangeForTest("capture.capture_cursor", ombra::JsonValue::MakeBool(!cursor->b));
        CHECK(screen.HasPendingChangesForTest());
        screen.ApplySettingChangeForTest("buffer.seconds", original);
        CHECK(screen.StagedValueForTest("buffer.seconds") == nullptr);
        CHECK(screen.HasPendingChangesForTest());  // the other edit still stands
        screen.ApplySettingChangeForTest("capture.capture_cursor", *cursor);
        CHECK_FALSE(screen.HasPendingChangesForTest());
    }
    SUBCASE("audio") {
        screen.StageAudioGainForTest(-6.0);
        CHECK(screen.AudioSourcesDirtyForTest());
        screen.StageAudioGainForTest(0.0);
        CHECK_FALSE(screen.AudioSourcesDirtyForTest());
        CHECK_FALSE(screen.HasPendingChangesForTest());
    }
}

// BuildAudioSourceRows' materialized-default
// entry (screens.cpp, hit when audio.sources is absent from config, same as DefaultConfigJson()
// here) used to stamp a "track" key into the synthesized source -- the field that caused the
// Code.exe/Discord.exe collision (config.h's AudioSourceSpec comment);
// this confirms the UI no longer writes it, not just that nothing reads it.
TEST_CASE("ui: BuildAudioSourceRows' default source carries no legacy \"track\" key") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailCapture);
    screen.SetActiveSubTab(1);  // populates audio_sources_ui_ via BuildAudioSourceRows
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    CHECK_FALSE(screen.AudioSourceHasKeyForTest(0, "track"));
}

TEST_CASE("ui: ApplySettingChange stages, not commits, until SaveAll") {
    // Settings Save/Discard bar: a field edit used to reach the engine
    // immediately (ApplySettingChange's own RequestSetConfigAsync call). It now only stages into
    // pending_changes_ -- no pipe call, current_config_ untouched -- until SaveAll() commits every
    // staged key as one batch.
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailAdvanced);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    const int set_config_calls_before = host.pipe.counts["set_config"];
    screen.ApplySettingChangeForTest("capture.capture_cursor", JsonValue::MakeBool(false));

    CHECK(host.pipe.counts["set_config"] == set_config_calls_before);  // no round trip at edit time
    CHECK(screen.HasPendingChangesForTest());
    {
        const auto* v = screen.CurrentConfigValueForTest("capture.capture_cursor");
        REQUIRE(v != nullptr);
        CHECK(v->b);  // still the old (true) value -- not yet saved
    }

    screen.SaveAllForTest();

    CHECK(host.pipe.counts["set_config"] == set_config_calls_before + 1);  // exactly one batch commit
    CHECK_FALSE(screen.HasPendingChangesForTest());
    const auto* v = screen.CurrentConfigValueForTest("capture.capture_cursor");
    REQUIRE(v != nullptr);
    CHECK(v->type == JsonValue::Type::Bool);
    CHECK_FALSE(v->b);
}

TEST_CASE("ui: Diagnostics' sharing tiles and Detailed logging stage their keys") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailAdvanced);
    screen.SetActiveSubTab(1);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    auto slider = std::dynamic_pointer_cast<LevelTilesControl>(screen.ControlForTest("diagnostics.sharing"));
    REQUIRE(slider);
    CHECK(slider->selected == 1);  // Error reports, the schema default
    slider->focused = true;
    CHECK(slider->OnKeyDown(VK_LEFT));
    const JsonValue* staged = screen.StagedValueForTest("diagnostics.sharing");
    REQUIRE(staged);
    CHECK(staged->str == "off");
    auto sw = std::dynamic_pointer_cast<SwitchControl>(screen.ControlForTest("log.level"));
    REQUIRE(sw);
    CHECK_FALSE(sw->on);
    sw->focused = true;
    sw->OnKeyDown(VK_SPACE);
    staged = screen.StagedValueForTest("log.level");
    REQUIRE(staged);
    CHECK(staged->str == "debug");
}

namespace {
// Holds preview replies until the test flushes them, and answers with its own bitrate, so the
// derived-bitrate sync can be driven through both orderings.
class BitrateSyncHost : public FakeScreenHost {
public:
    std::vector<JsonValue> sent;
    std::vector<std::function<void()>> held;
    void RequestPreviewAsync(const JsonValue& config,
                             std::function<void(std::optional<JsonValue>, std::optional<JsonValue>)> on_result) override {
        sent.push_back(config);
        held.push_back([on_result]() {
            JsonValue resp = JsonValue::MakeObject();
            resp.Set("bitrate_kbps", JsonValue::MakeNum(31337.0));
            if (on_result) on_result(resp, std::nullopt);
        });
    }
    void Flush() {
        auto h = std::move(held);
        held.clear();
        for (auto& f : h) f();
    }
};
}  // namespace

TEST_CASE("ui: a quality preset pick stages at once and stages the engine's derived bitrate on reply") {
    BitrateSyncHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailShortcuts);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    host.sent.clear();
    host.held.clear();
    host.pipe.counts.clear();
    screen.ChoosePresetForTest("encode.quality_preset", "ultra");
    CHECK(host.pipe.counts["preview_config"] == 0);  // nothing blocking went over the pipe
    REQUIRE(host.sent.size() >= 1);
    // The request that carries the sync is the one without a bitrate; FetchPreviewAsync's own
    // request (the whole staged config) may be in `sent` too.
    const bool any_without_bitrate = std::any_of(host.sent.begin(), host.sent.end(), [](const JsonValue& c) {
        const auto* p = c.Find("encode.quality_preset");
        return !c.Find("encode.bitrate_kbps") && p && p->str == "ultra";
    });
    CHECK(any_without_bitrate);

    host.Flush();
    screen.SaveAllForTest();
    const auto* br = screen.CurrentConfigValueForTest("encode.bitrate_kbps");
    REQUIRE(br != nullptr);
    CHECK(br->num == doctest::Approx(31337.0));
    const auto* preset = screen.CurrentConfigValueForTest("encode.quality_preset");
    REQUIRE(preset != nullptr);
    CHECK(preset->str == "ultra");
}

TEST_CASE("ui: a resolution pick under a preset asks for the derived bitrate and confirms as a realloc") {
    BitrateSyncHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailReplay);
    screen.SetActiveSubTab(0);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    host.sent.clear();
    host.held.clear();
    screen.ChoosePresetForTest("capture.resolution", "1080p");
    const bool asked = std::any_of(host.sent.begin(), host.sent.end(), [](const JsonValue& c) {
        const auto* r = c.Find("capture.resolution");
        return !c.Find("encode.bitrate_kbps") && r && r->str == "1080p";
    });
    CHECK(asked);
    CHECK(screen.PendingWorstApplyForTest() == ApplyKind::Realloc);

    host.Flush();
    screen.SaveAllForTest();
    const auto* br = screen.CurrentConfigValueForTest("encode.bitrate_kbps");
    REQUIRE(br != nullptr);
    CHECK(br->num == doctest::Approx(31337.0));
}

TEST_CASE("ui: a derived bitrate reply is dropped after Discard or a switch to custom") {
    for (const bool via_discard : {true, false}) {
        CAPTURE(via_discard);
        BitrateSyncHost host;
        SettingsScreen screen(&host);
        const auto specs = RealSpecs();
        const auto config = DefaultConfigJson();
        screen.InitSchema(specs, &config);
        screen.SetActiveRail(kRailShortcuts);
        screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
        const double before = config.Find("encode.bitrate_kbps")->num;

        screen.ChoosePresetForTest("encode.quality_preset", "ultra");
        if (via_discard) screen.DiscardAllForTest();
        else screen.ChoosePresetForTest("encode.quality_preset", "custom");
        host.Flush();
        screen.SaveAllForTest();

        const auto* br = screen.CurrentConfigValueForTest("encode.bitrate_kbps");
        REQUIRE(br != nullptr);
        CHECK(br->num == doctest::Approx(before));
    }
}

TEST_CASE("ui: the memory card's engine baseline subtracts what the rings hold, not their full size") {
    // Rings commit as footage arrives: 20 s into a 100 MB ring, private bytes are 160 MB of which the
    // rings hold 30. Subtracting the full 101 MB left the engine at 59 MB (and at 0 right after a
    // start or a disarm's release).
    class HeldHost : public FakeScreenHost {
    public:
        bool report_held = true;
        void RequestPreviewAsync(const JsonValue&,
                                 std::function<void(std::optional<JsonValue>, std::optional<JsonValue>)> on_result) override {
            constexpr double kMb = 1024.0 * 1024.0;
            JsonValue mem = JsonValue::MakeObject();
            mem.Set("video_pipelines", JsonValue::MakeNum(1));
            mem.Set("audio_sources", JsonValue::MakeNum(1));
            mem.Set("video_capacity_bytes", JsonValue::MakeNum(100.0 * kMb));
            mem.Set("video_overshoot_bytes", JsonValue::MakeNum(0));
            mem.Set("audio_capacity_bytes", JsonValue::MakeNum(1.0 * kMb));
            mem.Set("audio_overshoot_bytes", JsonValue::MakeNum(0));
            if (report_held) {
                mem.Set("video_committed_bytes", JsonValue::MakeNum(28.0 * kMb));
                mem.Set("audio_committed_bytes", JsonValue::MakeNum(2.0 * kMb));
            }
            JsonValue status = JsonValue::MakeObject();
            status.Set("memory", std::move(mem));
            status.Set("rss_private_mb", JsonValue::MakeNum(160));
            if (on_result) on_result(JsonValue::MakeObject(), status);
        }
    };
    constexpr double kMb = 1024.0 * 1024.0;
    HeldHost host;
    SettingsScreen screen(&host);
    const auto config = DefaultConfigJson();
    screen.InitSchema(RealSpecs(), &config);
    screen.FetchPreviewAsync();
    {
        const MemoryCardData& d = screen.MemoryCardDataForTest();
        REQUIRE(d.valid);
        CHECK(d.video_bytes == doctest::Approx(28.0 * kMb));
        CHECK(d.video_max_bytes == doctest::Approx(100.0 * kMb));
        CHECK(d.engine_bytes == doctest::Approx(130.0 * kMb));
        CHECK(d.TotalBytes() == doctest::Approx(160.0 * kMb));
        CHECK(d.MaxBytes() == doctest::Approx(231.0 * kMb));
    }
    // An engine that doesn't report it: the old assumption, full rings.
    host.report_held = false;
    screen.FetchPreviewAsync();
    const MemoryCardData& d = screen.MemoryCardDataForTest();
    CHECK(d.video_bytes == doctest::Approx(100.0 * kMb));
    CHECK(d.engine_bytes == doctest::Approx(59.0 * kMb));
}

TEST_CASE("ui: an older preview reply landing last doesn't overwrite After Save") {
    // Replies to FetchPreviewAsync come back on separate worker threads in any order.
    class ReorderHost : public FakeScreenHost {
    public:
        std::vector<std::function<void()>> held;
        void RequestPreviewAsync(const JsonValue& config,
                                 std::function<void(std::optional<JsonValue>, std::optional<JsonValue>)> on_result) override {
            const auto* br = config.Find("encode.bitrate_kbps");
            const double video = (br && br->type == JsonValue::Type::Number ? br->num : 0.0) * 10000.0;
            held.push_back([on_result, video]() {
                JsonValue resp = JsonValue::MakeObject();
                resp.Set("video_ring_total_bytes", JsonValue::MakeNum(video));
                resp.Set("audio_ring_total_bytes", JsonValue::MakeNum(1024.0 * 1024.0));
                JsonValue mem = JsonValue::MakeObject();
                mem.Set("video_pipelines", JsonValue::MakeNum(1));
                mem.Set("audio_sources", JsonValue::MakeNum(1));
                mem.Set("video_capacity_bytes", JsonValue::MakeNum(100.0 * 1024 * 1024));
                mem.Set("video_overshoot_bytes", JsonValue::MakeNum(0));
                mem.Set("audio_capacity_bytes", JsonValue::MakeNum(1024.0 * 1024.0));
                mem.Set("audio_overshoot_bytes", JsonValue::MakeNum(0));
                JsonValue status = JsonValue::MakeObject();
                status.Set("memory", std::move(mem));
                status.Set("rss_private_mb", JsonValue::MakeNum(300));
                if (on_result) on_result(resp, status);
            });
        }
    };
    ReorderHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailReplay);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    host.held.clear();

    screen.ApplySettingChangeForTest("encode.bitrate_kbps", JsonValue::MakeNum(10000));
    screen.ApplySettingChangeForTest("encode.bitrate_kbps", JsonValue::MakeNum(20000));
    REQUIRE(host.held.size() >= 2);
    for (auto it = host.held.rbegin(); it != host.held.rend(); ++it) (*it)();  // newest first

    const MemoryCardData& d = screen.MemoryCardDataForTest();
    REQUIRE(d.has_projection);
    CHECK(d.proj_video_bytes == doctest::Approx(20000.0 * 10000.0));
}

TEST_CASE("ui: DiscardAll reverts a staged edit without ever calling set_config") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailAdvanced);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    const int set_config_calls_before = host.pipe.counts["set_config"];
    screen.ApplySettingChangeForTest("capture.capture_cursor", JsonValue::MakeBool(false));
    REQUIRE(screen.HasPendingChangesForTest());

    screen.DiscardAllForTest();

    CHECK(host.pipe.counts["set_config"] == set_config_calls_before);  // never reached the engine
    CHECK_FALSE(screen.HasPendingChangesForTest());
    const auto* v = screen.CurrentConfigValueForTest("capture.capture_cursor");
    REQUIRE(v != nullptr);
    CHECK(v->b);  // reverted to the original value
}

TEST_CASE("ui: SaveAll shows one Realloc confirm modal for a batch, not one per key") {
    // buffer.seconds is Realloc-kind, capture.capture_cursor is Free -- staging both and saving
    // together must confirm exactly once for the whole batch (SettingsScreen::pending_worst_apply_),
    // not once per Realloc key touched.
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailReplay);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    screen.ApplySettingChangeForTest("capture.capture_cursor", JsonValue::MakeBool(false));  // Free
    screen.ApplySettingChangeForTest("buffer.seconds", JsonValue::MakeNum(90.0));             // Realloc
    CHECK(host.modal_count == 0);  // no modal at stage time either

    screen.SaveAllForTest();

    CHECK(host.modal_count == 1);
    const auto* cursor_v = screen.CurrentConfigValueForTest("capture.capture_cursor");
    const auto* buf_v = screen.CurrentConfigValueForTest("buffer.seconds");
    REQUIRE(cursor_v != nullptr);
    REQUIRE(buf_v != nullptr);
    CHECK_FALSE(cursor_v->b);
    CHECK(buf_v->num == 90.0);
}

TEST_CASE("ui: an older set_config reply can't stomp a newer one to the same key") {
    // The out-of-order hazard the async conversion introduced survives the move to
    // staged batches: two SaveAll() calls for an overlapping key can still have their replies land
    // out of order if the first is still in flight when the user stages another edit and saves
    // again. defer_set_config_replies lets this test hold both requests' replies and flush them out
    // of order to actually exercise set_config_seq_by_key_ (screens.h), not just reason about it.
    FakeScreenHost host;
    host.defer_set_config_replies = true;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailReplay);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    // buffer.seconds defaults to 60 (config.h) -- both requests below use values that differ from
    // the default and from each other, so which one (if either) actually landed is unambiguous.
    screen.ApplySettingChangeForTest("buffer.seconds", JsonValue::MakeNum(90.0));
    screen.SaveAllForTest();  // fires request 1 (my_seq=1), reply deferred
    // A newer edit staged (and saved) while request 1 is still outstanding -- pending_changes_ still
    // holds "buffer.seconds" (SaveAll only erases a key from it once its own reply lands ok), so this
    // just overwrites the staged value before the second SaveAll picks it up.
    screen.ApplySettingChangeForTest("buffer.seconds", JsonValue::MakeNum(150.0));
    screen.SaveAllForTest();  // fires request 2 (my_seq=2), reply deferred
    REQUIRE(host.pending_set_config_replies.size() == 2);

    // Flush the OLDER request's reply first (the out-of-order case) -- it must not apply, because a
    // newer request for the same key was already issued before this reply landed.
    host.pending_set_config_replies[0]();
    {
        const auto* v = screen.CurrentConfigValueForTest("buffer.seconds");
        REQUIRE(v != nullptr);
        CHECK(v->num == 60.0);  // still the default -- the stale 90 must not have been applied
    }

    // Now the newer request's reply lands -- it must apply.
    host.pending_set_config_replies[1]();
    {
        const auto* v = screen.CurrentConfigValueForTest("buffer.seconds");
        REQUIRE(v != nullptr);
        CHECK(v->num == 150.0);
    }
}

TEST_CASE("ui: a newer staged audio edit isn't marked saved by an older Save's reply") {
    // Same out-of-order hazard as the set_config test above, but for SaveAudioSources'
    // audio_sources_dirty_ flag specifically (screens.h's audio_sources_generation_ comment): the
    // old synchronous Save meant no further edit could be staged while it was in flight, so clearing
    // the flag on reply always matched "what just got saved is exactly the current staged state."
    FakeScreenHost host;
    host.defer_set_config_replies = true;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailCapture);
    screen.SetActiveSubTab(1);  // Audio -- populates audio_sources_ui_ via BuildAudioSourceRows
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    screen.StageAudioGainForTest(-6.0);
    CHECK(screen.AudioSourcesDirtyForTest());
    screen.SaveAudioSourcesForTest();  // request queued, not yet resolved (defer_set_config_replies)
    REQUIRE(host.pending_set_config_replies.size() == 1);

    // A second edit lands while the Save above is still in flight.
    screen.StageAudioGainForTest(-9.0);
    CHECK(screen.AudioSourcesDirtyForTest());

    // The first Save's reply now lands -- it must NOT clear the dirty flag, because a newer edit
    // was staged after it was issued and hasn't been saved yet.
    host.pending_set_config_replies[0]();
    CHECK(screen.AudioSourcesDirtyForTest());
}

TEST_CASE("ui: Home's Buffer toggle goes through RequestAsync and rolls back only on a failed reply") {
    struct ArmHost : FakeScreenHost {
        bool accept = false;
        void RequestAsync(JsonValue req, uint32_t, std::function<void(std::optional<JsonValue>)> cb) override {
            const JsonValue* t = req.Find("type");
            REQUIRE(t);
            CHECK(t->str == "set_armed");
            JsonValue resp = JsonValue::MakeObject();
            resp.Set("ok", JsonValue::MakeBool(accept));
            if (cb) cb(resp);
        }
    } host;
    HomeScreen screen(&host);
    screen.ClickBufferToggleForTest(false);
    CHECK(screen.BufferToggleCheckedForTest());  // rejected: back to armed

    host.accept = true;
    screen.ClickBufferToggleForTest(false);
    CHECK_FALSE(screen.BufferToggleCheckedForTest());
    host.accept = false;
    screen.ClickBufferToggleForTest(true);
    CHECK_FALSE(screen.BufferToggleCheckedForTest());  // rejected: back to the last accepted state
}

TEST_CASE("ui: Home's Instant Replay tile says Off while switched off, not what it keeps") {
    FakeScreenHost host;
    HomeScreen screen(&host);
    JsonValue cfg = JsonValue::MakeObject();
    cfg.Set("buffer.seconds", JsonValue::MakeNum(60));
    JsonValue config = JsonValue::MakeObject();
    config.Set("config", std::move(cfg));
    JsonValue status = JsonValue::MakeObject();
    status.Set("enabled", JsonValue::MakeBool(true));
    status.Set("armed", JsonValue::MakeBool(true));
    screen.UpdateState(&status, &config);
    CHECK(screen.ReplayDetailForTest() == L"Last 60 s ready");
    status.Set("enabled", JsonValue::MakeBool(false));
    status.Set("armed", JsonValue::MakeBool(false));
    screen.UpdateState(&status, nullptr);
    CHECK(screen.ReplayDetailForTest() == L"Off");
    CHECK_FALSE(screen.BufferToggleCheckedForTest());
}

TEST_CASE("ui: Home keeps the replay ready with one display down, and a recording says what it misses") {
    FakeScreenHost host;
    HomeScreen screen(&host);
    JsonValue cfg = JsonValue::MakeObject();
    cfg.Set("buffer.seconds", JsonValue::MakeNum(60));
    JsonValue config = JsonValue::MakeObject();
    config.Set("config", std::move(cfg));
    JsonValue mine = JsonValue::MakeObject();
    mine.Set("recording", JsonValue::MakeNum(1));
    mine.Set("seconds", JsonValue::MakeNum(10));
    const auto update = [&](const ombra::DisplaysDown& down) {
        JsonValue status = JsonValue::MakeObject();
        status.Set("enabled", JsonValue::MakeBool(true));
        status.Set("armed", JsonValue::MakeBool(true));
        status.Set("my_recording", mine);
        JsonValue conditions = JsonValue::MakeArray();
        if (down.Any()) {
            JsonValue c = JsonValue::MakeObject();
            c.Set("kind", JsonValue::MakeStr("recording_down"));
            if (down.Partial()) c.Set("displays", ombra::DisplaysDownToJson(down));
            conditions.arr.push_back(std::move(c));
        }
        status.Set("conditions", std::move(conditions));
        screen.UpdateState(&status, &config);
        screen.UpdateRecording(status, GetTickCount64() + 1);
    };
    update({});
    const std::wstring healthy = screen.RecordTileForTest().detail;
    update({1, 2, 2, false});
    CHECK(screen.ReplayDetailForTest() == L"Last 60 s ready");
    CHECK(screen.RecordTileForTest().detail == L"No picture from Display 2");
    CHECK(screen.RecordTileForTest().detail_warn);
    update({2, 2, 0, false});
    CHECK(screen.RecordTileForTest().detail == L"No picture right now");
    update({});
    CHECK(screen.RecordTileForTest().detail == healthy);
}

TEST_CASE("ui: a recording's time formats as m:ss, then h:mm:ss, and ticks on locally") {
    CHECK(FormatElapsed(0) == L"0:00");
    CHECK(FormatElapsed(40.9) == L"0:40");
    CHECK(FormatElapsed(754) == L"12:34");
    CHECK(FormatElapsed(3725) == L"1:02:05");
    CHECK(FormatElapsed(-3) == L"0:00");
    LiveElapsed live;
    CHECK(live.Seconds(5000) == 0.0);
    live.Report(10, 100000);
    CHECK(live.Seconds(101500) == doctest::Approx(11.5));
    live.Report(11, 101400);  // 0.1 s off: the local count stands
    CHECK(live.Seconds(102000) == doctest::Approx(12.0));
    live.Report(30, 102000);  // far off: the engine's time wins
    CHECK(live.Seconds(102000) == doctest::Approx(30.0));
    LiveElapsed early;  // a time longer than the tick count (a freshly booted runner)
    early.Report(754, 5000);
    CHECK(early.Seconds(5000) == doctest::Approx(754.0));
}

TEST_CASE("ui: Home's Record tile starts from now or seconds back, and shows the user's recording") {
    struct RecHost : FakeScreenHost {
        std::vector<JsonValue> sent;
        bool ok = true;
        int polls = 0;
        void RefreshStatusNow() override { ++polls; }
        void RequestAsync(JsonValue req, uint32_t, std::function<void(std::optional<JsonValue>)> cb) override {
            sent.push_back(req);
            JsonValue resp = JsonValue::MakeObject();
            resp.Set("ok", JsonValue::MakeBool(ok));
            if (!ok) resp.Set("error", JsonValue::MakeStr("no disk"));
            if (cb) cb(resp);
        }
    } host;
    HomeScreen screen(&host);
    JsonValue cfg = JsonValue::MakeObject();
    cfg.Set("buffer.seconds", JsonValue::MakeNum(20));
    cfg.Set("hotkeys.toggle_record", JsonValue::MakeStr("Alt+F9"));
    JsonValue config = JsonValue::MakeObject();
    config.Set("config", std::move(cfg));
    JsonValue status = JsonValue::MakeObject();
    status.Set("enabled", JsonValue::MakeBool(true));
    status.Set("armed", JsonValue::MakeBool(true));
    screen.UpdateState(&status, &config);
    REQUIRE(host.sent.size() == 1);
    CHECK(host.sent[0].Find("type")->str == "update_status");  // Home's look for a newer release
    host.sent.clear();

    RecordTileControl& tile = screen.RecordTileForTest();
    CHECK_FALSE(tile.recording);
    CHECK(tile.stop_keys == L"Alt+F9");
    REQUIRE(tile.from.options.size() == 2);
    CHECK(tile.from.options[1] == L"20 s ago");  // never further back than the replay holds
    CHECK(tile.detail == L"Click to start");
    tile.from.on_change(1);
    CHECK(screen.RecordTileForTest().detail == L"Starts 20 s back");
    // The pick is remembered in config, which the Record hotkey reads too.
    REQUIRE(host.sent.size() == 1);
    CHECK(host.sent[0].Find("type")->str == "set_config");
    REQUIRE(host.sent[0].Find("config"));
    REQUIRE(host.sent[0].Find("config")->Find("record.start_back"));
    CHECK(host.sent[0].Find("config")->Find("record.start_back")->b);
    host.sent.clear();

    tile.on_click();
    REQUIRE(host.sent.size() == 1);
    CHECK(host.sent[0].Find("type")->str == "my_record_start");
    REQUIRE(host.sent[0].Find("before"));
    CHECK(host.sent[0].Find("before")->num == 20);
    CHECK(host.polls == 1);
    CHECK(screen.RecordTileForTest().recording);  // shown before the next status
    CHECK(screen.RecordTileForTest().detail == L"Checking the space left");

    // A status asked before the click doesn't undo it.
    screen.UpdateRecording(status, 1);
    CHECK(screen.RecordTileForTest().recording);

    JsonValue mine = JsonValue::MakeObject();
    mine.Set("recording", JsonValue::MakeNum(1));
    mine.Set("seconds", JsonValue::MakeNum(754));
    mine.Set("seconds_left", JsonValue::MakeNum(3 * 3600 + 600));
    status.Set("my_recording", mine);
    screen.UpdateRecording(status, GetTickCount64() + 1);
    CHECK(screen.RecordTileForTest().title == L"12:34");
    CHECK(screen.RecordTileForTest().detail == L"3 h 10 min of space left");
    CHECK_FALSE(screen.RecordTileForTest().detail_warn);
    mine.Set("seconds_left", JsonValue::MakeNum(480));
    status.Set("my_recording", mine);
    screen.UpdateRecording(status, GetTickCount64() + 1);
    CHECK(screen.RecordTileForTest().detail == L"8 min of space left");
    CHECK(screen.RecordTileForTest().detail_warn);

    tile.on_click();
    REQUIRE(host.sent.size() == 2);
    CHECK(host.sent[1].Find("type")->str == "my_record_stop");
    CHECK_FALSE(screen.RecordTileForTest().recording);

    // Instant Replay off: nothing to start from, so the pick shows Now and isn't sent.
    status.Set("my_recording", JsonValue{});
    status.Set("armed", JsonValue::MakeBool(false));
    screen.UpdateState(&status, nullptr);
    CHECK_FALSE(screen.RecordTileForTest().from.enabled);
    CHECK(screen.RecordTileForTest().from.selected == 0);
    CHECK(screen.RecordTileForTest().detail == L"Click to start");
    host.ok = false;
    tile.on_click();
    REQUIRE(host.sent.size() == 3);
    CHECK_FALSE(host.sent[2].Find("before"));
    CHECK(host.modal_count == 1);  // the engine's reason, in a modal
    CHECK_FALSE(screen.RecordTileForTest().recording);
    status.Set("armed", JsonValue::MakeBool(true));
    screen.UpdateState(&status, nullptr);
    CHECK(screen.RecordTileForTest().from.selected == 1);  // the pick came back with the replay

    // Recording is down: nothing new is held, so it starts now and says why.
    const auto with_down = [&](const ombra::DisplaysDown& down) {
        JsonValue conditions = JsonValue::MakeArray();
        if (down.Any()) {
            JsonValue c = JsonValue::MakeObject();
            c.Set("kind", JsonValue::MakeStr("recording_down"));
            if (down.Partial()) c.Set("displays", ombra::DisplaysDownToJson(down));
            conditions.arr.push_back(std::move(c));
        }
        status.Set("conditions", std::move(conditions));
        screen.UpdateState(&status, nullptr);
    };
    with_down({2, 2, 0, false});
    CHECK_FALSE(screen.RecordTileForTest().from.enabled);
    CHECK(screen.RecordTileForTest().from.selected == 0);
    CHECK(screen.RecordTileForTest().from.tooltip == L"No picture right now");
    tile.on_click();
    REQUIRE(host.sent.size() == 4);
    CHECK_FALSE(host.sent[3].Find("before"));
    with_down({1, 2, 2, false});  // the other display still holds its last seconds
    CHECK(screen.RecordTileForTest().from.enabled);
    CHECK(screen.RecordTileForTest().from.selected == 1);
    with_down({});
    CHECK(screen.RecordTileForTest().from.selected == 1);
}

TEST_CASE("ui: Home's Record tile opens on the last pick, and a config older than a pick doesn't undo it") {
    struct RecHost : FakeScreenHost {
        std::vector<JsonValue> sent;
        std::vector<std::function<void(std::optional<JsonValue>)>> waiting;
        void RequestAsync(JsonValue req, uint32_t, std::function<void(std::optional<JsonValue>)> cb) override {
            sent.push_back(req);
            waiting.push_back(std::move(cb));
        }
    } host;
    const auto config_with = [](bool back) {
        JsonValue cfg = JsonValue::MakeObject();
        cfg.Set("buffer.seconds", JsonValue::MakeNum(120));
        cfg.Set("record.start_back", JsonValue::MakeBool(back));
        JsonValue config = JsonValue::MakeObject();
        config.Set("config", std::move(cfg));
        return config;
    };
    JsonValue status = JsonValue::MakeObject();
    status.Set("enabled", JsonValue::MakeBool(true));
    status.Set("armed", JsonValue::MakeBool(true));

    HomeScreen screen(&host);
    JsonValue on = config_with(true);
    screen.UpdateState(&status, &on);
    CHECK(screen.RecordTileForTest().from.selected == 1);
    CHECK(screen.RecordTileForTest().from.options[1] == L"30 s ago");
    // Reading the pick writes nothing (Home only asks update_status).
    REQUIRE(host.sent.size() == 1);
    CHECK(host.sent[0].Find("type")->str == "update_status");
    host.sent.clear();

    // Picked Now; a config fetched before that write was answered still says 30 s ago.
    screen.RecordTileForTest().from.on_change(0);
    REQUIRE(host.sent.size() == 1);
    CHECK_FALSE(host.sent[0].Find("config")->Find("record.start_back")->b);
    screen.UpdateState(nullptr, &on);
    CHECK(screen.RecordTileForTest().from.selected == 0);
    JsonValue ok = JsonValue::MakeObject();
    ok.Set("ok", JsonValue::MakeBool(true));
    host.waiting[0](ok);
    screen.UpdateState(nullptr, &on);  // answered on its own connection after the write's reply
    CHECK(screen.RecordTileForTest().from.selected == 0);
    JsonValue off = config_with(false);

    // A fresh overlay with the pick off starts on Now.
    HomeScreen fresh(&host);
    fresh.UpdateState(&status, &off);
    CHECK(fresh.RecordTileForTest().from.selected == 0);
}

TEST_CASE("ui: HomeScreen lays its three tiles on one centered row, stats clear of the toggle") {
    FakeScreenHost host;
    HomeScreen screen(&host);
    screen.UpdateState(nullptr, nullptr);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    CHECK(screen.ActionCardCount() == 3);
    const Rect a = screen.ReplayCardBoundsForTest();
    const Rect b = screen.OpenRecordingsCardBoundsForTest();
    CHECK(a.top == doctest::Approx(b.top));
    CHECK(a.bottom == doctest::Approx(b.bottom));
    CHECK(a.right - a.left == doctest::Approx(b.right - b.left));
    CHECK(b.left > a.right);
    CHECK(std::abs(a.left - (1280.0f - b.right)) < 0.01f);  // row centered in the 1280 bounds

    // The live stats line was drawn at a hardcoded bounds_.top + 210dip, which landed inside the
    // tile row and ran through the Buffer On/Off toggle. It belongs below the tiles.
    const Rect stats = screen.StatsBoundsForTest();
    CHECK(stats.top > a.bottom);
    CHECK(stats.top > screen.HintBarBoundsForTest().bottom - 0.5f);
}

TEST_CASE("ui: HomeScreen's row tiles stay tall enough for their words in a short body") {
    FakeScreenHost host;
    HomeScreen screen(&host);
    screen.UpdateState(nullptr, nullptr);
    const auto& z = host.GetTheme().size;
    // The smallest disc, title, state and live line above the foot, a card's padding at each end.
    const float need = 2 * z.card_padding() + z.control_sm() + z.space_md() + LineHeight(TypeRole::Title) +
                       2 * z.space_xxs() + LineHeight(TypeRole::Body) + LineHeight(TypeRole::Caption) +
                       z.control_sm() + 2 * z.space_sm();
    for (const float s : {1.0f, 1.5f}) {
        for (const float w : {480.0f, 700.0f}) {
            CAPTURE(s);
            CAPTURE(w);
            const Size box = screen.Measure(w * s, 220.0f * s, s, 600.0f * s);
            CHECK(box.width <= w * s + 0.01f);
            screen.Layout(Rect{0, 0, box.width, box.height}, s);
            const Rect a = screen.ReplayCardBoundsForTest();
            CHECK(a.bottom - a.top >= need * s - 0.01f);
            CHECK(a.left >= -0.01f);
            CHECK(screen.OpenRecordingsCardBoundsForTest().right <= box.width + 0.01f);
            CHECK(screen.StatsBoundsForTest().bottom <= box.height + 0.01f);
            // A screen with less height than that takes what there is.
            CHECK(screen.Measure(w * s, 220.0f * s, s, box.height - 10 * s).height == doctest::Approx(box.height - 10 * s));
        }
    }
}

TEST_CASE("ui: HomeScreen's column layout stacks wide tiles and fills the box it measured") {
    FakeScreenHost host;
    HomeScreen screen(&host);
    screen.UpdateState(nullptr, nullptr);
    screen.SetColumn(true);
    for (const float s : {1.0f, 1.5f}) {
        CAPTURE(s);
        const Size box = screen.Measure(1100.0f * s, 300.0f * s, s, 600.0f * s);
        CHECK(box.width < box.height);  // a column suits the panel on a side edge
        CHECK(box.height == doctest::Approx(screen.ColumnHeight(s)));  // what the overlay checks fits
        screen.Layout(Rect{0, 0, box.width, box.height}, s);
        const Rect a = screen.ReplayCardBoundsForTest();
        const Rect c = screen.OpenRecordingsCardBoundsForTest();
        CHECK(a.left == doctest::Approx(0.0f));
        CHECK(a.right == doctest::Approx(box.width));
        CHECK(c.left == doctest::Approx(a.left));
        CHECK(c.top > a.bottom);
        CHECK(a.right - a.left > 2 * (a.bottom - a.top));  // wide, short tiles
        CHECK(c.bottom - c.top < a.bottom - a.top);       // Clips has no foot
        CHECK(a.top >= -0.01f);
        CHECK(screen.StatsBoundsForTest().bottom <= box.height + 0.01f);
    }
}

TEST_CASE("ui: replay reports an unconfirmed save without offering an automatic retry") {
    struct SaveHost : FakeScreenHost {
        void RequestAsync(JsonValue req, uint32_t timeout, std::function<void(std::optional<JsonValue>)> cb) override {
            REQUIRE(req.Find("type"));
            CHECK(req.Find("type")->str == "save_now");
            CHECK(timeout == 30000);
            REQUIRE(cb);
            cb(std::nullopt);
        }
    } host;
    HomeScreen screen(&host);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    const auto bounds = screen.ReplayCardBoundsForTest();
    const auto point = Point{(bounds.left + bounds.right) / 2, bounds.top + 20};
    screen.OnMouseDown(point);
    screen.OnMouseUp(point);
    CHECK(host.modal_count == 1);
    CHECK(host.last_modal_buttons.confirm == L"OK");
    CHECK(host.last_modal_buttons.cancel.empty());
}

TEST_CASE("ui: a one-button modal maps Esc onto its sole (confirm) action") {
    ModalDialog two;
    two.visible = true;
    two.OnKeyDown(VK_ESCAPE);
    CHECK(two.last_result == ModalDialog::Result::Cancel);

    ModalDialog one;
    one.visible = true;
    one.cancel_text.clear();
    one.OnKeyDown(VK_ESCAPE);
    CHECK(one.last_result == ModalDialog::Result::Confirm);

    // No cancel button exists, so a click must never resolve as Cancel even at the zeroed rect.
    ModalDialog one_click;
    one_click.visible = true;
    one_click.cancel_text.clear();
    one_click.OnMouseMove(Point{0, 0});
    one_click.OnMouseDown(Point{0, 0});
    CHECK(one_click.last_result != ModalDialog::Result::Cancel);
}

// --- Attached-panel geometry (pure, device-free) -----------------------------------------------

namespace {
Microsoft::WRL::ComPtr<ID2D1Factory> MakeD2DFactory() {
    Microsoft::WRL::ComPtr<ID2D1Factory> f;
    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, f.GetAddressOf());
    return f;
}
bool Filled(ID2D1Geometry* g, float x, float y) {
    BOOL hit = FALSE;
    g->FillContainsPoint(Point{x, y}, nullptr, &hit);
    return hit != FALSE;
}
}  // namespace

TEST_CASE("ui: attached-panel corner shapes match Noctalia's table") {
    auto top = AttachedCornerShapes(PanelEdge::Top);
    CHECK(top.tl == CornerShape::Concave);
    CHECK(top.tr == CornerShape::Concave);
    CHECK(top.br == CornerShape::Convex);
    CHECK(top.bl == CornerShape::Convex);
    auto left = AttachedCornerShapes(PanelEdge::Left);
    CHECK(left.tl == CornerShape::Concave);
    CHECK(left.bl == CornerShape::Concave);
    CHECK(left.tr == CornerShape::Convex);
    CHECK(left.br == CornerShape::Convex);
}

TEST_CASE("ui: attached-panel geometry overhangs along the edge and clamps radii") {
    const Rect c{100, 0, 400, 200};
    auto g = MakeAttachedGeometry(PanelEdge::Top, c, 12.0f, 12.0f);
    CHECK(g.bg.left == doctest::Approx(88.0f));
    CHECK(g.bg.right == doctest::Approx(412.0f));
    CHECK(g.bg.top == doctest::Approx(0.0f));
    CHECK(g.bg.bottom == doctest::Approx(200.0f));

    auto side = MakeAttachedGeometry(PanelEdge::Left, Rect{0, 100, 200, 400}, 12.0f, 12.0f);
    CHECK(side.bg.top == doctest::Approx(88.0f));
    CHECK(side.bg.bottom == doctest::Approx(412.0f));
    CHECK(side.bg.left == doctest::Approx(0.0f));

    // A radius bigger than half the panel is clamped instead of producing a self-crossing path.
    auto tiny = MakeAttachedGeometry(PanelEdge::Top, Rect{0, 0, 20, 20}, 50.0f, 50.0f);
    CHECK(tiny.corner_radius == doctest::Approx(10.0f));
    CHECK(tiny.bulge_radius == doctest::Approx(10.0f));
}

TEST_CASE("ui: attached-panel path is concave on the edge side and convex away from it") {
    auto factory = MakeD2DFactory();
    REQUIRE(factory);
    const float b = 12.0f;
    // Each case: the panel content rect, and probe points relative to it.
    struct Case { PanelEdge edge; Rect c; };
    const Case cases[] = {
        {PanelEdge::Top,    Rect{100, 0, 400, 200}},
        {PanelEdge::Bottom, Rect{100, 800, 400, 1000}},
        {PanelEdge::Left,   Rect{0, 100, 200, 400}},
        {PanelEdge::Right,  Rect{800, 100, 1000, 400}},
    };
    for (const auto& k : cases) {
        CAPTURE(static_cast<int>(k.edge));
        auto g = MakeAttachedGeometry(k.edge, k.c, b, b);
        auto path = GeometryOf(factory.Get(), AttachedPanelPath(g));
        REQUIRE(path);
        const float cx = (k.c.left + k.c.right) * 0.5f;
        const float cy = (k.c.top + k.c.bottom) * 0.5f;
        CHECK(Filled(path.Get(), cx, cy));  // the body itself

        // Edge-side corner *region* just outside the content: filled by the fillet's foot near the
        // edge, empty deeper in / further out. Probe the fillet whose foot sits at the content's
        // first corner along the edge.
        float near_edge_x, near_edge_y, in_circle_x, in_circle_y;
        switch (k.edge) {
            case PanelEdge::Top:
                near_edge_x = k.c.left - 0.5f;  near_edge_y = k.c.top + 0.5f;
                in_circle_x = k.c.left - b + 1; in_circle_y = k.c.top + b - 1; break;
            case PanelEdge::Bottom:
                near_edge_x = k.c.left - 0.5f;  near_edge_y = k.c.bottom - 0.5f;
                in_circle_x = k.c.left - b + 1; in_circle_y = k.c.bottom - b + 1; break;
            case PanelEdge::Left:
                near_edge_x = k.c.left + 0.5f;  near_edge_y = k.c.top - 0.5f;
                in_circle_x = k.c.left + b - 1; in_circle_y = k.c.top - b + 1; break;
            default:  // Right
                near_edge_x = k.c.right - 0.5f; near_edge_y = k.c.top - 0.5f;
                in_circle_x = k.c.right - b + 1; in_circle_y = k.c.top - b + 1; break;
        }
        CHECK(Filled(path.Get(), near_edge_x, near_edge_y));      // fillet fills the wedge at the edge
        CHECK_FALSE(Filled(path.Get(), in_circle_x, in_circle_y)); // ...but is carved out (concave)

        // Away-side corner is rounded (convex): the extreme corner point is NOT filled.
        float far_x, far_y;
        switch (k.edge) {
            case PanelEdge::Top:    far_x = k.c.left + 0.5f;  far_y = k.c.bottom - 0.5f; break;
            case PanelEdge::Bottom: far_x = k.c.left + 0.5f;  far_y = k.c.top + 0.5f;    break;
            case PanelEdge::Left:   far_x = k.c.right - 0.5f; far_y = k.c.top + 0.5f;    break;
            default:                far_x = k.c.left + 0.5f;  far_y = k.c.top + 0.5f;    break;
        }
        CHECK_FALSE(Filled(path.Get(), far_x, far_y));
    }
}

TEST_CASE("ui: a corner panel fills its screen corner, with a fillet on both edges") {
    auto factory = MakeD2DFactory();
    REQUIRE(factory);
    const float b = 12.0f, w = 300.0f, h = 60.0f;
    for (int i = 0; i < 4; ++i) {
        CAPTURE(i);
        const bool right = (i & 1) != 0, bottom = (i & 2) != 0;
        const Rect c{right ? 1000 - w : 0, bottom ? 600 - h : 0, right ? 1000 : w, bottom ? 600 : h};
        auto path = GeometryOf(factory.Get(), CornerPanelPath(c, right, bottom, b, b));
        REQUIRE(path);
        const auto filled = [&](float u, float v) {  // from the screen's corner inwards
            return Filled(path.Get(), right ? 1000 - u : u, bottom ? 600 - v : v);
        };
        CHECK(filled(0.5f, 0.5f));                 // the screen's corner itself, square
        CHECK(filled(w / 2, h / 2));
        CHECK(filled(w + 0.5f, 0.5f));             // both fillets, concave
        CHECK_FALSE(filled(w + b - 1, b - 1));
        CHECK(filled(0.5f, h + 0.5f));
        CHECK_FALSE(filled(b - 1, h + b - 1));
        CHECK_FALSE(filled(w - 0.5f, h - 0.5f));   // the free corner, convex
    }
}

TEST_CASE("ui: a toast's window holds its card, its gap or its fillets, on the chosen edge") {
    const RECT area{100, 50, 2020, 1090};
    for (int i = 0; i < kToastSpots; ++i) {
        for (const bool attached : {false, true}) {
            CAPTURE(i);
            CAPTURE(attached);
            const auto spot = static_cast<ToastSpot>(i);
            const ToastPlacement p = PlaceToast(spot, attached, area, 300, 64, 11.5f, 1.0f);
            CHECK(p.card.right - p.card.left == 300);
            CHECK(p.card.bottom - p.card.top == 64);
            CHECK(p.x >= area.left);
            CHECK(p.y >= area.top);
            CHECK(p.x + p.w <= area.right);
            CHECK(p.y + p.h <= area.bottom);
            // The card's gap to the area's edges, on screen.
            const float left = p.x + p.card.left - area.left, right = area.right - (p.x + p.card.right);
            const float top = p.y + p.card.top - area.top, bottom = area.bottom - (p.y + p.card.bottom);
            if (ToastSpotCenter(spot)) CHECK(left == right);
            else CHECK((ToastSpotRight(spot) ? right : left) == (attached ? 0.0f : 4.0f));
            CHECK((ToastSpotTop(spot) ? top : bottom) == (attached ? 0.0f : 24.0f));
            if (!attached) continue;
            // Room for the fillets: along the edge, and down the side in a corner.
            if (ToastSpotCenter(spot) || ToastSpotRight(spot)) CHECK(p.card.left == 12.0f);
            if (ToastSpotCenter(spot) || !ToastSpotRight(spot)) CHECK(p.w - p.card.right == 12.0f);
            CHECK(p.h == (ToastSpotCenter(spot) ? 64 : 76));
        }
    }
}

TEST_CASE("ui: an attached toast floats past a panel at its edge, and covers it with no room") {
    const RECT screen{0, 0, 1920, 1080}, work{0, 0, 1920, 1032};
    // As a pill and a card differ: the size may depend on the look.
    const auto size  = [](bool attached) { return attached ? SIZE{300, 64} : SIZE{280, 60}; };
    const auto stand = [&](const std::vector<RECT>& panels, bool attached) {
        return StandToast(panels, ToastSpot::BottomRight, attached, screen, work, size, 12.0f, 1.0f);
    };
    const auto bottom = [](const ToastStand& s) { return s.at.y + s.at.card.bottom; };

    const ToastStand usual = stand({}, true);
    CHECK(usual.attached);
    CHECK(bottom(usual) == 1080);  // the screen's edge
    CHECK(bottom(stand({}, false)) == 1008);  // the work area's

    const ToastStand past = stand({{1700, 900, 1920, 1080}}, true);
    CHECK_FALSE(past.attached);
    CHECK(bottom(past) == 892);
    CHECK(past.at.card.right - past.at.card.left == 280);

    const RECT full{1500, 0, 1920, 1080};
    for (const bool attached : {true, false}) {
        CAPTURE(attached);
        const ToastStand over = stand({full}, attached);
        CHECK(over.attached == attached);
        CHECK(bottom(over) == bottom(stand({}, attached)));
    }
}

TEST_CASE("ui: a toast goes past the panels in its way") {
    const RECT area{100, 50, 2020, 1130};
    const auto place = [&](const std::vector<RECT>& panels, ToastSpot spot, bool attached = false, float s = 1.0f) {
        return PlaceToastPast(panels, spot, attached, area, 300, 64, 12.0f, s);
    };
    const auto top    = [](const ToastPlacement& p) { return p.y + p.card.top; };
    const auto bottom = [](const ToastPlacement& p) { return p.y + p.card.bottom; };

    // Nothing in its way: its usual place, whatever stands elsewhere.
    const std::vector<RECT> elsewhere = {{1000, 500, 1100, 600}, {-500, 50, 90, 1130}};
    for (int i = 0; i < kToastSpots; ++i)
        for (const bool attached : {false, true}) {
            CAPTURE(i);
            CAPTURE(attached);
            const auto usual = PlaceToast(static_cast<ToastSpot>(i), attached, area, 300, 64, 12.0f, 1.0f);
            const auto p     = place(elsewhere, static_cast<ToastSpot>(i), attached);
            REQUIRE(p);
            CHECK(p->x == usual.x);
            CHECK(p->y == usual.y);
        }

    // 8 past the panel, away from the edge, and not moved sideways.
    const auto down = place({{116, 66, 300, 200}}, ToastSpot::TopLeft);
    REQUIRE(down);
    CHECK(top(*down) == 208);
    CHECK(down->x == PlaceToast(ToastSpot::TopLeft, false, area, 300, 64, 12.0f, 1.0f).x);
    const auto up = place({{1800, 1000, 2004, 1114}}, ToastSpot::BottomRight);
    REQUIRE(up);
    CHECK(bottom(*up) == 992);
    const auto centre = place({{900, 50, 1200, 90}}, ToastSpot::TopCenter, false, 2.0f);
    REQUIRE(centre);
    CHECK(top(*centre) == 106);  // the gap at 200%
    CHECK(centre->y == 90);      // its window starts at the panel, so its slide doesn't cross it
    CHECK(centre->h == 80);
    const auto low = place({{900, 1090, 1200, 1130}}, ToastSpot::BottomCenter);
    REQUIRE(low);
    CHECK(bottom(*low) == 1082);
    CHECK(low->y + low->h == 1090);

    // Past every one, in whatever order they are found; another spot's wide one counts too.
    const RECT a{116, 66, 300, 130}, b{116, 138, 300, 300}, wide{300, 320, 1800, 400};
    for (const auto& panels : {std::vector<RECT>{a, b, wide}, {wide, b, a}, {b, a, wide}}) {
        const auto p = place(panels, ToastSpot::TopLeft);
        REQUIRE(p);
        CHECK(top(*p) == 408);
    }

    // Attached needs the edge; and no room is no place, not one past the other edge.
    CHECK_FALSE(place({{100, 50, 312, 132}}, ToastSpot::TopLeft, true));
    CHECK(place({{100, 50, 312, 1034}}, ToastSpot::TopLeft));  // 1034 + 8 + 64 + 24 = 1130
    CHECK_FALSE(place({{100, 50, 312, 1035}}, ToastSpot::TopLeft));
    CHECK_FALSE(place({{100, 145, 312, 1130}}, ToastSpot::BottomLeft));
}

TEST_CASE("ui: a panel is in a toast's way within the gap between them, at the monitor's scale") {
    const RECT toast{1600, 0, 1920, 80};
    CHECK(PanelInWay(toast, {1800, 0, 1920, 50}, 1.0f));
    CHECK(PanelInWay(toast, {1800, 87, 1920, 200}, 1.0f));
    CHECK_FALSE(PanelInWay(toast, {1800, 88, 1920, 200}, 1.0f));
    CHECK(PanelInWay(toast, {1800, 88, 1920, 200}, 2.0f));
    CHECK_FALSE(PanelInWay(toast, {1400, 0, 1592, 80}, 1.0f));
    CHECK(PanelInWay(toast, {1400, 0, 1593, 80}, 1.0f));
}

TEST_CASE("ui: a panel's way out and back starts and ends in place, and can be read midway") {
    for (const bool ease_out : {false, true}) {
        CAPTURE(ease_out);
        CHECK(CurveAt(0.25f, 1, 0.2, ease_out, -1) == 0.25f);
        CHECK(CurveAt(0.25f, 1, 0.2, ease_out, 0) == 0.25f);
        CHECK(CurveAt(0.25f, 1, 0.2, ease_out, 0.2) == 1);
        CHECK(CurveAt(0.25f, 1, 0.2, ease_out, 9) == 1);
    }
    CHECK(CurveAt(0, 1, 0.2, /*ease_out=*/false, 0.1) == doctest::Approx(0.125));
    CHECK(CurveAt(1, 0, 0.2, /*ease_out=*/true, 0.1) == doctest::Approx(0.125));
}

TEST_CASE("ui: every notification position in the config has its own place") {
    const char* const keys[kToastSpots] = {"top_left", "top_right", "bottom_left", "bottom_right", "top_center", "bottom_center"};
    for (int i = 0; i < kToastSpots; ++i) CHECK(ParseToastSpot(keys[i]) == static_cast<ToastSpot>(i));
    CHECK(ParseToastSpot("nonsense") == ToastSpot::TopRight);
}

// --- FlexWidget layout (headless: no dc, fixed-size stub leaves) ---------------------------------

namespace {
struct StubTile : Widget {
    float h;
    explicit StubTile(float height) : h(height) {}
    Size Measure(const LayoutConstraints& c, const LayoutContext&) override {
        return Size{c.BoundedWidth() ? c.max_w : 10.0f, h};
    }
    void Draw(Canvas&, const Theme&, float) override {}
};
}  // namespace

TEST_CASE("ui: flex column stacks full-width with per-item margins") {
    auto col = FlexWidget::MakeColumn();
    auto a = std::make_shared<StubTile>(20.0f);
    auto b = std::make_shared<StubTile>(30.0f);
    col->Add(a).margin_before_dip = 8.0f;
    col->Add(b).margin_after_dip = 4.0f;
    LayoutContext ctx;
    const auto sz = col->Measure(LayoutConstraints::Available(400.0f), ctx);
    col->Arrange(Rect{100, 50, 100 + 400, 50 + sz.height}, ctx);
    CHECK(a->bounds.top == doctest::Approx(50.0f + 8.0f));
    CHECK(a->bounds.right - a->bounds.left == doctest::Approx(400.0f));
    CHECK(b->bounds.top == doctest::Approx(a->bounds.bottom));
    CHECK(sz.height == doctest::Approx(8.0f + 20.0f + 30.0f + 4.0f));
}

TEST_CASE("ui: flex row wraps on basis, clamps a full-row basis, and fill_line owns a line") {
    auto row = FlexWidget::MakeRow(16.0f, /*wrap=*/true);
    auto t1 = std::make_shared<StubTile>(40.0f);
    auto t2 = std::make_shared<StubTile>(60.0f);
    auto t3 = std::make_shared<StubTile>(10.0f);
    auto huge = std::make_shared<StubTile>(10.0f);
    row->Add(t1).basis_dip = 260.0f;
    row->Add(t2).basis_dip = 220.0f;  // 260 + 16 + 220 = 496 <= 500: same line
    row->Add(t3).basis_dip = 220.0f;  // wraps
    row->Add(huge).basis_dip = 100000.0f;  // the old "force a full row" trick: clamps to the line
    LayoutContext ctx;
    const auto sz = row->Measure(LayoutConstraints::Available(500.0f), ctx);
    row->Arrange(Rect{0, 0, 500, sz.height}, ctx);
    CHECK(t1->bounds.top == doctest::Approx(t2->bounds.top));
    CHECK(t3->bounds.top > t1->bounds.top);
    CHECK(huge->bounds.right - huge->bounds.left == doctest::Approx(500.0f));
    CHECK(huge->bounds.top > t3->bounds.top);
    // Line height is the tallest member (stretch), lines are separated by the gap.
    CHECK(t3->bounds.top == doctest::Approx(60.0f + 16.0f));
}

TEST_CASE("ui: flex equal columns share the width and wrap every N") {
    auto grid = FlexWidget::MakeRow(20.0f, /*wrap=*/true);
    grid->columns = 2;
    auto a = std::make_shared<StubTile>(50.0f);
    auto b = std::make_shared<StubTile>(50.0f);
    auto c = std::make_shared<StubTile>(50.0f);
    grid->Add(a);
    grid->Add(b);
    grid->Add(c);
    LayoutContext ctx;
    const auto sz = grid->Measure(LayoutConstraints::Available(420.0f), ctx);
    grid->Arrange(Rect{0, 0, 420, sz.height}, ctx);
    CHECK(a->bounds.right - a->bounds.left == doctest::Approx(200.0f));
    CHECK(b->bounds.left == doctest::Approx(220.0f));
    CHECK(c->bounds.left == doctest::Approx(0.0f));
    CHECK(c->bounds.top == doctest::Approx(70.0f));
}

TEST_CASE("ui: flex scales DIP inputs by dpi and skips invisible children") {
    auto col = FlexWidget::MakeColumn(10.0f);
    auto a = std::make_shared<StubTile>(20.0f);
    auto hidden = std::make_shared<StubTile>(99.0f);
    hidden->visible = false;
    auto b = std::make_shared<StubTile>(20.0f);
    col->Add(a);
    col->Add(hidden);
    col->Add(b);
    LayoutContext ctx;
    ctx.dpi_scale = 2.0f;
    const auto sz = col->Measure(LayoutConstraints::Available(300.0f), ctx);
    col->Arrange(Rect{0, 0, 300, sz.height}, ctx);
    CHECK(b->bounds.top == doctest::Approx(20.0f + 10.0f * 2.0f));
}

TEST_CASE("ui: light theme swaps the palette, flips mono to black, and round-trips") {
    Theme t;
    const Color dark_bg = t.color.panel;
    const Color dark_text = t.color.text;
    const float dark_scrim = t.color.scrim.a;
    t.ApplyMode(ThemeMode::Light);
    CHECK(t.color.panel.r > 0.9f);
    CHECK(t.color.text.r < 0.2f);
    CHECK(t.color.accent.r < 0.2f);     // mono accent is near-black in light
    CHECK(t.color.on_accent.r > 0.9f);  // ...so text on it is light
    CHECK(t.color.scrim.a < dark_scrim);
    t.ApplyAccent(AccentId::Blue);
    CHECK(t.color.accent.b > t.color.accent.r);
    t.ApplyMode(ThemeMode::Dark);   // re-applies the current accent for the new mode
    CHECK(t.color.panel.r == doctest::Approx(dark_bg.r));
    CHECK(t.color.text.r == doctest::Approx(dark_text.r));
    CHECK(t.accent_id == AccentId::Blue);

    Theme mono;
    mono.ApplyMode(ThemeMode::Light);
    mono.ApplyAccent(AccentId::Mono);
    CHECK(mono.color.accent.r < 0.2f);
    CHECK(mono.PickedRgb() == 0xe6e8eeu);  // the brand mark keeps the tray's pale ring
    mono.ApplyMode(ThemeMode::Dark);
    CHECK(mono.color.accent.r > 0.8f);    // and back to the pale mono

    CHECK(ThemeModeFromKey("light") == ThemeMode::Light);
    CHECK(ThemeModeFromKey("dark") == ThemeMode::Dark);
    SetSystemThemeLightProbe([] { return true; });
    CHECK(ThemeModeFromKey("system") == ThemeMode::Light);
    SetSystemThemeLightProbe([] { return false; });
    CHECK(ThemeModeFromKey("system") == ThemeMode::Dark);
    SetSystemThemeLightProbe(nullptr);
    CHECK(ScreenFrameColorFromKey("white") == ScreenFrameColor::Contrast);   // pre-light-theme value
    CHECK(ScreenFrameColorFromKey("dark") == ScreenFrameColor::Match);
}

// --- FlexWidget click dispatch (headless: bounds come from Arrange, not Draw) ---------------------

namespace {
struct ClickTile : Widget {
    float h;
    int clicks = 0;
    explicit ClickTile(float height) : h(height) {}
    Size Measure(const LayoutConstraints& c, const LayoutContext&) override {
        return Size{c.BoundedWidth() ? c.max_w : 10.0f, h};
    }
    void Draw(Canvas&, const Theme&, float) override {}
    bool OnMouseDown(Point pt) override {
        if (!HitTest(pt)) return false;
        ++clicks;
        return true;
    }
};
Point Center(const Rect& r) { return Point{(r.left + r.right) * 0.5f, (r.top + r.bottom) * 0.5f}; }
}  // namespace

TEST_CASE("ui: flex routes a click to exactly the tile under it, in a wrapped grid and at 2x dpi") {
    for (const float dpi : {1.0f, 2.0f}) {
        auto grid = FlexWidget::MakeRow(20.0f, /*wrap=*/true);
        grid->columns = 2;
        std::vector<std::shared_ptr<ClickTile>> tiles;
        for (int i = 0; i < 4; ++i) {
            tiles.push_back(std::make_shared<ClickTile>(50.0f));
            grid->Add(tiles.back());
        }
        LayoutContext ctx;
        ctx.dpi_scale = dpi;
        const float w = 420.0f * dpi;
        const auto sz = grid->Measure(LayoutConstraints::Available(w), ctx);
        grid->Arrange(Rect{0, 0, w, sz.height}, ctx);

        for (size_t target = 0; target < tiles.size(); ++target) {
            for (auto& t : tiles) t->clicks = 0;
            CHECK(grid->OnMouseDown(Center(tiles[target]->bounds)));
            for (size_t i = 0; i < tiles.size(); ++i) CHECK(tiles[i]->clicks == (i == target ? 1 : 0));
        }
        // The gap between two columns belongs to no tile.
        for (auto& t : tiles) t->clicks = 0;
        const float gap_x = (tiles[0]->bounds.right + tiles[1]->bounds.left) * 0.5f;
        CHECK_FALSE(grid->OnMouseDown(Point{gap_x, tiles[0]->bounds.top + 5.0f * dpi}));
        for (auto& t : tiles) CHECK(t->clicks == 0);
    }
}

TEST_CASE("ui: flex click reaches a tile in a nested column, and skips an invisible one") {
    auto outer = FlexWidget::MakeColumn(8.0f);
    auto inner = FlexWidget::MakeRow(10.0f);
    auto a = std::make_shared<ClickTile>(30.0f);
    auto hidden = std::make_shared<ClickTile>(30.0f);
    hidden->visible = false;
    auto b = std::make_shared<ClickTile>(30.0f);
    inner->Add(a).basis_dip = 100.0f;
    inner->Add(b).basis_dip = 100.0f;
    outer->Add(hidden);
    outer->Add(inner);
    LayoutContext ctx;
    const auto sz = outer->Measure(LayoutConstraints::Available(300.0f), ctx);
    outer->Arrange(Rect{0, 0, 300, sz.height}, ctx);
    CHECK(outer->OnMouseDown(Center(b->bounds)));
    CHECK(b->clicks == 1);
    CHECK(a->clicks == 0);
    CHECK(hidden->clicks == 0);
}

TEST_CASE("ui: a row whose controls move under its text keeps its switch at the right edge, on the title's line") {
    auto row = std::make_shared<SettingRow>();
    row->title = L"Desktop";
    row->grip = true;
    auto a = std::make_shared<SelectControl>();
    a->width_dip = 170.0f;
    auto b = std::make_shared<SelectControl>();
    b->width_dip = 210.0f;
    auto sw = std::make_shared<SwitchControl>();
    row->controls = {a, b, sw};
    LayoutContext ctx;
    const float w = 460.0f;
    const auto sz = row->Measure(LayoutConstraints::Available(w), ctx);
    row->Arrange(Rect{0, 0, w, sz.height}, ctx);
    CHECK(sw->bounds.right == doctest::Approx(w - Sizes{}.card_padding()));
    CHECK(sw->bounds.bottom <= a->bounds.top);
    CHECK(a->bounds.right <= b->bounds.left);
    CHECK(sz.height >= a->bounds.bottom);
}


// --- Draw-then-click (WARP software device: no GPU, nothing on screen) -----------------------------
// Widgets like ModalDialog only learn their hit rects inside Draw(), so a
// click test that never draws passes vacuously against zeroed rects. This renders once into an
// offscreen bitmap on the WARP rasterizer, then clicks.

namespace {
struct HeadlessDraw {
    Microsoft::WRL::ComPtr<ID3D11Device> d3d;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> dc;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> target;
    Theme theme;
    bool ok = false;
    UINT width = 1000, height = 700;

    explicit HeadlessDraw(UINT w = 1000, UINT h = 700) : width(w), height(h) {
        using Microsoft::WRL::ComPtr;
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                     nullptr, 0, D3D11_SDK_VERSION, &d3d, nullptr, nullptr))) return;
        ComPtr<IDXGIDevice> dxgi;
        if (FAILED(d3d.As(&dxgi))) return;
        ComPtr<ID2D1Factory1> factory;
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory.GetAddressOf()))) return;
        ComPtr<ID2D1Device> dev;
        if (FAILED(factory->CreateDevice(dxgi.Get(), &dev))) return;
        if (FAILED(dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc))) return;
        const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET,
                                                   D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        if (FAILED(dc->CreateBitmap(D2D1::SizeU(width, height), nullptr, 0, props, &target))) return;
        dc->SetTarget(target.Get());
        ok = theme.InitFonts();
    }
    // Between BeginDraw and EndDraw.
    Canvas Frame() { return CanvasOn(dc.Get()); }
    // Anything with Draw(canvas, theme, dpi): a widget, or a whole SettingsScreen.
    template <typename T>
    void Draw(T& w) {
        dc->BeginDraw();
        dc->Clear(D2D1::ColorF(0, 0, 0, 0));
        Canvas canvas = Frame();
        w.Draw(canvas, theme, 1.0f);
        REQUIRE(SUCCEEDED(dc->EndDraw()));
    }
    // One drawn pixel, as straight (non-premultiplied) 0..1 RGB.
    Color Pixel(UINT x, UINT y) {
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> cpu;
        const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
                                                   D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        REQUIRE(SUCCEEDED(dc->CreateBitmap(D2D1::SizeU(width, height), nullptr, 0, props, &cpu)));
        REQUIRE(SUCCEEDED(cpu->CopyFromBitmap(nullptr, target.Get(), nullptr)));
        D2D1_MAPPED_RECT m{};
        REQUIRE(SUCCEEDED(cpu->Map(D2D1_MAP_OPTIONS_READ, &m)));
        const BYTE* p = m.bits + y * m.pitch + x * 4;
        const float a = p[3] / 255.0f;
        Color c = a > 0 ? Color{p[2] / 255.0f / a, p[1] / 255.0f / a, p[0] / 255.0f / a, a}
                               : Color{0, 0, 0, 0};
        cpu->Unmap();
        return c;
    }
};

// ---- On-screen panels (ui/panel_view.h) ----------------------------------------------------------
namespace {
std::unique_ptr<PanelView> MakePanel(const std::string& json, PanelView::Pictures pictures = {}) {
    std::string error;
    auto        layout = ombra::ParsePanelLayout(ombra::ParseJson(json), error);
    INFO(error);
    REQUIRE(layout);
    auto view = std::make_unique<PanelView>();
    view->Set(std::move(*layout), std::move(pictures));
    return view;
}
// Draws it at 0,0 in its own size; the size comes back.
Size DrawPanel(HeadlessDraw& h, PanelView& view) {
    struct Drawn {
        PanelView&  view;
        Size        size;
        void Draw(Canvas& canvas, const Theme& t, float s) {
            view.Draw(canvas, t, s, Rect{0, 0, size.width, size.height});
        }
    } drawn{view, view.Measure(h.theme, 1.0f)};
    h.Draw(drawn);
    return drawn.size;
}
bool Near(const Color& c, float r, float g, float b) {
    INFO(c.r, " ", c.g, " ", c.b, " ", c.a);
    const bool same = std::abs(c.r - r) < 0.02f && std::abs(c.g - g) < 0.02f && std::abs(c.b - b) < 0.02f && c.a > 0.98f;
    CHECK(same);
    return same;
}
}  // namespace

TEST_CASE("panel view: every icon name draws an icon") {
    for (const std::string_view name : ombra::kPanelIcons) {
        INFO(std::string(name));
        CHECK(PanelIcon(name) != IconType::None);
    }
    CHECK(PanelIcon("nope") == IconType::None);
}

TEST_CASE("panel view: sizes add up, at any scale") {
    HeadlessDraw h;
    REQUIRE(h.ok);
    const std::string bars = R"({"panel":"p","pad":10,"layout":{"row":[{"bar":1,"width":40,"height":8},{"bar":1,"width":20,"height":30}],"gap":5}})";
    const auto        view = MakePanel(bars);
    CHECK(view->Measure(h.theme, 1.0f).width == 85);
    CHECK(view->Measure(h.theme, 1.0f).height == 50);
    CHECK(view->Measure(h.theme, 1.5f).width == 128);  // whole pixels, up
    // Nothing is larger than the largest panel.
    CHECK(MakePanel(R"({"panel":"p","layout":{"text":")" + std::string(250, 'W') + R"(","size":40}})")->Measure(h.theme, 1.0f).width == 480);
    // A number that changes keeps the panel's size.
    const auto number = [&](const char* text) {
        return MakePanel(std::string(R"({"panel":"p","layout":{"text":")") + text + R"("}})")->Measure(h.theme, 1.0f).width;
    };
    CHECK(number("111") == number("888"));
}

TEST_CASE("panel view: a text stays within its max_width in a wider place") {
    HeadlessDraw h(300, 100);
    REQUIRE(h.ok);
    const std::string text = R"({"text":")" + std::string(60, 'W') + R"(","color":"#ffffff","max_width":90)";
    const std::string bar  = R"({"bar":1,"width":200,"height":4,"color":"#0000ff"})";
    const std::string card = R"({"panel":"p","pad":0,"radius":0,"background":"#000000","layout":)";
    // Whether anything but the background is drawn between two columns of pixels, below the bar.
    const auto drawn = [&](UINT from, UINT to) {
        for (UINT x = from; x < to; ++x)
            if (h.Pixel(x, 14).r > 0.1f) return true;
        return false;
    };
    for (const std::string& layout : {R"({"column":[)" + bar + "," + text + R"(}],"gap":0,"align":"stretch"})",
                                      R"({"column":[)" + bar + R"(,{"row":[)" + text + R"(,"grow":1},{"bar":1,"width":4,"height":1,"color":"#0000ff"}]}],"gap":0,"align":"stretch"})"}) {
        INFO(layout);
        const auto view = MakePanel(card + layout + "}");
        DrawPanel(h, *view);
        CHECK(drawn(0, 90));
        CHECK_FALSE(drawn(91, 194));
    }
    const auto end = MakePanel(card + R"({"column":[)" + bar + "," + text + R"(,"align":"end"}],"gap":0,"align":"stretch"}})");
    DrawPanel(h, *end);
    CHECK_FALSE(drawn(0, 109));
    CHECK(drawn(110, 200));
}

TEST_CASE("panel view: grow, bars and own colours land where they should") {
    HeadlessDraw h(300, 100);
    REQUIRE(h.ok);
    const auto view = MakePanel(R"({"panel":"p","pad":0,"radius":0,"background":"#0000ff","layout":{"column":[
        {"bar":0.5,"width":200,"height":20,"color":"#ff0000","track":"#00ff00"},
        {"row":[{"bar":1,"width":20,"height":20,"color":"#ffffff"},{"text":"","grow":1},{"bar":1,"width":20,"height":20,"color":"#ff0000"}]}],"gap":10}})");
    const Size size = DrawPanel(h, *view);
    CHECK(size.width == 200);
    CHECK(size.height == 50);
    Near(h.Pixel(50, 10), 1, 0, 0);
    Near(h.Pixel(150, 10), 0, 1, 0);
    Near(h.Pixel(100, 25), 0, 0, 1);   // the gap
    Near(h.Pixel(10, 40), 1, 1, 1);
    Near(h.Pixel(190, 40), 1, 0, 0);   // pushed to the far end
    CHECK(h.Pixel(250, 40).a == 0);
}

TEST_CASE("panel view: an item's opacity fades all it holds as one, and keeps its place") {
    HeadlessDraw h(300, 100);
    REQUIRE(h.ok);
    const auto view = MakePanel(R"({"panel":"p","pad":0,"radius":0,"background":"#000000","layout":{"row":[
        {"bar":1,"width":40,"height":40,"color":"#ffffff","opacity":0.5},
        {"row":[{"bar":1,"width":40,"height":40,"color":"#ffffff"}],"background":"#ff0000","opacity":0.5},
        {"row":[{"bar":1,"width":40,"height":40,"color":"#ffffff","opacity":0.5}],"opacity":0.5},
        {"bar":1,"width":40,"height":40,"color":"#ffffff","opacity":0},
        {"bar":1,"width":40,"height":40,"color":"#ffffff"}],"gap":0}})");
    CHECK(DrawPanel(h, *view).width == 200);
    Near(h.Pixel(20, 20), 0.5f, 0.5f, 0.5f);
    Near(h.Pixel(60, 20), 0.5f, 0.5f, 0.5f);  // no red through the bar
    Near(h.Pixel(100, 20), 0.25f, 0.25f, 0.25f);
    Near(h.Pixel(140, 20), 0, 0, 0);
    Near(h.Pixel(180, 20), 1, 1, 1);  // and what follows isn't faded
}

TEST_CASE("panel view: buttons are where they are drawn, and show the pointer") {
    HeadlessDraw h(300, 100);
    REQUIRE(h.ok);
    const auto json = [](const char* icon) {
        return std::string(R"({"panel":"p","pad":0,"radius":0,"background":"#000000","layout":{"row":[
            {"button":"play","icon":")") + icon + R"("},{"button":"off","icon":"stop","enabled":false},
            {"row":[{"button":"gone","icon":"stop"}],"opacity":0},{"button":"next","text":"Next"}],"gap":10}})";
    };
    const auto        view = MakePanel(json("play"));
    const Size        size = view->Measure(h.theme, 1.0f);
    CHECK(size.height == 28);
    const auto buttons = view->Buttons(h.theme, 1.0f, Rect{0, 0, size.width, size.height});
    REQUIRE(buttons.size() == 2);
    CHECK(buttons[0].id == "play");
    CHECK(buttons[0].rect.left == 0);
    CHECK(buttons[0].rect.right == 28);
    CHECK(buttons[1].id == "next");
    CHECK(buttons[1].rect.left == 114);  // the two between keep their places
    CHECK(buttons[1].rect.right == size.width);
    // Cut at a card with less room, and out of it.
    const auto cut = view->Buttons(h.theme, 1.0f, Rect{0, 0, 20, 28});
    REQUIRE(cut.size() == 1);
    CHECK(cut[0].rect.right == 20);
    // At the smallest scale, for a card elsewhere.
    const Size little = view->Measure(h.theme, 0.85f);
    const auto        at    = view->Buttons(h.theme, 0.85f, Rect{100, 50, 100 + little.width, 50 + little.height});
    REQUIRE(at.size() == 2);
    CHECK(at[0].rect.left == 100);
    CHECK(at[1].rect.right <= 100 + little.width);

    // A long text gives way: the button after it stays on the card.
    const auto        longer = MakePanel(R"({"panel":"p","pad":0,"layout":{"row":[{"button":"a","text":")" + std::string(200, 'W') +
                                  R"("},{"button":"b","icon":"next"}],"gap":10}})");
    const Size full   = longer->Measure(h.theme, 1.0f);
    const auto        both   = longer->Buttons(h.theme, 1.0f, Rect{0, 0, full.width, full.height});
    REQUIRE(both.size() == 2);
    CHECK(both[1].rect.right == full.width);
    CHECK(both[1].rect.right - both[1].rect.left == 28);

    // Beside the icon: nothing at rest, lighter under the pointer, lighter still held down.
    const auto shade = [&] {
        DrawPanel(h, *view);
        return h.Pixel(14, 3).r;
    };
    CHECK(shade() < 0.01f);
    CHECK(view->SetPointed("play", false));
    CHECK_FALSE(view->SetPointed("play", false));
    const float over = shade();
    CHECK(over > 0.05f);
    CHECK(view->SetPointed("play", true));
    const float held = shade();
    CHECK(held > over + 0.03f);
    // The panel sent again keeps it, by the button's name.
    std::string error;
    view->Set(*ombra::ParsePanelLayout(ombra::ParseJson(json("pause")), error));
    CHECK(shade() == held);
    CHECK(view->SetPointed("", false));
    CHECK(shade() < 0.01f);
}

TEST_CASE("panels: the user's opacity for what a panel holds replaces the layout's own") {
    HeadlessDraw h(300, 200);
    REQUIRE(h.ok);
    ombra::PanelFeed::Item item;
    item.addon = "a";
    item.id    = "p";
    item.spot  = "top_left";
    item.panel = ombra::ParseJson(R"({"panel":"p","pad":0,"radius":0,"background":"#000000","layout":{"row":[
        {"bar":1,"width":40,"height":40,"color":"#ffffff"},{"bar":1,"width":40,"height":40,"color":"#ffffff","opacity":0.5}],"gap":0,"opacity":0.5}})");
    PanelBoard board;
    // Of each bar, what is drawn over the black card.
    const auto check = [&](std::optional<double> opacity, float first, float second) {
        item.content_opacity = opacity;
        board.Set({1, {item}});
        board.Place(h.theme, RECT{0, 0, 300, 200}, 1.0f);
        REQUIRE(board.Windows().size() == 1);
        const RECT at = board.Windows()[0].items.at(0).rect;
        h.dc->BeginDraw();
        h.dc->Clear(D2D1::ColorF(0, 0, 0, 0));
        Canvas canvas = h.Frame();
        board.Draw(canvas, h.theme, 1.0f, board.Windows()[0]);
        REQUIRE(SUCCEEDED(h.dc->EndDraw()));
        Near(h.Pixel(at.left + 20, at.top + 20), first, first, first);
        Near(h.Pixel(at.left + 60, at.top + 20), second, second, second);
        CHECK(h.Pixel(at.left + 20, at.top + 20).a > 0.99f);  // the card isn't faded
    };
    check(std::nullopt, 0.5f, 0.25f);
    check(1, 1, 0.5f);
    check(0.2, 0.2f, 0.1f);
}

TEST_CASE("panel view: a tight row never draws a picture or bar over what is beside it") {
    HeadlessDraw h(500, 100);
    REQUIRE(h.ok);
    const auto view = MakePanel(R"({"panel":"p","pad":0,"radius":0,"opacity":0,"layout":{"row":[
        {"row":[{"bar":1,"width":200,"height":40,"color":"#ff0000"}]},{"text":")" + std::string(200, 'W') + R"("},
        {"bar":1,"width":40,"height":40,"color":"#0000ff"}],"gap":0}})");
    CHECK(DrawPanel(h, *view).width == 480);
    Near(h.Pixel(180, 20), 1, 0, 0);
    CHECK(h.Pixel(202, 2).a == 0);     // the text's place, above its letters
    Near(h.Pixel(460, 20), 0, 0, 1);   // whole, at the end
}

TEST_CASE("panel view: a column's align places rows, unless they fill its width") {
    HeadlessDraw h(300, 100);
    REQUIRE(h.ok);
    const auto draw = [&](const char* row, const char* align) {
        const auto view = MakePanel(std::string(R"({"panel":"p","pad":0,"radius":0,"opacity":0,"layout":{"column":[
            {"bar":1,"width":200,"height":20,"color":"#00ff00"},{"row":[)") + row + R"(]}],"gap":0,"align":")" + align + R"("}})");
        DrawPanel(h, *view);
    };
    const char* red = R"({"bar":1,"width":20,"height":20,"color":"#ff0000"})";
    draw(red, "center");
    Near(h.Pixel(100, 30), 1, 0, 0);
    CHECK(h.Pixel(10, 30).a == 0);
    draw(red, "end");
    Near(h.Pixel(190, 30), 1, 0, 0);
    // A bar without a width takes what is left of its place.
    draw(R"({"bar":1,"width":20,"height":20,"color":"#ff0000"},{"bar":1,"height":20,"color":"#0000ff"})", "center");
    Near(h.Pixel(10, 30), 1, 0, 0);
    Near(h.Pixel(100, 30), 0, 0, 1);
    Near(h.Pixel(185, 30), 0, 0, 1);
}

TEST_CASE("panel view: what is in a panel stays inside its round corners") {
    HeadlessDraw h(300, 100);
    REQUIRE(h.ok);
    const auto view = MakePanel(R"({"panel":"p","pad":0,"radius":20,"layout":{"row":[{"text":"","min_width":100},{"bar":0,"width":20,"height":60}],"background":"#ff0000"}})");
    DrawPanel(h, *view);
    CHECK(h.Pixel(1, 1).a == 0);
    Near(h.Pixel(50, 30), 1, 0, 0);
}

TEST_CASE("panel view: a graph with one end given stays inside it") {
    HeadlessDraw h(300, 100);
    REQUIRE(h.ok);
    const auto view = [&](const char* ends) {
        return MakePanel(std::string(R"({"panel":"p","pad":0,"radius":0,"opacity":0,"layout":{"graph":[1,2],"width":60,"height":40,"color":"#ff0000")") + ends + "}}");
    };
    DrawPanel(h, *view(R"(,"min":5)"));
    CHECK(h.Pixel(30, 39).a > 0.5f);  // along the bottom
    CHECK(h.Pixel(30, 20).a == 0);
    DrawPanel(h, *view(R"(,"max":0)"));
    CHECK(h.Pixel(30, 0).a > 0.5f);   // along the top
}

TEST_CASE("panel view: attached panels keep their colours inside one rounded shape") {
    HeadlessDraw h(300, 200);
    REQUIRE(h.ok);
    struct Shape {
        void Draw(Canvas& canvas, const Theme&, float) {
            DrawAttachedShape(canvas, ToastSpot::TopLeft, Rect{0, 0, 200, 100}, 20,
                              {{0, 50, Color{1, 0, 0, 1}}, {50, 100, Color{0, 0, 1, 1}}});
        }
    } shape;
    h.Draw(shape);
    Near(h.Pixel(100, 49), 1, 0, 0);
    Near(h.Pixel(100, 50), 0, 0, 1);
    Near(h.Pixel(202, 1), 1, 0, 0);    // the fillet along the top edge
    Near(h.Pixel(1, 102), 0, 0, 1);    // and down the left one
    CHECK(h.Pixel(199, 99).a == 0);    // the free corner is round
}

TEST_CASE("panel view: opacity fades the card, not what is in it") {
    HeadlessDraw h(300, 100);
    REQUIRE(h.ok);
    const auto view = MakePanel(R"({"panel":"p","pad":10,"radius":0,"opacity":0,"layout":{"bar":1,"width":40,"height":20,"color":"#ff0000"}})");
    DrawPanel(h, *view);
    CHECK(h.Pixel(5, 5).a == 0);
    Near(h.Pixel(30, 20), 1, 0, 0);
}

TEST_CASE("panel view: a picture is whole in its place, a missing one leaves it empty") {
    HeadlessDraw h(300, 100);
    REQUIRE(h.ok);
    const std::string json = R"({"panel":"p","pad":0,"radius":0,"background":"#0000ff","layout":{"picture":"a.png","width":60,"height":20}})";
    std::vector<uint8_t> pixels;
    for (int i = 0; i < 4; ++i) pixels.insert(pixels.end(), {0, 0, 255, 255});
    const auto red = std::make_shared<const FileIcon>(L"a.png", 2, 2, std::move(pixels));
    const auto with = MakePanel(json, [&](const std::string& path) { return path == "a.png" ? red : nullptr; });
    DrawPanel(h, *with);
    Near(h.Pixel(30, 10), 1, 0, 0);
    Near(h.Pixel(10, 10), 0, 0, 1);  // square, so not stretched to 60
    HeadlessDraw other(300, 100);    // another graphics device, as after a lost one
    REQUIRE(other.ok);
    DrawPanel(other, *with);
    Near(other.Pixel(30, 10), 1, 0, 0);
    const auto without = MakePanel(json);
    CHECK(DrawPanel(h, *without).width == 60);
    Near(h.Pixel(30, 10), 0, 0, 1);
}

TEST_CASE("canvas: a clip cuts at its box, moves with the offset and ends with its scope") {
    HeadlessDraw h(100, 40);
    REQUIRE(h.ok);
    struct Clipped {
        void Draw(Canvas& canvas, const Theme&, float) {
            const Color red{1, 0, 0, 1}, blue = Color{0, 0, 1, 1};
            const Rect  all{-100, 0, 100, 20};
            {
                const auto moved = canvas.Offset(10, 0);
                const auto outer = canvas.Clip({0, 0, 30.5f, 20}, Edge::Smooth);
                canvas.Fill(all, 0, red);
                {
                    const auto inner = canvas.Clip({10, 0, 60, 10}, Edge::Hard);
                    canvas.Fill(all, 0, blue);
                }
                canvas.Fill({0, 15, 100, 20}, 0, blue);  // the outer one still holds
            }
            {
                const auto hard = canvas.Clip({60, 0, 70.3f, 20}, Edge::Hard);
                canvas.Fill(all, 0, red);
            }
            canvas.Fill({80, 30, 100, 40}, 0, blue);
        }
    } clipped;
    h.Draw(clipped);
    CHECK(h.Pixel(9, 5).a == 0);
    Near(h.Pixel(10, 5), 1, 0, 0);
    Near(h.Pixel(19, 5), 1, 0, 0);
    Near(h.Pixel(20, 5), 0, 0, 1);
    Near(h.Pixel(20, 12), 1, 0, 0);
    Near(h.Pixel(39, 17), 0, 0, 1);
    const float half = h.Pixel(40, 12).a;  // half inside: blended
    CHECK(half > 0.3f);
    CHECK(half < 0.7f);
    CHECK(h.Pixel(41, 17).a == 0);
    CHECK(h.Pixel(59, 5).a == 0);
    CHECK(h.Pixel(69, 5).a == 1);
    CHECK(h.Pixel(70, 5).a == 0);  // a hard edge falls on a whole pixel
    Near(h.Pixel(90, 35), 0, 0, 1);
}

TEST_CASE("canvas: a fill leaves its holes open, also where they overlap or reach outside it") {
    HeadlessDraw h(120, 60);
    REQUIRE(h.ok);
    struct Dimmed {
        void Draw(Canvas& canvas, const Theme&, float) {
            Path triangle;
            triangle.Move({80, 10});
            triangle.Line({100, 10});
            triangle.Line({80, 30});
            triangle.Close();
            const std::vector<Hole> holes{{{10, 10, 40, 40}, 10, {}}, {{30, 10, 60, 40}, 0, {}}, {{}, 0, triangle}, {{90, 40, 200, 200}, 0, {}}};
            const auto              moved = canvas.Offset(10, 0);
            canvas.FillExcept({0, 0, 100, 50}, holes, Color{1, 0, 0, 0.5f});
        }
    } dimmed;
    h.Draw(dimmed);
    const auto open = [&](UINT x, UINT y) { return h.Pixel(x, y).a == 0; };
    CHECK(h.Pixel(15, 5).a == doctest::Approx(0.5).epsilon(0.01));
    CHECK_FALSE(open(20, 10));  // the round corner
    CHECK(open(30, 25));
    CHECK(open(45, 25));        // in both holes
    CHECK(open(65, 25));
    CHECK_FALSE(open(75, 25));
    CHECK(open(92, 12));        // the outline
    CHECK_FALSE(open(108, 28));
    CHECK(open(105, 45));       // the hole over the edge
    CHECK(open(5, 5));          // and nothing beside the fill
    CHECK(open(50, 55));
}

TEST_CASE("ui: the screen frame leaves a rounded box open, at most as round as it is wide") {
    const Rect screen{0, 0, 1000, 600};
    const Hole corners = ScreenFrameHole(screen, 0, 24);  // no border: only the corners are filled
    CHECK(corners.box.left == 0);
    CHECK(corners.box.bottom == 600);
    CHECK(corners.radius == 24);
    const Hole ring = ScreenFrameHole(screen, 8, 24);
    CHECK(ring.box.left == 8);
    CHECK(ring.box.right == 992);
    CHECK(ScreenFrameHole(screen, 8, 5000).radius == 292);
    CHECK(ScreenFrameHole(screen, -5, 24).box.top == 0);

    HeadlessDraw h(200, 100);
    REQUIRE(h.ok);
    struct Frame {
        float thickness;
        void  Draw(Canvas& canvas, const Theme&, float) {
            const Rect all{0, 0, 200, 100};
            const Hole inside = ScreenFrameHole(all, thickness, 24);
            canvas.FillExcept(all, {&inside, 1}, Color{1, 0, 0, 1});
        }
    } bare{0}, border{8};
    h.Draw(bare);
    for (const auto [x, y] : {std::pair{1u, 1u}, {198u, 1u}, {1u, 98u}, {198u, 98u}}) CHECK(h.Pixel(x, y).a == 1);
    for (const auto [x, y] : {std::pair{100u, 0u}, {100u, 99u}, {0u, 50u}, {199u, 50u}, {100u, 50u}}) CHECK(h.Pixel(x, y).a == 0);
    h.Draw(border);
    for (const auto [x, y] : {std::pair{100u, 7u}, {100u, 92u}, {7u, 50u}, {192u, 50u}, {9u, 9u}}) CHECK(h.Pixel(x, y).a == 1);
    for (const auto [x, y] : {std::pair{100u, 8u}, {100u, 91u}, {8u, 50u}, {191u, 50u}}) CHECK(h.Pixel(x, y).a == 0);
}

TEST_CASE("canvas: text outside a clip reads as hidden") {
    HeadlessDraw h(200, 100);
    REQUIRE(h.ok);
    struct Texts {
        void Draw(Canvas& canvas, const Theme& t, float) {
            const TextFont* const font = t.Font(TypeRole::Body);
            const Color           white = Color{1, 1, 1, 1};
            canvas.Text(L"before", font, {0, 0, 100, 20}, white);
            const auto moved = canvas.Offset(0, 40);
            const auto clip = canvas.Clip({0, 0, 200, 20}, Edge::Smooth);
            canvas.Text(L"inside", font, {0, 0, 100, 20}, white);
            canvas.Text(L"above", font, {0, -40, 100, -20}, white);
        }
    } texts;
    DrawProbe probe;
    g_draw_probe = &probe;
    h.Draw(texts);
    g_draw_probe = nullptr;
    REQUIRE(probe.texts.size() == 3);
    CHECK_FALSE(probe.texts[0].occluded);
    CHECK_FALSE(probe.texts[1].occluded);
    CHECK(probe.texts[2].occluded);
}

TEST_CASE("canvas: a round clip cuts the corners and hides the text outside it") {
    HeadlessDraw h(200, 60);
    REQUIRE(h.ok);
    struct Rounded {
        void Draw(Canvas& canvas, const Theme& t, float) {
            const auto moved = canvas.Offset(10, 0);
            {
                const auto clip = canvas.ClipRound({0, 0, 40, 40}, 12);
                canvas.Fill({-10, 0, 100, 60}, 0, Color{1, 0, 0, 1});
                canvas.Text(L"in", t.Font(TypeRole::Body), {5, 5, 40, 25}, Color{1, 0, 0, 1});
                canvas.Text(L"out", t.Font(TypeRole::Body), {60, 5, 100, 25}, Color{1, 0, 0, 1});
            }
            canvas.Fill({80, 0, 100, 40}, 0, Color{0, 0, 1, 1});
        }
    } rounded;
    DrawProbe probe;
    g_draw_probe = &probe;
    h.Draw(rounded);
    g_draw_probe = nullptr;
    CHECK(h.Pixel(10, 0).a == 0);  // the corner
    CHECK(h.Pixel(9, 20).a == 0);
    Near(h.Pixel(10, 20), 1, 0, 0);
    Near(h.Pixel(30, 20), 1, 0, 0);
    CHECK(h.Pixel(50, 20).a == 0);
    Near(h.Pixel(100, 20), 0, 0, 1);  // over with its scope
    REQUIRE(probe.texts.size() == 2);
    CHECK_FALSE(probe.texts[0].occluded);
    CHECK(probe.texts[1].occluded);
}

TEST_CASE("canvas: a picture draws again, and on another device only if it kept its pixels") {
    HeadlessDraw h(40, 40), other(40, 40);
    REQUIRE(h.ok);
    REQUIRE(other.ok);
    struct Picture {
        std::shared_ptr<Image> image;
        bool                   drawn = false;
        void Draw(Canvas& canvas, const Theme&, float) { drawn = canvas.Draw(*image, {10, 10, 30, 30}); }
    };
    const auto red = [](uint8_t alpha) {
        std::vector<uint8_t> bgra;
        for (int i = 0; i < 4; ++i) bgra.insert(bgra.end(), {0, 0, 255, alpha});
        return bgra;
    };
    CHECK(Image::FromPixels(0, 0, {}, true, true) == nullptr);
    CHECK(Image::FromPixels(2, 3, red(255), true, true) == nullptr);
    Picture freed{Image::FromPixels(2, 2, red(0), true, false)}, kept{Image::FromPixels(2, 2, red(255), false, true)};
    CHECK(freed.image->size().width == 2);
    for (int i = 0; i < 2; ++i) {
        h.Draw(freed);
        CHECK(freed.drawn);
        Near(h.Pixel(20, 20), 1, 0, 0);  // opaque: its alpha of 0 means nothing
        CHECK(h.Pixel(20, 20).a == 1);
        CHECK(h.Pixel(9, 20).a == 0);
        CHECK(h.Pixel(30, 20).a == 0);
    }
    h.Draw(kept);
    CHECK(kept.drawn);
    other.Draw(freed);
    CHECK_FALSE(freed.drawn);
    CHECK(other.Pixel(20, 20).a == 0);
    other.Draw(kept);
    CHECK(kept.drawn);
    Near(other.Pixel(20, 20), 1, 0, 0);
}

TEST_CASE("canvas: a player's picture shows what its texture holds now, opaque, on its own device") {
    using Microsoft::WRL::ComPtr;
    HeadlessDraw h(40, 40), other(40, 40);
    REQUIRE(h.ok);
    REQUIRE(other.ok);
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = 4;
    desc.Height = 2;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;  // as the player's
    ComPtr<ID3D11Texture2D> texture;
    REQUIRE(SUCCEEDED(h.d3d->CreateTexture2D(&desc, nullptr, &texture)));
    ComPtr<IDXGISurface> surface;
    REQUIRE(SUCCEEDED(texture.As(&surface)));
    ComPtr<ID3D11DeviceContext> d3d;
    h.d3d->GetImmediateContext(&d3d);
    const auto put = [&](uint32_t bgra) {
        const std::vector<uint32_t> pixels(8, bgra);
        d3d->UpdateSubresource(texture.Get(), 0, nullptr, pixels.data(), 16, 0);
    };
    struct Picture {
        std::shared_ptr<Image> image;
        bool                   drawn = false;
        void Draw(Canvas& canvas, const Theme&, float) { drawn = canvas.Draw(*image, {10, 10, 30, 30}); }
    } picture{ImageOf(surface.Get())};
    CHECK(ImageOf(nullptr) == nullptr);
    REQUIRE(picture.image);
    CHECK(picture.image->size().width == 4);
    CHECK(picture.image->size().height == 2);
    put(0x00FF0000);  // red, its alpha 0
    h.Draw(picture);
    CHECK(picture.drawn);
    Near(h.Pixel(20, 20), 1, 0, 0);
    put(0x000000FF);
    h.Draw(picture);
    CHECK(picture.drawn);
    Near(h.Pixel(20, 20), 0, 0, 1);
    other.Draw(picture);
    CHECK_FALSE(picture.drawn);
    CHECK(other.Pixel(20, 20).a == 0);
}

TEST_CASE("canvas: a dashed outline has gaps, a plain one none") {
    HeadlessDraw h(100, 100);
    REQUIRE(h.ok);
    struct Outline {
        bool dashed = false;
        void Draw(Canvas& canvas, const Theme&, float) { canvas.Stroke({10, 10, 90, 90}, 0, Color{1, 0, 0, 1}, 2, dashed); }
    } outline;
    const auto drawn = [&] {
        h.Draw(outline);
        int n = 0;
        for (int x = 12; x < 82; ++x) n += h.Pixel(x, 10).a > 0.5f;  // five dashes and gaps of 8 and 6 pixels
        return n;
    };
    CHECK(drawn() == 70);
    outline.dashed = true;
    CHECK(drawn() == 40);
}

TEST_CASE("canvas: a path fills its inside, an arc curving the way it was told") {
    HeadlessDraw h(100, 100);
    REQUIRE(h.ok);
    struct Shape {
        bool clockwise = true;
        void Draw(Canvas& canvas, const Theme&, float) {
            Path path;  // a square whose top right corner bulges out or is scooped out
            path.Move({10, 10});
            path.Line({50, 10});
            path.Arc({90, 50}, 40, clockwise);
            path.Line({90, 90});
            path.Line({10, 90});
            path.Close();
            canvas.FillPath(path, Color{1, 0, 0, 1});
        }
    } shape;
    h.Draw(shape);
    Near(h.Pixel(20, 80), 1, 0, 0);
    Near(h.Pixel(70, 30), 1, 0, 0);
    CHECK(h.Pixel(88, 12).a == 0);
    CHECK(h.Pixel(5, 50).a == 0);
    shape.clockwise = false;
    h.Draw(shape);
    Near(h.Pixel(20, 80), 1, 0, 0);
    CHECK(h.Pixel(70, 30).a == 0);
}

TEST_CASE("canvas: a path is filled only within a box, and cuts what is drawn inside it") {
    HeadlessDraw h(100, 100);
    REQUIRE(h.ok);
    struct Shape {
        bool clip = false;
        void Draw(Canvas& canvas, const Theme& t, float) {
            Path path;  // the lower left half of a square
            path.Move({10, 10});
            path.Line({90, 90});
            path.Line({10, 90});
            path.Close();
            const Rect within{0, 50, 100, 70};
            if (!clip) return canvas.FillPath(path, Color{1, 0, 0, 1}, &within);
            {
                const auto cut = canvas.ClipPath(path, {10, 10, 90, 90});
                canvas.Fill({0, 0, 100, 100}, 0, Color{1, 0, 0, 1});
                canvas.Text(L"out", t.Font(TypeRole::Body), {92, 5, 100, 25}, Color{1, 0, 0, 1});
            }
            canvas.Fill({80, 0, 100, 20}, 0, Color{0, 0, 1, 1});
        }
    } shape;
    h.Draw(shape);
    Near(h.Pixel(20, 60), 1, 0, 0);
    CHECK(h.Pixel(20, 45).a == 0);
    CHECK(h.Pixel(20, 75).a == 0);
    CHECK(h.Pixel(80, 60).a == 0);
    shape.clip = true;
    DrawProbe probe;
    g_draw_probe = &probe;
    h.Draw(shape);
    g_draw_probe = nullptr;
    Near(h.Pixel(20, 45), 1, 0, 0);
    CHECK(h.Pixel(80, 60).a == 0);
    CHECK(h.Pixel(5, 95).a == 0);
    Near(h.Pixel(90, 10), 0, 0, 1);  // over with its scope
    REQUIRE(probe.texts.size() == 1);
    CHECK(probe.texts[0].occluded);
}

TEST_CASE("canvas: a path's line is open, with round ends") {
    HeadlessDraw h(100, 100);
    REQUIRE(h.ok);
    struct Bend {
        void Draw(Canvas& canvas, const Theme&, float) {
            Path path;
            path.Move({20, 20});
            path.Line({80, 20});
            path.Line({80, 80});
            canvas.StrokePath(path, Color{1, 0, 0, 1}, 12);
        }
    } bend;
    h.Draw(bend);
    Near(h.Pixel(50, 20), 1, 0, 0);
    Near(h.Pixel(80, 50), 1, 0, 0);
    Near(h.Pixel(16, 20), 1, 0, 0);  // past the first point
    CHECK(h.Pixel(14, 14).a == 0);
    CHECK(h.Pixel(85, 14).a < 0.5f);  // the corner is round too
    CHECK(h.Pixel(50, 50).a == 0);   // not closed, not filled
}

TEST_CASE("canvas: a fade takes what is in it as one picture") {
    HeadlessDraw h(100, 100);
    REQUIRE(h.ok);
    struct Faded {
        void Draw(Canvas& canvas, const Theme&, float) {
            {
                const auto half = canvas.Fade(0.5f);
                canvas.Fill({0, 0, 60, 60}, 0, Color{1, 0, 0, 1});
                canvas.Fill({20, 20, 80, 80}, 0, Color{0, 0, 1, 1});
            }
            canvas.Fill({90, 90, 100, 100}, 0, Color{0, 0, 1, 1});
        }
    } faded;
    h.Draw(faded);
    CHECK(h.Pixel(40, 40).a == doctest::Approx(0.5f).epsilon(0.02));
    CHECK(h.Pixel(40, 40).r == 0);  // the red below doesn't show through
    CHECK(h.Pixel(95, 95).a == 1);
}

TEST_CASE("canvas: a kept text measures itself, digits of one width, and is cut at its box") {
    HeadlessDraw h(200, 60);
    REQUIRE(h.ok);
    const auto width = [&](const wchar_t* s) {
        const auto text = h.theme.LayOut(s, L"", 400, 20, TextAlign::Leading);
        REQUIRE(text);
        return text->Measure();
    };
    CHECK(width(L"111").width_trailing == width(L"888").width_trailing);
    CHECK(width(L"a  ").width_trailing > width(L"a  ").width);
    CHECK(width(L"a").height > 20);
    struct Kept {
        std::unique_ptr<TextLayout> text;
        bool                        cut = true;
        void Draw(Canvas& canvas, const Theme&, float) { canvas.Text(*text, {10, 10}, Color{1, 0, 0, 1}, cut); }
    } kept{h.theme.LayOut(L"WWWWWWWWWWWW", L"", 700, 20, TextAlign::Leading)};
    REQUIRE(kept.text);
    const auto drawn = [&](int left, int top, int right, int bottom) {
        h.Draw(kept);
        int n = 0;
        for (int y = top; y < bottom; ++y)
            for (int x = left; x < right; ++x) n += h.Pixel(x, y).a > 0;
        return n;
    };
    CHECK(drawn(150, 0, 200, 60) > 0);
    kept.text->SetWidth(80);
    CHECK(kept.text->Measure().width <= 80);
    CHECK(drawn(10, 0, 90, 60) > 0);
    CHECK(drawn(91, 0, 200, 60) == 0);  // ends in "..."
    kept.text->SetHeight(12);
    CHECK(drawn(0, 23, 200, 60) == 0);
    kept.cut = false;
    CHECK(drawn(0, 23, 200, 60) > 0);
}

TEST_CASE("canvas: a gradient runs from its first point to its last, inside round corners") {
    HeadlessDraw h(100, 100);
    REQUIRE(h.ok);
    struct Ramp {
        Point to{90, 10};
        void Draw(Canvas& canvas, const Theme&, float) {
            const GradientStop stops[] = {{0, Color{1, 0, 0, 1}}, {1, Color{0, 0, 1, 1}}};
            canvas.FillGradient({10, 10, 90, 90}, 20, {10, 10}, to, stops);
        }
    } ramp;
    h.Draw(ramp);
    CHECK(h.Pixel(12, 50).r > 0.9f);
    CHECK(h.Pixel(87, 50).b > 0.9f);
    CHECK(h.Pixel(50, 30).r == doctest::Approx(h.Pixel(50, 70).r));
    CHECK(h.Pixel(11, 11).a == 0);
    ramp.to = {10, 90};
    h.Draw(ramp);
    CHECK(h.Pixel(50, 12).r > 0.9f);
    CHECK(h.Pixel(50, 87).b > 0.9f);
}

TEST_CASE("canvas: a shadow is blurred again for another colour or device, not for another place") {
    HeadlessDraw h(100, 100), other(100, 100);
    REQUIRE(h.ok);
    REQUIRE(other.ok);
    struct Caster {
        ShadowCache cache;
        Rect box{30, 30, 60, 60};
        Color color{1, 0, 0, 1};
        void Draw(Canvas& canvas, const Theme&, float) { canvas.Shadow(cache, box, 4, 3, 5, color); }
    } caster;
    const int before = ShadowCache::RendersForTest();
    h.Draw(caster);
    CHECK(h.Pixel(45, 50).r > 0.9f);
    CHECK(h.Pixel(45, 66).a > h.Pixel(45, 28).a);  // it lies lower than its box
    caster.box = {40, 30, 70, 60};
    h.Draw(caster);
    CHECK(ShadowCache::RendersForTest() == before + 1);
    caster.color = Color{0, 0, 1, 1};
    h.Draw(caster);
    CHECK(h.Pixel(55, 50).b > 0.9f);
    CHECK(ShadowCache::RendersForTest() == before + 2);
    other.Draw(caster);
    CHECK(other.Pixel(55, 50).b > 0.9f);
    CHECK(ShadowCache::RendersForTest() == before + 3);
}

TEST_CASE("canvas: a copied theme draws its icons on another device") {
    HeadlessDraw h(48, 48), other(48, 48);
    REQUIRE(h.ok);
    REQUIRE(other.ok);
    struct Mark {
        bool drawn = false;
        void Draw(Canvas& canvas, const Theme& t, float) {
            drawn = canvas.Icon(t.icons, IconType::Close, 24, 24, 48, Color{1, 1, 1, 1}, nullptr);
        }
    } mark;
    h.Draw(mark);
    CHECK(mark.drawn);
    CHECK(h.Pixel(24, 24).a > 0.9f);
    const Theme copy = h.theme;
    other.theme = copy;
    other.Draw(mark);
    CHECK(mark.drawn);
    CHECK(other.Pixel(24, 24).a > 0.9f);
    h.Draw(mark);  // the original keeps its own
    CHECK(mark.drawn);
}

TEST_CASE("canvas: a part of a picture fills the box") {
    HeadlessDraw h(40, 40);
    REQUIRE(h.ok);
    struct Part {
        std::shared_ptr<Image> image;
        const Rect*            from = nullptr;
        float                  radius = 0, opacity = 1;
        void Draw(Canvas& canvas, const Theme&, float) { canvas.Draw(*image, {10, 10, 30, 30}, radius, opacity, Scaling::Linear, from); }
    };
    std::vector<uint8_t> bgra;  // red on the left half, blue on the right
    for (int y = 0; y < 8; ++y)
        for (int x = 0; x < 8; ++x) {
            if (x < 4) bgra.insert(bgra.end(), {0, 0, 255, 255});
            else bgra.insert(bgra.end(), {255, 0, 0, 255});
        }
    Part part{Image::FromPixels(8, 8, bgra, true, true)};
    h.Draw(part);
    Near(h.Pixel(12, 20), 1, 0, 0);
    Near(h.Pixel(27, 20), 0, 0, 1);
    const Rect right{5, 1, 7, 7};
    part.from = &right;
    h.Draw(part);
    Near(h.Pixel(12, 20), 0, 0, 1);
    Near(h.Pixel(27, 20), 0, 0, 1);
    CHECK(h.Pixel(9, 20).a == 0);
    CHECK(h.Pixel(30, 20).a == 0);
    CHECK(h.Pixel(10, 10).a == 1);
    part.opacity = 0.5f;
    h.Draw(part);
    CHECK(h.Pixel(20, 20).a == doctest::Approx(0.5).epsilon(0.02));
    part.radius = 8;  // the same part, its corners cut
    h.Draw(part);
    CHECK(h.Pixel(20, 20).a == doctest::Approx(0.5).epsilon(0.02));
    CHECK(h.Pixel(10, 10).a == 0);
    part.opacity = 1;
    h.Draw(part);
    Near(h.Pixel(12, 20), 0, 0, 1);
    Near(h.Pixel(27, 20), 0, 0, 1);
    CHECK(h.Pixel(9, 20).a == 0);
    CHECK(h.Pixel(30, 20).a == 0);
}

TEST_CASE("ui: a picture in its box is drawn again on another device") {
    HeadlessDraw h(40, 40), other(40, 40);
    REQUIRE(h.ok);
    REQUIRE(other.ok);
    struct Boxed {
        PictureBox box;
        void Draw(Canvas& canvas, const Theme& t, float s) { box.Draw(canvas, t, s, {10, 10, 30, 30}, t.color.card); }
    };
    // Shorter than its size says: the glyph's box stands in, a faint tint.
    Boxed red{{std::make_shared<const FileIcon>(FileIcon{L"red.png", 1, 1, {0, 0, 255, 255}}), IconType::Puzzle, AddonTint("a")}},
        cut{{std::make_shared<const FileIcon>(FileIcon{L"cut.png", 2, 2, {0, 0, 255, 255}}), IconType::Puzzle, AddonTint("a")}};
    for (HeadlessDraw* d : {&h, &other}) {
        d->Draw(red);
        Near(d->Pixel(13, 20), 1, 0, 0);
        CHECK(d->Pixel(13, 20).a == 1);
        CHECK(d->Pixel(10, 10).a < 0.5f);
        d->Draw(cut);
        CHECK(d->Pixel(13, 20).a < 0.5f);
    }
}

TEST_CASE("ui: an icon is as see-through as the colour it is drawn with") {
    HeadlessDraw d(48, 48);
    REQUIRE(d.ok);
    struct Icon {
        float alpha;
        void Draw(Canvas& canvas, const Theme& t, float) {
            DrawIcon(canvas, t, IconType::Kill, 24, 24, 48, Color{1, 1, 1, alpha});
        }
    };
    // The strongest pixel on the row through the middle, where the ring and its ticks cross.
    const auto strongest = [&](float alpha) {
        Icon icon{alpha};
        d.Draw(icon);
        float most = 0;
        for (UINT x = 0; x < d.width; ++x) most = (std::max)(most, d.Pixel(x, 24).a);
        return most;
    };
    CHECK(strongest(1.0f) > 0.95f);
    CHECK(strongest(0.4f) == doctest::Approx(0.4f).epsilon(0.05));
    CHECK(strongest(1.0f) > 0.95f);  // the icon is shared: the last use's opacity doesn't stay
}

TEST_CASE("ui: every icon draws") {
    HeadlessDraw d(48, 48);
    REQUIRE(d.ok);
    struct Icon {
        IconType type;
        void Draw(Canvas& canvas, const Theme& t, float) {
            DrawIcon(canvas, t, type, 24, 24, 48, Color{1, 1, 1, 1});
        }
    };
    for (int i = 1; i < static_cast<int>(IconType::Count); ++i) {
        CAPTURE(i);
        Icon icon{static_cast<IconType>(i)};
        d.Draw(icon);
        float most = 0;
        for (UINT y = 0; y < d.height; ++y)
            for (UINT x = 0; x < d.width; ++x) most = (std::max)(most, d.Pixel(x, y).a);
        CHECK(most > 0.9f);
    }
}

TEST_CASE("ui: release notes read as headings, bullets and paragraphs") {
    const std::string md =
        "### Added\r\n\r\n- `ombra help` lists every command\r\n  with one line each.\r\n\r\n"
        "* A **bold** claim and a [link](https://example.com/x).\n\n"
        "Plain words\nrunning on.\n## Fixed\n- One\n- Two\n#\n";
    const std::vector<NoteBlock> b = ParseReleaseNotes(md);
    REQUIRE(b.size() == 7);
    CHECK((b[0].kind == NoteBlock::Kind::Heading && b[0].text == L"Added"));
    CHECK((b[1].kind == NoteBlock::Kind::Bullet && b[1].text == L"ombra help lists every command with one line each."));
    CHECK((b[2].kind == NoteBlock::Kind::Bullet && b[2].text == L"A bold claim and a link."));
    CHECK((b[3].kind == NoteBlock::Kind::Text && b[3].text == L"Plain words running on."));
    CHECK((b[4].kind == NoteBlock::Kind::Heading && b[4].text == L"Fixed"));
    // Two bullets with no blank line between them stay two; an empty heading is dropped.
    CHECK((b[5].kind == NoteBlock::Kind::Bullet && b[5].text == L"One"));
    CHECK((b[6].kind == NoteBlock::Kind::Bullet && b[6].text == L"Two"));
    CHECK(ParseReleaseNotes("").empty());
    CHECK(ParseReleaseNotes("#\n\n   \n").empty());
    // An issue number is no heading, at a line's start or wrapping a bullet.
    const auto issue = ParseReleaseNotes("#12 fixed\n\n- Saves work\n  #13 too");
    REQUIRE(issue.size() == 2);
    CHECK((issue[0].kind == NoteBlock::Kind::Text && issue[0].text == L"#12 fixed"));
    CHECK((issue[1].kind == NoteBlock::Kind::Bullet && issue[1].text == L"Saves work #13 too"));
}

TEST_CASE("ui: Home offers an update only once there is one to take") {
    UpdateView u;
    u.latest = "0.2.9";
    u.page_url = "https://example.com/v0.2.9";
    const auto offer = [&](const char* state, const char* kind) {
        u.state = state;
        u.kind = kind;
        return HomeUpdateOffer(u);
    };
    CHECK(offer("ready", "installer") == UpdateOffer::Install);
    CHECK(offer("available", "installer") == UpdateOffer::Download);  // its download failed
    CHECK(offer("available", "portable") == UpdateOffer::Download);
    CHECK(offer("available", "scoop") == UpdateOffer::Scoop);
    for (const char* busy : {"checking", "downloading", "installing", "failed", "up_to_date", "off", "unreachable"})
        CHECK(offer(busy, "installer") == UpdateOffer::None);
    u.latest.clear();
    CHECK(offer("ready", "installer") == UpdateOffer::None);

    // update_status's notes, newest first, as the engine sends them.
    const JsonValue resp = ombra::ParseJson(
        R"({"state":"available","latest":"0.2.9","install_kind":"portable","notes_more":true,)"
        R"("notes":[{"version":"0.2.9","body":"- a"},{"version":"","body":"x"},{"version":"0.2.8"}]})");
    const UpdateView v = ParseUpdateView(resp);
    REQUIRE(v.notes.size() == 2);
    CHECK((v.notes[0].version == "0.2.9" && v.notes[0].body == "- a"));
    CHECK((v.notes[1].version == "0.2.8" && v.notes[1].body.empty()));
    CHECK(v.notes_more);
}

TEST_CASE("ui: Home's update plate opens the notes, which scroll and answer like a modal") {
    HeadlessDraw h(1280, 800);
    REQUIRE(h.ok);
    struct SentHost : FakeScreenHost {
        std::vector<JsonValue> sent;  // never answered
        void RequestAsync(JsonValue req, uint32_t, std::function<void(std::optional<JsonValue>)>) override {
            sent.push_back(std::move(req));
        }
    } host;
    REQUIRE(host.GetTheme().InitFonts());
    HomeScreen screen(&host);
    screen.UpdateState(nullptr, nullptr);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    const float plain = screen.Measure(1280, 800, 1.0f, 1000).height;

    UpdateView v;
    v.state = "ready";
    v.kind = "installer";
    v.current = "0.2.7";
    v.latest = "0.2.9";
    std::string long_body;
    for (int i = 0; i < 40; ++i) long_body += "- A change worth a line of its own, number " + std::to_string(i) + ".\n";
    v.notes = {{"0.2.9", long_body}, {"0.2.8", "### Fixed\n- One fix."}};
    screen.SeedUpdateForSnapshot(v);
    CHECK(screen.Measure(1280, 800, 1.0f, 1000).height > plain);  // the plate's room under the tiles
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    DrawProbe probe;
    g_draw_probe = &probe;
    h.dc->BeginDraw();
    Canvas canvas = h.Frame();
    screen.Draw(canvas, host.GetTheme(), 1.0f);
    REQUIRE(SUCCEEDED(h.dc->EndDraw()));
    g_draw_probe = nullptr;
    const DrawnText* head = nullptr;
    const DrawnText* update_now = nullptr;
    for (const auto& t : probe.texts) {
        if (t.text == L"Ombra 0.2.9 is ready") head = &t;
        if (t.text == L"Update now") update_now = &t;
    }
    REQUIRE(head);
    REQUIRE(update_now);
    CHECK(head->rect.top > screen.HintBarBoundsForTest().bottom);  // under the hint's plate

    // Update now opens the notes first; nothing reaches the engine until the sheet's own button.
    const Point at{(update_now->rect.left + update_now->rect.right) / 2, (update_now->rect.top + update_now->rect.bottom) / 2};
    host.sent.clear();
    screen.OnMouseDown(at);
    screen.OnMouseUp(at);
    REQUIRE(host.sheet);
    CHECK(host.sent.empty());
    auto* sheet = dynamic_cast<NotesSheet*>(host.sheet.get());
    REQUIRE(sheet);
    CHECK(sheet->subtitle == L"You have 0.2.7. 2 releases since.");
    REQUIRE(sheet->sections.size() == 2);
    CHECK(sheet->sections[0].heading == L"Ombra 0.2.9");
    CHECK(sheet->sections[0].blocks.size() == 40);

    // Taller than the window: the notes scroll inside a card that fits it.
    sheet->visible = true;
    sheet->bounds = Rect{0, 0, 1280, 800};
    h.Draw(*sheet);
    CHECK(sheet->MaxScroll() > 0);
    CHECK(sheet->ViewForTest().bottom < 800);
    CHECK(sheet->OnWheel({}, -3.0f));
    CHECK(sheet->Scroll() == doctest::Approx(120.0f));
    CHECK(sheet->OnWheel({}, 30.0f));  // back to the top, no further
    CHECK(sheet->Scroll() == 0.0f);
    CHECK_FALSE(sheet->OnWheel({}, 1.0f));
    CHECK(sheet->OnKeyDown(VK_END));
    CHECK(sheet->Scroll() == doctest::Approx(sheet->MaxScroll()));
    CHECK(sheet->last_result == ModalDialog::Result::None);
    CHECK(sheet->OnKeyDown(VK_ESCAPE));
    CHECK(sheet->last_result == ModalDialog::Result::Cancel);
}

TEST_CASE("ui: Home says a game in exclusive fullscreen can't be recorded, and offers the fix") {
    HeadlessDraw h(1280, 800);
    REQUIRE(h.ok);
    struct AnsweringHost : FakeScreenHost {
        std::vector<JsonValue> unticks;
        std::optional<JsonValue> answer;
        void RequestAsync(JsonValue req, uint32_t, std::function<void(std::optional<JsonValue>)> done) override {
            const auto* type = req.Find("type");
            if (!type || type->str != "untick_fullscreen_flag") return;
            unticks.push_back(std::move(req));
            done(answer);
        }
    } host;
    REQUIRE(host.GetTheme().InitFonts());
    HomeScreen screen(&host);
    const auto status = [&](const char* target, bool enabled, bool armed, const char* flag, bool fixed,
                            const char* name = "Game") {
        JsonValue e = JsonValue::MakeObject();
        e.Set("game", JsonValue::MakeStr(name));
        e.Set("exe", JsonValue::MakeStr("C:\\Games\\game.exe"));
        e.Set("flag", JsonValue::MakeStr(flag));
        e.Set("fixed", JsonValue::MakeBool(fixed));
        JsonValue s = JsonValue::MakeObject();
        s.Set("enabled", JsonValue::MakeBool(enabled));
        s.Set("armed", JsonValue::MakeBool(armed));
        s.Set("target", JsonValue::MakeStr(target));
        s.Set("exclusive_fullscreen", std::move(e));
        screen.UpdateState(&s, nullptr);
        screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    };
    const auto draw = [&] {
        DrawProbe probe;
        g_draw_probe = &probe;
        h.dc->BeginDraw();
        Canvas canvas = h.Frame();
        screen.Draw(canvas, host.GetTheme(), 1.0f);
        const HRESULT hr = h.dc->EndDraw();
        g_draw_probe = nullptr;
        REQUIRE(SUCCEEDED(hr));
        return probe.texts;
    };
    const auto find = [](const std::vector<DrawnText>& texts, const wchar_t* text) -> const DrawnText* {
        for (const auto& t : texts) {
            if (t.text == text) return &t;
        }
        return nullptr;
    };
    const auto open = [&]() -> NotesSheet* {
        host.sheet.reset();
        const auto texts = draw();
        const DrawnText* button = find(texts, L"How to fix");
        if (!button) return nullptr;
        const Point at{(button->rect.left + button->rect.right) / 2, (button->rect.top + button->rect.bottom) / 2};
        screen.OnMouseDown(at);
        screen.OnMouseUp(at);
        return dynamic_cast<NotesSheet*>(host.sheet.get());
    };
    const wchar_t* const kHeadline = L"Game can't be recorded in this fullscreen mode";

    // The plate goes before an update's.
    UpdateView v;
    v.state = "ready";
    v.kind = "installer";
    v.latest = "0.2.9";
    screen.SeedUpdateForSnapshot(v);
    status("game", true, false, "user", false);
    CHECK(screen.ReplayDetailForTest() == L"Paused for this game");
    auto texts = draw();
    CHECK(find(texts, kHeadline));
    CHECK_FALSE(find(texts, L"Ombra 0.2.9 is ready"));
    CHECK_FALSE(find(texts, L"What's new"));

    // A row too narrow for a long name keeps the message and drops the name.
    status("game", true, false, "user", false, "A Game With A Very Long Name That Goes On And On, Remastered Definitive Anniversary Edition");
    screen.Layout(Rect{0, 0, 900, 800}, 1.0f);
    CHECK(find(draw(), L"This game can't be recorded in this fullscreen mode"));
    status("game", true, false, "user", false);

    // A box ticked for this user: Ombra unticks it, for that exe, and then asks for a restart.
    NotesSheet* sheet = open();
    REQUIRE(sheet);
    CHECK(sheet->confirm_text == L"Untick it");
    CHECK(host.unticks.empty());
    JsonValue ok = JsonValue::MakeObject();
    ok.Set("ok", JsonValue::MakeBool(true));
    host.answer = ok;
    REQUIRE(sheet->on_confirm);
    sheet->on_confirm();
    REQUIRE(host.unticks.size() == 1);
    CHECK(host.unticks[0].Find("exe")->str == "C:\\Games\\game.exe");
    texts = draw();
    CHECK(find(texts, L"Restart Game to record it"));
    CHECK_FALSE(find(texts, L"How to fix"));

    // Refused, or no answer: the steps to do it by hand.
    status("game", true, false, "user", false);
    sheet = open();
    REQUIRE(sheet);
    host.answer.reset();
    auto refused = std::move(host.sheet);
    sheet->on_confirm();
    sheet = dynamic_cast<NotesSheet*>(host.sheet.get());
    REQUIRE(sheet);
    CHECK(sheet->confirm_text == L"Close");
    CHECK_FALSE(sheet->on_confirm);
    CHECK(find(draw(), kHeadline));

    // Ticked for every user, or not ticked at all: nothing Ombra can change.
    for (const char* flag : {"machine", "none"}) {
        CAPTURE(flag);
        status("game", true, false, flag, false);
        sheet = open();
        REQUIRE(sheet);
        CHECK(sheet->confirm_text == L"Close");
        CHECK(sheet->cancel_text.empty());
        CHECK_FALSE(sheet->on_confirm);
    }

    // Recording displays goes on: the plate shows, and nothing says it's paused.
    status("monitor", true, true, "none", false);
    CHECK_FALSE(screen.ExclusiveForTest().paused);
    CHECK(screen.ReplayDetailForTest() != L"Paused for this game");
    sheet = open();
    REQUIRE(sheet);
    for (const auto& section : sheet->sections) {
        for (const auto& block : section.blocks) CHECK(block.text.find(L"paused") == std::wstring::npos);
    }

    // Switched off: nothing to fix, and the update has its plate back.
    status("game", false, false, "user", false);
    texts = draw();
    CHECK_FALSE(find(texts, kHeadline));
    CHECK(find(texts, L"Ombra 0.2.9 is ready"));
}

bool Near(const Color& a, const Color& b) {
    return std::abs(a.r - b.r) < 0.02f && std::abs(a.g - b.g) < 0.02f && std::abs(a.b - b.b) < 0.02f;
}
}  // namespace

// ui.font: Inter and Geist come from the exe's resources with real
// Regular and SemiBold faces (no synthesized bold), and text in a script they lack, such as a game
// or window name in CJK, is drawn from a system font instead of empty boxes.
namespace {
struct GlyphProbe final : IDWriteTextRenderer {
    int runs = 0, missing = 0;  // missing: glyph index 0 (.notdef, the empty box)
    std::set<std::wstring> faces;
    HRESULT STDMETHODCALLTYPE DrawGlyphRun(void*, FLOAT, FLOAT, DWRITE_MEASURING_MODE, const DWRITE_GLYPH_RUN* run,
                                           const DWRITE_GLYPH_RUN_DESCRIPTION*, IUnknown*) override {
        ++runs;
        for (UINT32 i = 0; i < run->glyphCount; ++i) missing += run->glyphIndices[i] == 0;
        Microsoft::WRL::ComPtr<IDWriteFontFace3> f3;
        if (SUCCEEDED(run->fontFace->QueryInterface(IID_PPV_ARGS(&f3)))) {
            Microsoft::WRL::ComPtr<IDWriteLocalizedStrings> names;
            wchar_t buf[128] = {};
            if (SUCCEEDED(f3->GetFamilyNames(&names)) && names) names->GetString(0, buf, 128);
            faces.insert(buf);
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DrawUnderline(void*, FLOAT, FLOAT, const DWRITE_UNDERLINE*, IUnknown*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE DrawStrikethrough(void*, FLOAT, FLOAT, const DWRITE_STRIKETHROUGH*, IUnknown*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE DrawInlineObject(void*, FLOAT, FLOAT, IDWriteInlineObject*, BOOL, BOOL, IUnknown*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE IsPixelSnappingDisabled(void*, BOOL* d) override { *d = FALSE; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetCurrentTransform(void*, DWRITE_MATRIX* m) override { *m = {1, 0, 0, 1, 0, 0}; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetPixelsPerDip(void*, FLOAT* p) override { *p = 1; return S_OK; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** o) override { *o = nullptr; return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
};
}  // namespace

TEST_CASE("ui: the embedded fonts load with real weights, and scripts they lack fall back") {
    Microsoft::WRL::ComPtr<IDWriteFactory> dw;
    REQUIRE(SUCCEEDED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                          reinterpret_cast<IUnknown**>(dw.GetAddressOf()))));
    for (const auto& [font, family] : {std::pair{UiFont::Inter, L"Inter"}, std::pair{UiFont::Geist, L"Geist"}}) {
        CAPTURE(std::string(family, family + wcslen(family)));
        IDWriteFontCollection* col = EmbeddedFontCollection(dw.Get(), font);
        REQUIRE(col);
        UINT32 index = 0;
        BOOL found = FALSE;
        REQUIRE(SUCCEEDED(col->FindFamilyName(family, &index, &found)));
        REQUIRE(found);
        Microsoft::WRL::ComPtr<IDWriteFontFamily> fam;
        REQUIRE(SUCCEEDED(col->GetFontFamily(index, &fam)));
        for (DWRITE_FONT_WEIGHT w : {DWRITE_FONT_WEIGHT_REGULAR, DWRITE_FONT_WEIGHT_SEMI_BOLD}) {
            Microsoft::WRL::ComPtr<IDWriteFont> f;
            REQUIRE(SUCCEEDED(fam->GetFirstMatchingFont(w, DWRITE_FONT_STRETCH_NORMAL, DWRITE_FONT_STYLE_NORMAL, &f)));
            CHECK(f->GetWeight() == w);
            CHECK(f->GetSimulations() == DWRITE_FONT_SIMULATIONS_NONE);
        }
    }
    CHECK(EmbeddedFontCollection(dw.Get(), UiFont::System) == nullptr);

    Theme theme;
    REQUIRE(theme.InitFonts());
    CHECK(theme.ui_font == UiFont::Inter);  // the default
    wchar_t name[64] = {};
    theme.Font(TypeRole::Body)->format->GetFontFamilyName(name, 64);
    CHECK(std::wstring(name) == L"Inter");
    CHECK(theme.Font(TypeRole::Body)->rendering);  // grid-fit off for an unhinted face
    CHECK(theme.Font(TypeRole::Mono)->rendering);  // and what stands beside it

    const std::wstring text = L"Valorant 原神 アペックス 한국어";
    Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
    REQUIRE(SUCCEEDED(dw->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), theme.Font(TypeRole::Body)->format.Get(),
                                           1000, 100, &layout)));
    GlyphProbe probe;
    REQUIRE(SUCCEEDED(layout->Draw(nullptr, &probe, 0, 0)));
    CHECK(probe.missing == 0);
    CHECK(probe.faces.count(L"Inter") == 1);
    CHECK(probe.faces.size() >= 2);  // the CJK came from somewhere else

    theme.SetUiFont(UiFont::System);
    theme.Font(TypeRole::Body)->format->GetFontFamilyName(name, 64);
    CHECK(std::wstring(name) == L"Segoe UI Variable Text");
    CHECK_FALSE(theme.Font(TypeRole::Body)->rendering);  // hinted: DirectWrite's default
    CHECK(theme.WordmarkFont()->rendering);
    theme.WordmarkFont()->format->GetFontFamilyName(name, 64);
    CHECK(std::wstring(name) == L"Inter");  // the brand doesn't follow ui.font
}

// The vector mark (README, site, installer) is the raster mark: D2D's SVG renderer draws it within a
// few levels of RenderBrandMark, and the committed docs/img/ombra-mark.svg is BrandMarkSvg's output.
TEST_CASE("ui: the brand mark's SVG matches the raster mark, and the committed file is current") {
    const std::string svg = ombra::BrandMarkSvg(ombra::kBrandMarkMonoRgb);

    std::string committed;
    FILE* f = nullptr;
    if (_wfopen_s(&f, (std::wstring(OMBRA_TEST_FIXTURE_DIR) + L"/../../docs/img/ombra-mark.svg").c_str(), L"rb") == 0 && f) {
        char buf[4096];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) committed.append(buf, n);
        std::fclose(f);
    }
    CHECK_MESSAGE(committed == svg, "regenerate it: ombra-icongen --svg docs/img/ombra-mark.svg");

    constexpr UINT kSize = 256;
    HeadlessDraw h(kSize, kSize);
    REQUIRE(h.ok);
    Microsoft::WRL::ComPtr<ID2D1DeviceContext5> dc5;
    REQUIRE(SUCCEEDED(h.dc.As(&dc5)));
    Microsoft::WRL::ComPtr<IStream> stream;
    stream.Attach(SHCreateMemStream(reinterpret_cast<const BYTE*>(svg.data()), static_cast<UINT>(svg.size())));
    REQUIRE(stream);
    Microsoft::WRL::ComPtr<ID2D1SvgDocument> doc;
    REQUIRE(SUCCEEDED(dc5->CreateSvgDocument(stream.Get(), Size{kSize, kSize}, &doc)));
    h.dc->BeginDraw();
    h.dc->Clear(D2D1::ColorF(0, 0, 0, 0));
    dc5->DrawSvgDocument(doc.Get());
    REQUIRE(SUCCEEDED(h.dc->EndDraw()));

    Microsoft::WRL::ComPtr<ID2D1Bitmap1> cpu;
    const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
                                               D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    REQUIRE(SUCCEEDED(h.dc->CreateBitmap(D2D1::SizeU(kSize, kSize), nullptr, 0, props, &cpu)));
    REQUIRE(SUCCEEDED(cpu->CopyFromBitmap(nullptr, h.target.Get(), nullptr)));
    D2D1_MAPPED_RECT m{};
    REQUIRE(SUCCEEDED(cpu->Map(D2D1_MAP_OPTIONS_READ, &m)));
    constexpr uint32_t rgb = ombra::kBrandMarkMonoRgb;
    const auto raster = ombra::RenderBrandMark(kSize, ((rgb >> 16) & 255) / 255.0f, ((rgb >> 8) & 255) / 255.0f,
                                               (rgb & 255) / 255.0f);
    // The disc's own edge is excluded: D2D and the raster anti-alias it differently (up to ~54
    // levels on its outermost pixels). Everything inside, the glow and the core included, must match.
    int max_inner = 0;
    UINT max_x = 0, max_y = 0;
    double sum = 0;
    for (UINT y = 0; y < kSize; ++y)
        for (UINT x = 0; x < kSize; ++x) {
            const float dx = x + 0.5f - kSize / 2.0f, dy = y + 0.5f - kSize / 2.0f;
            const bool rim = std::sqrt(dx * dx + dy * dy) > kSize / 2.0f - 2.0f;
            for (int c = 0; c < 4; ++c) {
                const int d = std::abs(int(m.bits[y * m.pitch + x * 4 + c]) - int(raster[(y * kSize + x) * 4 + c]));
                sum += d;
                if (!rim && d > max_inner) max_inner = d, max_x = x, max_y = y;
            }
        }
    cpu->Unmap();
    const double mean = sum / (kSize * kSize * 4.0);
    MESSAGE("SVG vs raster at 256 px: inside the rim max " << max_inner << " at " << max_x << "," << max_y
                                                           << "; mean over all " << mean);
    CHECK(mean < 1.0);
    CHECK(max_inner <= 24);  // the core's anti-aliased edges; a wrong radius or width moves whole bands
}

TEST_CASE("ui: a scrolled menu's cut row stays inside it, and its text reads as cut") {
    HeadlessDraw h(400, 300);
    REQUIRE(h.ok);
    MenuPopup menu;
    for (int i = 0; i < 20; ++i) menu.options.push_back(L"Row " + std::to_wstring(i));
    menu.selected = -1;
    menu.Place(Rect{50, 10, 250, 38}, Rect{0, 0, 400, 300}, h.theme, 1.0f);
    const float bottom = std::floor(menu.bounds.bottom);
    const UINT x = static_cast<UINT>(menu.bounds.right) - 20;
    h.Draw(menu);
    const Color plain = h.Pixel(x, static_cast<UINT>(bottom) - 3);  // the padding under the last row

    int cut = 0;
    for (int step = 0; step < 12; ++step) {
        menu.scroll_y = 40.0f + 3 * step;  // some of these cut a row at either end
        for (int row = 0; row < 20; ++row) {
            menu.hovered_index = row;
            DrawProbe probe;
            g_draw_probe = &probe;
            h.Draw(menu);
            g_draw_probe = nullptr;
            for (const DrawnText& t : probe.texts) {
                if (t.occluded) continue;
                CHECK(t.rect.top >= menu.bounds.top);
                CHECK(t.rect.bottom <= menu.bounds.bottom);
                if (t.rect.bottom - t.rect.top < 20) ++cut;
            }
            if (row % 4 == step % 4) CHECK(h.Pixel(x, static_cast<UINT>(bottom) - 3).r == doctest::Approx(plain.r));
        }
    }
    CHECK(cut > 0);
}

// The shadow is blurred once per open, never per frame.
TEST_CASE("ui: a menu blurs its shadow once per open, and it shows under the menu") {
    HeadlessDraw h;
    REQUIRE(h.ok);
    MenuPopup menu;
    menu.options = {L"Native", L"1440p", L"1080p", L"720p"};
    menu.selected = 2;
    menu.Place(Rect{100, 100, 300, 128}, Rect{0, 0, 1000, 700}, h.theme, 1.0f);
    const int before = MenuPopup::ShadowRendersForTest();
    h.Draw(menu);
    menu.hovered_index = 1;  // a hover's repaint
    h.Draw(menu);
    CHECK(MenuPopup::ShadowRendersForTest() == before + 1);
    // Below the menu's bottom edge, the cleared (transparent) target now has the shadow's alpha.
    const UINT x = static_cast<UINT>((menu.bounds.left + menu.bounds.right) / 2);
    CHECK(h.Pixel(x, static_cast<UINT>(menu.bounds.bottom) + 4).a > 0.02f);
    CHECK(h.Pixel(x, static_cast<UINT>(menu.bounds.bottom) + 60).a < 0.01f);

    menu.Place(Rect{100, 100, 300, 128}, Rect{0, 0, 1000, 700}, h.theme, 1.0f);  // opened again
    h.Draw(menu);
    CHECK(MenuPopup::ShadowRendersForTest() == before + 2);
}

namespace {

MenuItem MenuAct(const wchar_t* label, bool enabled = true) {
    MenuItem m;
    m.label = label;
    m.enabled = enabled;
    return m;
}
MenuItem MenuOf(MenuItem::Kind kind, const wchar_t* label = L"") {
    MenuItem m;
    m.kind = kind;
    m.label = label;
    return m;
}

// Play, Copy (off) | Add-ons > [Blur heading, Blur 60 (off), GIF heading, Make a GIF, Sticker] | Delete.
std::vector<MenuItem> ClipMenuForTest() {
    MenuItem addons = MenuAct(L"Add-ons");
    addons.children = {MenuOf(MenuItem::Kind::Heading, L"Motion blur"), MenuAct(L"Blur to 60 fps", false),
                       MenuOf(MenuItem::Kind::Separator), MenuOf(MenuItem::Kind::Heading, L"GIF maker"),
                       MenuAct(L"Make a GIF"), MenuAct(L"Make a sticker")};
    return {MenuAct(L"Play"), MenuAct(L"Copy", false), MenuOf(MenuItem::Kind::Separator), addons,
            MenuOf(MenuItem::Kind::Separator), MenuAct(L"Delete")};
}

Point RowCenter(const MenuPopup& m, const wchar_t* label, const Theme& t) {
    // Rows top to bottom from the padding, by the same heights Place uses.
    const Sizes& z = t.size;
    float y = m.bounds.top + z.space_xs();
    for (const MenuItem& r : m.items) {
        const float h = r.kind == MenuItem::Kind::Separator ? z.space_sm()
                        : r.kind == MenuItem::Kind::Heading ? z.control_sm() * 0.75f
                                                            : z.control_sm();
        if (r.label == label) return Point{(m.bounds.left + m.bounds.right) / 2, y + h / 2};
        y += h;
    }
    return Point{-1, -1};
}

// The submenu's show delay on a hand-driven clock.
double g_menu_now = 1000.0;
struct MenuClock {
    MenuClock() {
        g_menu_now = 1000.0;
        motion::SetClockForTest([] { return g_menu_now; });
        motion::TakeRunning();
    }
    ~MenuClock() {
        motion::SetClockForTest(nullptr);
    }
};

// The pointer resting at `pt` past any show delay.
void RestAt(MenuPopup& m, Point pt) {
    m.OnMouseMove(pt);
    g_menu_now += 5000.0;
    m.OnMouseMove(pt);
}

}  // namespace

TEST_CASE("ui: menu rows: headings, separators and disabled rows are never picked or stepped onto") {
    HeadlessDraw h;
    REQUIRE(h.ok);
    MenuClock clock;
    MenuPopup menu;
    menu.items = ClipMenuForTest();
    int picked = -2;
    menu.on_select = [&](int i) { picked = i; };
    menu.Place(Rect{100, 100, 100, 100}, Rect{0, 0, 1000, 700}, h.theme, 1.0f);
    menu.OnKeyDown(VK_DOWN);
    CHECK(menu.hovered_index == 0);
    menu.OnKeyDown(VK_DOWN);  // past Copy (off) and the line
    CHECK(menu.hovered_index == 3);
    menu.OnKeyDown(VK_DOWN);
    CHECK(menu.hovered_index == 5);
    menu.OnKeyDown(VK_DOWN);  // the end: it stays
    CHECK(menu.hovered_index == 5);
    menu.OnMouseDown(RowCenter(menu, L"Copy", h.theme));
    CHECK(picked == -2);  // a disabled row does nothing
    menu.OnMouseDown(RowCenter(menu, L"Delete", h.theme));
    CHECK(picked == 5);
}

TEST_CASE("ui: a submenu opens from the keyboard, picks through on_select_child, and Left closes only it") {
    HeadlessDraw h;
    REQUIRE(h.ok);
    MenuClock clock;
    MenuPopup menu;
    menu.items = ClipMenuForTest();
    int picked = -2, row = -1, child = -1;
    menu.on_select = [&](int i) { picked = i; };
    menu.on_select_child = [&](int r, int c) { row = r; child = c; };
    menu.Place(Rect{100, 100, 100, 100}, Rect{0, 0, 1000, 700}, h.theme, 1.0f);
    menu.OnKeyDown(VK_DOWN);
    menu.OnKeyDown(VK_DOWN);
    REQUIRE(menu.hovered_index == 3);
    menu.OnKeyDown(VK_RETURN);  // Enter on a submenu row opens it, picks nothing
    CHECK(picked == -2);
    REQUIRE(menu.Submenu() != nullptr);
    const MenuPopup& sub = *menu.Submenu();
    CHECK(sub.hovered_index == 4);  // past the heading and the disabled Blur row
    CHECK(sub.bounds.left == doctest::Approx(menu.bounds.right));
    menu.OnKeyDown(VK_LEFT);
    CHECK(menu.Submenu() == nullptr);
    CHECK(menu.hovered_index == 3);
    menu.OnKeyDown(VK_RIGHT);
    REQUIRE(menu.Submenu() != nullptr);
    menu.OnKeyDown(VK_ESCAPE);  // only the submenu
    CHECK(menu.Submenu() == nullptr);
    CHECK(picked == -2);
    menu.OnKeyDown(VK_RIGHT);
    menu.OnKeyDown(VK_DOWN);
    menu.OnKeyDown(VK_RETURN);
    CHECK(row == 3);
    CHECK(child == 5);
    CHECK(picked == -2);
    menu.OnKeyDown(VK_ESCAPE);  // the first Esc closes the submenu, the second dismisses the menu
    CHECK(picked == -2);
    menu.OnKeyDown(VK_ESCAPE);
    CHECK(picked == -1);
}

TEST_CASE("ui: a submenu follows the pointer, takes a click, and flips left at the view's edge") {
    HeadlessDraw h;
    REQUIRE(h.ok);
    MenuClock clock;
    MenuPopup menu;
    menu.items = ClipMenuForTest();
    int picked = -2, child = -1;
    menu.on_select = [&](int i) { picked = i; };
    menu.on_select_child = [&](int, int c) { child = c; };
    menu.Place(Rect{100, 100, 100, 100}, Rect{0, 0, 1000, 700}, h.theme, 1.0f);
    RestAt(menu, RowCenter(menu, L"Add-ons", h.theme));
    REQUIRE(menu.Submenu() != nullptr);
    const MenuPopup* sub = menu.Submenu();
    CHECK(sub->bounds.top < RowCenter(menu, L"Add-ons", h.theme).y);
    const Point gif = RowCenter(*sub, L"Make a GIF", h.theme);
    RestAt(menu, Point{menu.bounds.right + 2, 50});  // outside both: it stays
    CHECK(menu.Submenu() != nullptr);
    RestAt(menu, gif);
    CHECK(sub->hovered_index == 4);
    menu.OnKeyDown(VK_ESCAPE);  // opened by the pointer, Esc still closes only the submenu
    CHECK(menu.Submenu() == nullptr);
    CHECK(picked == -2);
    RestAt(menu, RowCenter(menu, L"Add-ons", h.theme));
    REQUIRE(menu.Submenu() != nullptr);
    sub = menu.Submenu();
    RestAt(menu, gif);
    menu.OnMouseMove(Point{menu.bounds.left + 1, menu.bounds.top + 1});  // back over this menu's padding
    menu.OnKeyDown(VK_UP);  // keys followed the pointer back
    CHECK(menu.Submenu() == nullptr);
    CHECK(menu.hovered_index == 5);  // Up from no row: the last
    RestAt(menu, RowCenter(menu, L"Add-ons", h.theme));
    REQUIRE(menu.Submenu() != nullptr);
    RestAt(menu, RowCenter(menu, L"Play", h.theme));  // another row closes it
    CHECK(menu.Submenu() == nullptr);
    menu.OnMouseDown(RowCenter(menu, L"Add-ons", h.theme));  // a click opens it too
    REQUIRE(menu.Submenu() != nullptr);
    menu.OnMouseDown(gif);
    CHECK(child == 4);
    CHECK(picked == -2);

    MenuPopup edge;  // no room on the right: the submenu opens on the left
    edge.items = ClipMenuForTest();
    edge.Place(Rect{880, 100, 880, 100}, Rect{0, 0, 1000, 700}, h.theme, 1.0f);
    edge.OpenSubmenu(3, true);
    REQUIRE(edge.Submenu() != nullptr);
    CHECK(edge.Submenu()->bounds.right == doctest::Approx(edge.bounds.left));
}

TEST_CASE("ui: a submenu waits for the menu show delay, with Animation effects off too") {
    HeadlessDraw h;
    REQUIRE(h.ok);
    MenuClock clock;  // motion off
    UINT delay = 400;
    SystemParametersInfoW(SPI_GETMENUSHOWDELAY, 0, &delay, 0);
    if (delay == 0) { MESSAGE("the menu show delay is 0 here: nothing to wait for"); return; }
    MenuPopup menu;
    menu.items = ClipMenuForTest();
    menu.Place(Rect{100, 100, 100, 100}, Rect{0, 0, 1000, 700}, h.theme, 1.0f);
    menu.OnMouseMove(RowCenter(menu, L"Add-ons", h.theme));
    CHECK(menu.Submenu() == nullptr);
    h.Draw(menu);
    CHECK(motion::TakeRunning());  // the wait keeps frames coming, so a Draw sees it end
    g_menu_now += delay + 1;
    h.Draw(menu);
    CHECK(menu.Submenu() != nullptr);
    CHECK_FALSE(motion::TakeRunning());
    // The pointer cutting across Delete on its way into the submenu leaves it open...
    menu.OnMouseMove(RowCenter(menu, L"Delete", h.theme));
    CHECK(menu.Submenu() != nullptr);
    g_menu_now += delay / 2.0;
    menu.OnMouseMove(Point{menu.Submenu()->bounds.left + 10, menu.Submenu()->bounds.bottom - 10});
    g_menu_now += delay + 1;
    h.Draw(menu);
    CHECK(menu.Submenu() != nullptr);
    // ...resting on Delete closes it.
    menu.OnMouseMove(RowCenter(menu, L"Delete", h.theme));
    g_menu_now += delay + 1;
    h.Draw(menu);
    CHECK(menu.Submenu() == nullptr);
}


// Moving the rail has to actually re-lay-out the page. Layout() short-circuits RebuildGroupRows
// unless the scroll area's bounds or the dpi changed, and ui.rail_position isn't either of those
// directly -- it works only because every one of the four positions shifts the content card, and
// therefore the scroll area, to a different rect. Pin that, because a position that left the card
// where it was would silently no-op until something unrelated dirtied the page.
TEST_CASE("ui: each rail position puts the page somewhere different") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);

    std::vector<Rect> cards;
    size_t rebuilds_before = 0;
    for (const RailPosition pos : {RailPosition::Left, RailPosition::Right,
                                   RailPosition::Top, RailPosition::Bottom}) {
        host.GetTheme().rail_position = pos;
        rebuilds_before = screen.RebuildCountForTest();
        screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
        CHECK(screen.RebuildCountForTest() > rebuilds_before);  // not short-circuited
        cards.push_back(screen.ViewBoundsForTest());
    }
    REQUIRE(cards.size() == 4);
    for (size_t i = 0; i < cards.size(); ++i) {
        for (size_t j = i + 1; j < cards.size(); ++j) {
            const bool differs = cards[i].left != cards[j].left || cards[i].top != cards[j].top ||
                                 cards[i].right != cards[j].right || cards[i].bottom != cards[j].bottom;
            CHECK(differs);
        }
    }
    // Left/right reserve a column, so the card is narrower; top/bottom reserve a strip, so it is shorter.
    CHECK(cards[0].right - cards[0].left == doctest::Approx(cards[1].right - cards[1].left));
    CHECK(cards[2].bottom - cards[2].top == doctest::Approx(cards[3].bottom - cards[3].top));
    CHECK(cards[2].right - cards[2].left > cards[0].right - cards[0].left);
}

// The hero card appends the spec's unit to its segment labels for readability, but the committed
// value still comes from FieldSpec::presets by index. Pin that they haven't been conflated -- the
// day someone reads the label back instead, buffer.seconds starts being written as "60s".
namespace {
// A card on the page by title, searching nested flex rows/columns.
std::shared_ptr<CardContainer> FindContainerIn(const std::shared_ptr<Widget>& w, const wchar_t* title) {
    if (auto c = std::dynamic_pointer_cast<CardContainer>(w); c && c->title == title) return c;
    if (auto f = std::dynamic_pointer_cast<FlexWidget>(w)) {
        for (const auto& it : f->items) {
            if (auto c = FindContainerIn(it.widget, title)) return c;
        }
    }
    return nullptr;
}
// Every T under `w`, in page order.
template <class T>
void FindAllIn(const std::shared_ptr<Widget>& w, std::vector<std::shared_ptr<T>>& out) {
    if (auto t = std::dynamic_pointer_cast<T>(w)) out.push_back(t);
    if (auto c = std::dynamic_pointer_cast<CardContainer>(w))
        for (const auto& r : c->rows) FindAllIn(r, out);
    if (auto f = std::dynamic_pointer_cast<FlexWidget>(w))
        for (const auto& it : f->items) FindAllIn(it.widget, out);
}
std::shared_ptr<CardContainer> PageCard(const SettingsScreen& screen, const wchar_t* title) {
    for (const auto& w : screen.PageChildrenForTest()) {
        if (auto c = FindContainerIn(w, title)) return c;
    }
    return nullptr;
}
enum AppearanceTab { kLook = 0, kLayout = 1, kNotifications = 2 };
}  // namespace

// Appearance, three sub-tabs: a setting that only applies under another
// one shows only while it applies.
TEST_CASE("ui: Appearance shows a setting's dependents only while they apply") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    auto config = DefaultConfigJson();
    config.Set("ui.screen_frame", JsonValue::MakeBool(false));
    config.Set("ui.panel_position", JsonValue::MakeStr("center"));
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailAppearance);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    CHECK(screen.ControlForTest("ui.theme"));
    CHECK(screen.ControlForTest("ui.accent"));

    screen.SetActiveSubTab(kLayout);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    CHECK(PageCard(screen, L"Panel"));
    CHECK(screen.ControlForTest("ui.screen_frame"));         // the frame card's header switch
    CHECK_FALSE(screen.ControlForTest("ui.screen_frame_radius"));
    CHECK_FALSE(screen.ControlForTest("ui.panel_attach"));   // attaching needs an edge
    screen.ApplySettingChangeForTest("ui.screen_frame", JsonValue::MakeBool(true));
    screen.ApplySettingChangeForTest("ui.panel_position", JsonValue::MakeStr("top"));
    for (const char* key : {"ui.screen_frame_radius", "ui.screen_frame_thickness", "ui.screen_frame_color", "ui.panel_attach"}) {
        CAPTURE(key);
        CHECK(screen.ControlForTest(key));
    }

    screen.SetActiveSubTab(kNotifications);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    for (const char* key : {"ui.toast_on_save", "ui.toast_on_record", "ui.toast_on_screenshot", "ui.toast_on_bookmark",
                            "ui.toast_on_buffer_toggle", "ui.toast_on_problem", "ui.toast_sound_on_save",
                            "ui.toast_sound_on_record", "ui.toast_sound_on_screenshot", "ui.toast_sound_on_bookmark",
                            "ui.toast_sound_on_buffer_toggle", "ui.toast_sound_on_problem"}) {
        CAPTURE(key);
        CHECK(screen.ControlForTest(key));  // the event table's Popup and Sound columns
    }
    CHECK(screen.ControlForTest("ui.toast_position"));       // its own picture
    CHECK(screen.ControlForTest("ui.toast_attach"));
    CHECK(screen.ControlForTest("ui.toast_style"));
    screen.ApplySettingChangeForTest("ui.toast_enabled", JsonValue::MakeBool(false));
    CHECK(screen.ControlForTest("ui.toast_enabled"));
    CHECK_FALSE(screen.ControlForTest("ui.toast_on_save"));
    CHECK_FALSE(screen.ControlForTest("ui.toast_position"));
    CHECK_FALSE(screen.ControlForTest("ui.toast_style"));
}

TEST_CASE("ui: every toast event sits on exactly one Notifications row, and the row gates it") {
    using ombra::ToastRow;
    std::set<std::wstring> known;
    for (const std::wstring& e : ombra_ui::ToastEventNames()) {
        CAPTURE(ombra::NarrowUtf8(e));
        CHECK(known.insert(e).second);
        bool listed = false;
        for (const auto& r : ombra::kToastEventRows) listed |= r.event == e;
        CHECK(listed);  // else it would fall to Problems unasked
    }
    for (const auto& r : ombra::kToastEventRows) {
        CAPTURE(ombra::NarrowUtf8(std::wstring(r.event)));
        CHECK(known.count(std::wstring(r.event)) == 1);  // no row for an event the popup doesn't know
    }
    CHECK(ombra::ToastRowFor(L"save_failed") == ToastRow::kProblems);  // Clip saved off still shows a failure
    CHECK(ombra::ToastRowFor(L"save_nothing_new") == ToastRow::kClipSaved);
    CHECK(ombra::ToastRowFor(L"not_an_event") == ToastRow::kProblems);

    ombra::Config c;
    CHECK(ombra::ToastPopupOn(c, L"shot_saved"));
    c.ui_toast_on_save = false;
    CHECK_FALSE(ombra::ToastPopupOn(c, L"save_ok"));
    CHECK(ombra::ToastPopupOn(c, L"save_failed"));
    c.ui_toast_on_problem = false;
    CHECK_FALSE(ombra::ToastPopupOn(c, L"cpu_encoder"));
    CHECK(ombra::ToastPopupOn(c, L"buffer_on"));
    // A recording's bad end shows with either row on.
    for (const wchar_t* e : {L"record_disk_low", L"record_write_failed", L"record_failed", L"record_ended_driver", L"record_ended_gpu"}) {
        c.ui_toast_on_record = c.ui_toast_sound_on_record = true;
        c.ui_toast_on_problem = c.ui_toast_sound_on_problem = false;
        CHECK(ombra::ToastPopupOn(c, e));
        CHECK(ombra::ToastSoundOn(c, e));
        c.ui_toast_on_record = c.ui_toast_sound_on_record = false;
        CHECK_FALSE(ombra::ToastPopupOn(c, e));
        CHECK_FALSE(ombra::ToastSoundOn(c, e));
        c.ui_toast_on_problem = true;
        CHECK(ombra::ToastPopupOn(c, e));
        c.ui_toast_on_problem = false;
    }
    c.ui_toast_on_record = true;
    CHECK_FALSE(ombra::ToastPopupOn(c, L"recording_down"));  // about the buffer too: Problems alone
    c.ui_toast_enabled = false;  // the master switch silences every row
    CHECK_FALSE(ombra::ToastPopupOn(c, L"buffer_on"));
}

TEST_CASE("ui: a toast card words an event's parameters as the popup does") {
    ombra_ui::ToastCard card;
    ombra::NoticeParams p;
    p.app         = L"Tool";
    p.last_resort = {L"D:\\Ombra", ombra::FolderRefusal::kFull};
    REQUIRE(ombra_ui::ToastCardFor(L"save_elsewhere", p, &card));
    CHECK(card.title == L"Clip saved to D:\\Ombra");
    CHECK(card.detail == L"Output folder full");
    CHECK(card.app == L"Tool");
    CHECK(card.tone == ombra_ui::ToastCard::Tone::Warning);

    ombra_ui::ToastCard failed;
    p = {};
    p.reason = L"Upload refused";
    REQUIRE(ombra_ui::ToastCardFor(L"addon_failed", p, &failed));
    CHECK(failed.note == L"Upload refused");
    CHECK(failed.detail.empty());  // the add-on's sentence replaces the generic detail

    ombra_ui::ToastCard down;
    p = {};
    p.seconds = 200;
    REQUIRE(ombra_ui::ToastCardFor(L"save_recording_down", p, &down));
    CHECK(down.title == L"Nothing to save");
    CHECK(down.detail == L"Recording has been down for 3 min");
    CHECK(down.tone == ombra_ui::ToastCard::Tone::Danger);
    REQUIRE(ombra_ui::ToastCardFor(L"recording_down_gpu", {}, &down));
    CHECK(down.title == L"Not recording");
    CHECK(down.detail == L"The GPU stopped responding");
    p = {};
    p.displays_down = {1, 2, 2, false};
    REQUIRE(ombra_ui::ToastCardFor(L"recording_down_some", p, &down));
    CHECK(down.title == L"Display 2 isn't recording");
    CHECK(down.detail == L"Capture keeps failing");
    CHECK(down.tone == ombra_ui::ToastCard::Tone::Warning);
    REQUIRE(ombra_ui::ToastCardFor(L"recording_down_some_gpu", {}, &down));
    CHECK(down.title == L"Some displays aren't recording");

    ombra_ui::ToastCard ready;
    p = {};
    p.game   = L"Renderer";
    p.hotkey = L"Alt+F10";
    REQUIRE(ombra_ui::ToastCardFor(L"buffer_ready", p, &ready));
    CHECK(ready.title == L"Ready to clip");
    CHECK(ready.detail == L"Renderer · Alt+F10");
    p.hotkey.clear();  // unbound, or another program has it
    REQUIRE(ombra_ui::ToastCardFor(L"buffer_ready", p, &ready));
    CHECK(ready.detail == L"Renderer");

    ombra_ui::ToastCard some;
    p = {};
    p.partly = {1, 2, false, true};
    REQUIRE(ombra_ui::ToastCardFor(L"save_partly", p, &some));
    CHECK(some.title == L"Saved 1 of 2 parts");
    CHECK(some.detail == L"Save again to retry the rest");
    CHECK(some.tone == ombra_ui::ToastCard::Tone::Warning);

    ombra_ui::ToastCard plain;
    REQUIRE(ombra_ui::ToastCardFor(L"save_failed", {}, &plain));
    CHECK_FALSE(plain.title.empty());
    CHECK(plain.note.empty());
    CHECK_FALSE(ombra_ui::ToastCardFor(L"not_an_event", {}, &plain));
}

TEST_CASE("ui: an add-on's picture takes the save mark's place on its toast, one that can't be read doesn't") {
    ombra_ui::Theme t;
    ombra_ui::ToastCard card, brand;
    ombra::NoticeParams p;
    p.app = L"Motion blur";
    p.reason = L"This clip has no rounds in it. Pick one from a match.";
    REQUIRE(ombra_ui::ToastCardFor(L"addon_failed", p, &card));
    const float plain = card.GlyphDip(t);
    CHECK(plain == t.size.control());
    card.picture.picture = std::make_shared<const FileIcon>(FileIcon{L"gone.png", 0, 0, {}});
    CHECK(card.GlyphDip(t) == plain);
    card.picture.picture = std::make_shared<const FileIcon>(FileIcon{L"blur.png", 1, 1, {0, 0, 0, 255}});
    brand.brand = true;
    CHECK(card.GlyphDip(t) == brand.GlyphDip(t));
    CHECK(card.GlyphDip(t) > plain);
    CHECK(card.NoteTextW(t, 1.0f) == brand.NoteTextW(t, 1.0f));  // the reason wraps beside it
    // A card worded again for another event keeps no picture.
    REQUIRE(ombra_ui::ToastCardFor(L"save_failed", {}, &card));
    CHECK_FALSE(card.HasPicture());
}

TEST_CASE("ui: an Earlier row links to where the file went, else the log for a failure") {
    ombra::Notice n;
    n.id = 7;
    n.unix_time = static_cast<int64_t>(std::time(nullptr));
    n.event = L"save_elsewhere";
    n.params.last_resort = {L"D:\\Ombra", ombra::FolderRefusal::kFull};
    ombra_ui::EarlierItem e;
    REQUIRE(ombra_ui::EarlierItemFor(n, &e));
    CHECK(e.id == 7);
    CHECK(e.action == ombra_ui::NoticeAction::OpenFolder);
    CHECK(e.folder == L"D:\\Ombra");
    CHECK(e.tone == ombra_ui::ToastCard::Tone::Warning);
    CHECK(e.detail == L"Output folder full");
    // Today shows the bare time, HH:MM.
    REQUIRE(e.when.size() == 5);
    CHECK(e.when[2] == L':');

    n = {};
    n.event = L"addon_failed";
    n.params.app = L"Tool";
    n.params.reason = L"Upload refused";
    REQUIRE(ombra_ui::EarlierItemFor(n, &e));
    CHECK(e.action == ombra_ui::NoticeAction::ShowLog);
    CHECK(e.tone == ombra_ui::ToastCard::Tone::Danger);
    CHECK(e.detail == L"Tool · Upload refused");

    n = {};
    n.event = L"save_partly";
    n.params.partly = {1, 2, true, false};
    REQUIRE(ombra_ui::EarlierItemFor(n, &e));
    CHECK(e.title == L"Saved 1 of 2 clips");
    CHECK(e.action == ombra_ui::NoticeAction::ShowLog);
    CHECK(e.detail.empty());  // the link says it
    n.params.app = L"Tool";
    REQUIRE(ombra_ui::EarlierItemFor(n, &e));
    CHECK(e.detail == L"Tool");
    n.params.last_resort.folder = L"D:\\Ombra";
    REQUIRE(ombra_ui::EarlierItemFor(n, &e));
    CHECK(e.action == ombra_ui::NoticeAction::OpenFolder);
    CHECK(e.detail == L"Tool");  // the log isn't what the link opens

    n = {};
    n.event = L"cpu_encoder";
    REQUIRE(ombra_ui::EarlierItemFor(n, &e));
    CHECK(e.action == ombra_ui::NoticeAction::None);  // a warning with no file to show
    CHECK_FALSE(ombra_ui::EarlierItemFor(ombra::Notice{0, 0, L"not_an_event", {}}, &e));
}

TEST_CASE("ui: a toast's sound follows its row's Sound switch, apart from its popup") {
    using ombra::ToastShow;
    using ombra::ToastSound;
    for (const auto& r : ombra::kToastEventRows) {
        CAPTURE(ombra::NarrowUtf8(std::wstring(r.event)));
        // Every problem sounds like one; only a pending save and a held clip have none (the result makes it).
        CHECK((r.row == ombra::ToastRow::kProblems) == (r.sound == ToastSound::kProblem));
        CHECK((r.sound == ToastSound::kNone) == (r.event == L"save" || r.event == L"clip_held"));
    }
    CHECK(ombra::ToastSoundFor(L"save_nothing_new") == ToastSound::kNeutral);
    CHECK(ombra::ToastSoundFor(L"not_an_event") == ToastSound::kProblem);

    ombra::Config c;  // defaults: sound on for Clip saved, Recording and Problems
    CHECK(ombra::ToastSoundOn(c, L"save_ok"));
    CHECK(ombra::ToastSoundOn(c, L"record_started"));
    CHECK(ombra::ToastSoundOn(c, L"cpu_encoder"));
    CHECK_FALSE(ombra::ToastSoundOn(c, L"shot_saved"));
    CHECK_FALSE(ombra::ToastSoundOn(c, L"buffer_on"));
    CHECK_FALSE(ombra::ToastSoundOn(c, L"save"));  // pending: silent until its result
    CHECK(ombra::ToastShowFor(c, L"buffer_on") == ToastShow::kPopup);

    c.ui_toast_on_save = false;  // popup off, sound on: the sound alone
    CHECK(ombra::ToastShowFor(c, L"save_ok") == ToastShow::kSoundOnly);
    CHECK(ombra::ToastShowFor(c, ombra::ToastRow::kClipSaved) == ToastShow::kSoundOnly);
    c.ui_toast_sound_on_save = false;
    CHECK(ombra::ToastShowFor(c, L"save_ok") == ToastShow::kNothing);
    c.ui_toast_on_screenshot = false;
    c.ui_toast_sound_on_screenshot = true;
    CHECK(ombra::ToastShowFor(c, L"shot_saved") == ToastShow::kSoundOnly);
    CHECK(ombra::ToastShowFor(c, L"shot_failed") == ToastShow::kPopup);  // a problem is on its own row
    // Bookmarks have their own row: clips off (above) still answers the bookmark hotkey.
    CHECK(ombra::ToastShowFor(c, L"bookmark_added") == ToastShow::kPopup);
    CHECK(ombra::ToastShowFor(c, L"bookmark_nothing") == ToastShow::kPopup);
    c.ui_toast_on_bookmark = false;
    c.ui_toast_sound_on_bookmark = false;
    CHECK(ombra::ToastShowFor(c, L"bookmark_added") == ToastShow::kNothing);
    CHECK(ombra::ToastShowFor(c, L"bookmark_full") == ToastShow::kPopup);  // a problem, on Problems

    c.ui_toast_enabled = false;  // the master switch silences sounds too, an app's included
    CHECK_FALSE(ombra::ToastSoundOn(c, L"record_started"));
    CHECK_FALSE(ombra::ToastSoundOn(c, L"cpu_encoder"));
    CHECK(ombra::ToastShowFor(c, L"shot_saved") == ToastShow::kNothing);
}

// No scroll: Layout fits the narrowest Settings row with every dependent shown and an edit staged
// (Save bar up), at 100% and 150%.
TEST_CASE("ui: Appearance's Layout tab fits without scrolling with everything expanded") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    auto config = DefaultConfigJson();
    config.Set("ui.screen_frame", JsonValue::MakeBool(true));
    config.Set("ui.panel_position", JsonValue::MakeStr("top"));
    config.Set("ui.toast_enabled", JsonValue::MakeBool(true));
    config.Set("ui.accent", JsonValue::MakeStr("#e5484d"));  // near red: the picker's extra note line
    host.theme.ApplyAccentKey("#e5484d");
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailAppearance);
    screen.ApplySettingChangeForTest("ui.card_borders", JsonValue::MakeBool(false));
    // Notifications may scroll: it holds the popup's look, a live sample and every event. Look may
    // too, since it holds Language: at the smallest size Outlines goes under the fold.
    for (int tab : {kLayout}) {
        screen.SetActiveSubTab(tab);
        for (const float s : {1.0f, 1.5f}) {
            CAPTURE(tab);
            CAPTURE(s);
            screen.Layout(Rect{0, 0, 780.0f * s, 560.0f * s}, s);
            CHECK(screen.MaxScrollForTest() <= 0.0f);
        }
    }
    // Look draws Density once it's implemented, and its widest Theme row stays compact.
    auto with_density = specs;
    for (auto& spec : with_density)
        if (spec.key == "ui.density") spec.implemented = true;
    SettingsScreen dense(&host);
    dense.InitSchema(with_density, &config);
    dense.SetActiveRail(kRailAppearance);
    dense.ApplySettingChangeForTest("ui.card_borders", JsonValue::MakeBool(false));
    for (const float s : {1.0f, 1.5f}) {
        CAPTURE(s);
        dense.Layout(Rect{0, 0, 780.0f * s, 560.0f * s}, s);
        REQUIRE(dense.ControlForTest("ui.density"));
    }
    // Look's widest Theme row: your own theme chosen (four chips, then All themes), the near-red
    // note under the accent and the Save bar up.
    SettingsScreen own(&host);
    auto own_config = config;
    ombra::UserTheme mine{"user1", "Somebody's very long theme name", ombra::kUiPalettes[0].colors};
    own_config.Set("ui.themes", ombra::SerializeUserThemes({mine}));
    own_config.Set("ui.theme", JsonValue::MakeStr("user1"));
    own.InitSchema(specs, &own_config);
    own.SetActiveRail(kRailAppearance);
    own.ApplySettingChangeForTest("ui.card_borders", JsonValue::MakeBool(false));
    for (const float s : {1.0f, 1.5f}) {
        CAPTURE(s);
        own.Layout(Rect{0, 0, 780.0f * s, 560.0f * s}, s);
        auto chips = std::dynamic_pointer_cast<ThemePickerControl>(own.ControlForTest("ui.theme"));
        REQUIRE(chips);
        CHECK(chips->compact);
        CHECK(chips->tiles.size() == 4);
    }
}

// Your themes: New copies the theme in use and chooses it, a rename keeps it chosen, deleting the
// chosen one goes back to a preset, and presets have nothing to rename or delete. All staged.
TEST_CASE("ui: your themes are made, renamed and deleted as staged edits") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    auto config = DefaultConfigJson();
    config.Set("ui.theme", JsonValue::MakeStr("nord"));
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailAppearance);
    screen.SetActiveSubTab(kLook);
    screen.OpenThemeGalleryForTest(true);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    CHECK_FALSE(screen.ControlForTest("ui.themes"));  // a preset: no colours to change

    screen.NewUserThemeForTest();
    auto mine = screen.StagedUserThemesForTest();
    REQUIRE(mine.size() == 1);
    CHECK(mine[0].id == "user1");
    CHECK(mine[0].name == "My theme 1");
    CHECK(mine[0].colors.cards == ombra::FindUiPalette("nord")->colors.cards);
    CHECK(screen.StagedThemeKeyForTest() == "user1");
    CHECK(host.theme.palette_key() == "user1");  // previewed while staged
    CHECK(screen.HasPendingChangesForTest());
    CHECK(screen.ThemeGalleryOpenForTest());  // the rebuild stays on the theme page
    CHECK(screen.ControlForTest("ui.themes"));

    screen.NewUserThemeForTest();
    CHECK(screen.StagedUserThemesForTest().size() == 2);
    CHECK(screen.StagedUserThemesForTest()[1].name == "My theme 2");
    CHECK(screen.StagedThemeKeyForTest() == "user2");

    screen.RenameUserThemeForTest("user2", "Midnight");
    CHECK(screen.StagedUserThemesForTest()[1].name == "Midnight");
    CHECK(screen.StagedThemeKeyForTest() == "user2");
    screen.RenameUserThemeForTest("user2", "My theme 1");  // taken: refused
    screen.RenameUserThemeForTest("user2", "Nord");        // a preset's: refused
    CHECK(screen.StagedUserThemesForTest()[1].name == "Midnight");
    screen.RenameUserThemeForTest("nord", "Mine");  // presets aren't renamed
    CHECK(screen.StagedUserThemesForTest().size() == 2);

    screen.DeleteUserThemeForTest("user1");  // not the chosen one: the choice stays
    CHECK(screen.StagedThemeKeyForTest() == "user2");
    screen.DeleteUserThemeForTest("user2");  // the chosen one: back to the preset of its kind
    CHECK(screen.StagedUserThemesForTest().empty());
    CHECK(screen.StagedThemeKeyForTest() == "dark");
    CHECK(host.theme.palette_key() == "dark");
    screen.DeleteUserThemeForTest("nord");  // presets aren't deleted
    CHECK(screen.StagedThemeKeyForTest() == "dark");

    // Leaving Appearance closes the theme page; Discard puts everything back.
    screen.SetActiveRail(kRailCapture);
    screen.SetActiveRail(kRailAppearance);
    screen.DiscardAllForTest();
    CHECK(screen.StagedThemeKeyForTest() == "nord");
    CHECK(screen.StagedUserThemesForTest().empty());
    CHECK(host.theme.palette_key() == "nord");
}

// The old Appearance page showed any key it didn't place as a plain row; the tabs place each one by
// hand, so a key added to these groups has to be added to a tab too, or this fails.
TEST_CASE("ui: every Appearance and Notifications setting has a control on one of the tabs") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    auto config = DefaultConfigJson();
    config.Set("ui.screen_frame", JsonValue::MakeBool(true));
    config.Set("ui.panel_position", JsonValue::MakeStr("top"));
    config.Set("ui.toast_enabled", JsonValue::MakeBool(true));
    config.Set("ui.themes", ombra::SerializeUserThemes({{"user1", "Mine", ombra::kUiPalettes[0].colors}}));
    config.Set("ui.theme", JsonValue::MakeStr("user1"));  // its six colours show on the theme page
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailAppearance);
    std::set<std::string> found;
    for (int tab : {static_cast<int>(kLook), static_cast<int>(kLayout), static_cast<int>(kNotifications), -1}) {
        if (tab < 0) {
            screen.SetActiveSubTab(kLook);
            screen.OpenThemeGalleryForTest(true);
        } else {
            screen.SetActiveSubTab(tab);
        }
        screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
        for (const auto& spec : specs)
            if (screen.ControlForTest(spec.key)) found.insert(spec.key);
    }
    for (const auto& spec : specs) {
        if (!spec.implemented || (spec.group != "Appearance" && spec.group != "Notifications")) continue;
        if (std::string_view(spec.key) == "ui.toast_with_panel") continue;  // in the HUD editor only
        CAPTURE(spec.key);
        CHECK(found.count(spec.key));
    }
}

// The disk buffer says where the file goes and whether it fits; an old file there counts as free,
// since the next start replaces it.
TEST_CASE("ui: the disk buffer location says whether the file fits") {
    DiskLocation loc;
    loc.drive = L"C:";
    loc.is_default = true;
    CHECK(loc.Caption() == L"Default folder · Free space unknown on C:");
    loc.free_bytes = 100.0 * 1024 * 1024 * 1024;
    CHECK(loc.Caption() == L"Default folder · 100.0 GB free on C:");  // no engine: size unknown
    loc.is_default = false;
    loc.file_bytes = 312.0 * 1024 * 1024;
    CHECK(loc.Fits());
    CHECK(loc.Caption() == L"Buffer file 312 MB · 100.0 GB free on C:");
    loc.free_bytes = 200.0 * 1024 * 1024;
    CHECK_FALSE(loc.Fits());
    CHECK(loc.Caption() == L"Needs 312 MB, only 200 MB free on C:");
    loc.reusable_bytes = 312.0 * 1024 * 1024;  // last start's ring.dat
    CHECK(loc.Fits());
}

// The hand cursor comes from the same routing clicks take: a hand over a control, an arrow over a
// card's title or the empty page, and the scroll offset applied on the way down.
TEST_CASE("ui: the cursor is a hand over controls and an arrow elsewhere") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailAppearance);
    screen.SetActiveSubTab(2);  // Notifications
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    auto card = PageCard(screen, L"Notifications");
    auto sw = screen.ControlForTest("ui.toast_enabled");
    REQUIRE(card);
    REQUIRE(sw);
    const Rect hc = sw->bounds;
    auto mid = [](const Rect& r) { return Point{(r.left + r.right) * 0.5f, (r.top + r.bottom) * 0.5f}; };
    CHECK(screen.CursorAt(mid(hc)) == CursorKind::Hand);                                   // the on/off switch
    CHECK(screen.CursorAt(Point{card->bounds.left + 20, card->bounds.top + 20}) == CursorKind::Arrow);  // card title
    CHECK(screen.CursorAt(Point{5, 790}) == CursorKind::Arrow);

    // Scrolled: the same control is now higher on screen by the scroll amount. A short viewport,
    // since Appearance doesn't scroll at full height.
    screen.Layout(Rect{0, 0, 1280, 450}, 1.0f);
    const float sy = 40.0f;
    REQUIRE(screen.MaxScrollForTest() >= sy);
    sw = screen.ControlForTest("ui.toast_attach");  // lower down: still in view once scrolled
    REQUIRE(sw);
    const Rect hs = sw->bounds;
    REQUIRE(hs.top - sy > 0.0f);
    REQUIRE(hs.bottom - sy < 450.0f - 60.0f);  // above the Save bar's room
    screen.ScrollForTest(sy);
    CHECK(screen.CursorAt(Point{mid(hs).x, mid(hs).y - sy}) == CursorKind::Hand);
}

TEST_CASE("ui: the panel position picker maps edges and middle to their options") {
    PanelPositionControl picker;
    picker.options = {L"center", L"top", L"bottom", L"left", L"right"};
    picker.bounds = Rect{0, 0, 160, 90};  // exactly 16:9
    auto at = [&](float x, float y) { return picker.ZoneAt(Point{x, y}); };
    CHECK(at(80, 45) == 0);
    CHECK(at(80, 5) == 1);
    CHECK(at(80, 85) == 2);
    CHECK(at(5, 45) == 3);
    CHECK(at(155, 45) == 4);
    CHECK(at(200, 45) == -1);
    int picked = -1;
    picker.on_change = [&](int i) { picked = i; };
    CHECK(picker.OnMouseDown(Point{80, 85}));
    CHECK(picked == 2);
    CHECK(picker.selected == 2);
}

TEST_CASE("ui: Replay length names its lengths without changing the committed value") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailReplay);
    screen.SetActiveSubTab(0);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    auto replay = ContainerTitled(screen, L"Replay");
    REQUIRE(replay);
    CHECK(RowTitles(*replay) == std::vector<std::wstring>{ L"Replay length", L"Keep it in" });
    auto menu = std::dynamic_pointer_cast<SelectControl>(screen.ControlForTest("buffer.seconds"));
    REQUIRE(menu);
    CHECK(menu->options == std::vector<std::wstring>{ L"15 s", L"30 s", L"45 s", L"1 min", L"2 min", L"3 min",
                                                      L"5 min", L"10 min", L"20 min", L"30 min", L"Custom" });
    CHECK(menu->options[menu->selected] == L"1 min");
    CHECK_FALSE(screen.ControlForTest("buffer.seconds.custom"));

    // Pick "2 min"; the staged value must be the number of seconds, not the label.
    menu->on_change(4);
    const ombra::JsonValue* staged = screen.StagedValueForTest("buffer.seconds");
    REQUIRE(staged);
    CHECK(staged->type == ombra::JsonValue::Type::Number);
    CHECK(staged->num == doctest::Approx(120.0));
}

TEST_CASE("ui: Replay length's Custom steps a length of its own") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    auto config = DefaultConfigJson();
    config.Set("buffer.seconds", JsonValue::MakeNum(120.0));
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailReplay);
    screen.SetActiveSubTab(0);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    auto menu = [&] { return std::dynamic_pointer_cast<SelectControl>(screen.ControlForTest("buffer.seconds")); };
    auto custom = [&] { return std::dynamic_pointer_cast<StepperControl>(screen.ControlForTest("buffer.seconds.custom")); };
    auto staged = [&] {
        const ombra::JsonValue* v = screen.StagedValueForTest("buffer.seconds");
        return v ? v->num : -1.0;
    };
    auto step = [&](UINT vk) {
        auto s = custom();
        REQUIRE(s);
        s->focused = true;
        s->OnKeyDown(vk);
    };
    REQUIRE(menu());
    menu()->on_change(10);  // Custom: nothing staged yet, the stepper starts at the length
    REQUIRE(custom());
    CHECK(custom()->value == doctest::Approx(120.0));
    CHECK(staged() == -1.0);

    // 15 s steps under 2 min, 30 s under 5 min, then minutes; landing on a listed length keeps Custom.
    step(VK_LEFT);
    CHECK(staged() == doctest::Approx(105.0));
    step(VK_RIGHT);
    CHECK(staged() == -1.0);  // back at the saved 2 min: no edit
    REQUIRE(custom());
    CHECK(custom()->value == doctest::Approx(120.0));
    CHECK(menu()->options[menu()->selected] == L"Custom");
    step(VK_RIGHT);
    CHECK(staged() == doctest::Approx(150.0));
    // From 5 min up goes by a minute, and down by 30 s.
    custom()->value = 300.0;
    step(VK_RIGHT);
    CHECK(staged() == doctest::Approx(360.0));
    custom()->value = 300.0;
    step(VK_LEFT);
    CHECK(staged() == doctest::Approx(270.0));

    // A listed length drops the stepper.
    menu()->on_change(4);
    CHECK(staged() == -1.0);  // the saved length
    CHECK_FALSE(custom());
    CHECK(menu()->options[menu()->selected] == L"2 min");
}

namespace {
void PressAt(SettingsScreen& screen, const Widget& w) {
    const Point pt{(w.bounds.left + w.bounds.right) * 0.5f,
                   (w.bounds.top + w.bounds.bottom) * 0.5f - screen.ScrollYForTest()};
    screen.OnMouseDown(pt);
    screen.OnMouseUp(pt);
}
// The focused controls of a page, wherever they sit.
std::vector<Widget*> FocusedIn(const SettingsScreen& screen) {
    std::vector<Widget*> open, found;
    for (const auto& c : screen.PageChildrenForTest()) open.push_back(c.get());
    while (!open.empty()) {
        Widget* w = open.back();
        open.pop_back();
        if (w->focused) found.push_back(w);
        w->AppendChildren(open);
    }
    return found;
}
}  // namespace

// Space chooses what has the keys; the eye and the action link are the mouse's.
TEST_CASE("ui: a key on a display or a tile chooses it, never its hide or action spot") {
    int hidden = 0, acted = 0;
    ScreenControl screen;
    screen.focused = true;
    screen.on_hide = [&] { ++hidden; };
    CHECK(screen.OnKeyDown(VK_SPACE));
    CHECK(screen.selected);
    CHECK(screen.OnKeyDown(VK_RETURN));
    CHECK_FALSE(screen.selected);

    TileControl tile;
    tile.focused = tile.multi = true;
    tile.on_hide = [&] { ++hidden; };
    tile.on_action = [&] { ++acted; };
    CHECK(tile.OnKeyDown(VK_SPACE));
    CHECK(tile.selected);
    CHECK(hidden == 0);
    CHECK(acted == 0);
    tile.enabled = false;
    CHECK_FALSE(tile.OnKeyDown(VK_SPACE));
    CHECK(tile.selected);
}

TEST_CASE("ui: Space or Enter opens a folder row, a fold and a shortcut, only with the focus") {
    int browsed = 0, folded = 0, clicked = 0, recording = 0;
    PathControl path;
    path.on_browse = [&] { ++browsed; };
    FoldRow fold;
    fold.on_toggle = [&] { ++folded; };
    RowButton line;
    line.on_click = [&] { ++clicked; };
    KeyCaptureControl keys;
    keys.on_recording_changed = [&](bool on) { recording += on; };
    const std::vector<Control*> all{&path, &fold, &line, &keys};
    for (Control* c : all) {
        CHECK_FALSE(c->OnKeyDown(VK_RETURN));
        c->focused = true;
        CHECK_FALSE(c->OnKeyDown(VK_RIGHT));
        c->enabled = false;
        CHECK_FALSE(c->OnKeyDown(VK_SPACE));
        c->enabled = true;
        CHECK(c->OnKeyDown(VK_RETURN));
    }
    for (Control* c : {all[0], all[1], all[2]}) CHECK(c->OnKeyDown(VK_SPACE));
    CHECK_FALSE(keys.OnKeyDown(VK_SPACE));  // recording: its keys come another way
    CHECK(browsed == 2);
    CHECK(folded == 2);
    CHECK(clicked == 2);
    CHECK(recording == 1);
}

TEST_CASE("ui: arrows pick an accent, and the custom swatch waits for Enter") {
    int changed = 0, edited = 0;
    ColorPickerControl colors;
    colors.presets.resize(3);
    colors.selected = 1;
    colors.focused = true;
    colors.on_change = [&](int) { ++changed; };
    colors.on_edit_custom = [&](const Rect&) { ++edited; };
    CHECK(colors.OnKeyDown(VK_RIGHT));
    CHECK(colors.selected == 2);
    CHECK(colors.OnKeyDown(VK_RIGHT));
    CHECK(colors.cursor == 3);
    CHECK(colors.selected == 2);
    CHECK_FALSE(colors.OnKeyDown(VK_RIGHT));
    CHECK(changed == 1);
    CHECK(edited == 0);
    CHECK(colors.OnKeyDown(VK_RETURN));
    CHECK(edited == 1);
    CHECK(colors.cursor == 3);  // where the editor closes back to
    CHECK(colors.focus_visible);
}

TEST_CASE("ui: arrows walk the theme tiles, and New waits for Enter") {
    using Kind = ThemePickerControl::Kind;
    ThemePickerControl themes;
    for (int i = 0; i < 7; ++i) themes.tiles.push_back({i == 6 ? Kind::New : Kind::Palette, L"Theme", {}});
    themes.selected = 0;
    themes.focused = true;
    std::vector<int> chosen;
    themes.on_change = [&](int i) { chosen.push_back(i); };
    LayoutContext ctx;
    const Theme theme;
    ctx.theme = &theme;
    const float h = themes.Measure(LayoutConstraints::Available(500), ctx).height;
    themes.Arrange(Rect{0, 0, 500, h}, ctx);
    CHECK_FALSE(themes.OnKeyDown(VK_LEFT));
    CHECK_FALSE(themes.OnKeyDown(VK_UP));
    CHECK(themes.OnKeyDown(VK_DOWN));  // the tile under the first, so not its neighbour
    CHECK(themes.selected > 1);
    CHECK(themes.OnKeyDown(VK_UP));
    CHECK(themes.selected == 0);
    for (int i = 0; i < 6; ++i) CHECK(themes.OnKeyDown(VK_RIGHT));
    CHECK(themes.selected == 5);
    CHECK(themes.cursor == 6);
    CHECK(themes.focus_visible);
    CHECK(chosen.back() == 5);
    CHECK(themes.OnKeyDown(VK_SPACE));
    CHECK(chosen.back() == 6);
}

TEST_CASE("ui: an arrow moves the panel that way, through the middle") {
    PanelPositionControl panel;
    panel.options = {L"left", L"center", L"right", L"top", L"bottom"};
    panel.selected = 0;
    panel.focused = true;
    CHECK_FALSE(panel.OnKeyDown(VK_LEFT));  // already there: the page may use the key
    CHECK(panel.OnKeyDown(VK_RIGHT));
    CHECK(panel.selected == 1);
    CHECK(panel.OnKeyDown(VK_RIGHT));
    CHECK(panel.selected == 2);
    CHECK(panel.OnKeyDown(VK_UP));
    CHECK(panel.selected == 3);
    CHECK(panel.OnKeyDown(VK_DOWN));
    CHECK(panel.selected == 1);
    CHECK_FALSE(panel.OnKeyDown(VK_SPACE));
}

TEST_CASE("ui: the sent list's lines take keys and clicks, its buttons after the open one") {
    SentList list;
    list.items.resize(3);
    for (int i = 0; i < 3; ++i) list.items[i].id = "sent:" + std::to_string(i);
    list.open = 1;
    std::vector<int> toggled;
    list.on_toggle = [&](int i) { toggled.push_back(i); };
    LayoutContext ctx;
    const Theme theme;
    ctx.theme = &theme;
    list.Arrange(Rect{0, 0, 800, 600}, ctx);
    std::vector<Widget*> kids;
    list.AppendChildren(kids);
    REQUIRE(kids.size() == 6);
    CHECK(kids[0] == list.folder.get());
    CHECK(kids[2]->id == "sent:1");
    CHECK(kids[3] == list.copy.get());
    CHECK(kids[4] == list.notepad.get());
    kids[5]->focused = true;
    CHECK(list.OnKeyDown(VK_RETURN));
    const Rect r = list.RowRect(0);
    CHECK(list.OnMouseDown(Point{(r.left + r.right) / 2, (r.top + r.bottom) / 2}));
    CHECK(toggled == std::vector<int>{2, 0});
    CHECK(kids[1]->focused);
    CHECK_FALSE(kids[5]->focused);
    bool row_had_keys = true;  // Copy rebuilds the page, which hands the focus on to the row that has it
    list.copy->on_click = [&] { row_had_keys = kids[1]->focused; };
    const Rect c = list.copy->bounds;
    CHECK(list.OnMouseDown(Point{(c.left + c.right) / 2, (c.top + c.bottom) / 2}));
    list.OnMouseUp(Point{(c.left + c.right) / 2, (c.top + c.bottom) / 2});
    CHECK_FALSE(row_had_keys);
}

TEST_CASE("ui: a tile grid takes keys and keeps one tile chosen") {
    TileGrid grid;
    for (int i = 0; i < 3; ++i) grid.tiles.push_back(std::make_shared<TileControl>());
    grid.tiles[0]->selected = true;
    grid.tiles[2]->focused = true;
    int changes = 0;
    grid.tiles[2]->on_change = [&](bool) { ++changes; };
    CHECK_FALSE(grid.OnKeyDown(VK_LEFT));
    CHECK(grid.tiles[0]->selected);
    CHECK(grid.OnKeyDown(VK_SPACE));
    CHECK(changes == 1);
    CHECK_FALSE(grid.tiles[0]->selected);
    CHECK(grid.tiles[2]->selected);
    std::vector<Widget*> kids;
    grid.AppendChildren(kids);
    CHECK(kids.size() == 3);
}

TEST_CASE("ui: the displays beside a game tile take keys; the game tile doesn't") {
    auto diagram = std::make_shared<MonitorDiagram>();
    diagram->screens.push_back(std::make_shared<ScreenControl>());
    diagram->screens[0]->focused = true;
    RecordingSources both;
    both.game = std::make_shared<TileControl>();
    both.game->focused = true;
    both.displays = diagram;
    CHECK(both.OnKeyDown(VK_SPACE));
    CHECK(diagram->screens[0]->selected);
    CHECK_FALSE(both.game->selected);
    std::vector<Widget*> kids;
    both.AppendChildren(kids);
    CHECK(kids == std::vector<Widget*>{diagram.get()});

    RecordingSources alone;
    alone.game = both.game;
    CHECK_FALSE(alone.OnKeyDown(VK_SPACE));
    kids.clear();
    alone.AppendChildren(kids);
    CHECK(kids.empty());
}

// Tab, and the focus kept over a rebuild, find a control by its id.
TEST_CASE("ui: every stop on every Settings page has an id of its own") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    auto config = DefaultConfigJson();
    config.Set("ui.themes", ombra::SerializeUserThemes({{"user1", "Mine", ombra::kUiPalettes[0].colors}}));
    config.Set("ui.theme", JsonValue::MakeStr("user1"));
    screen.InitSchema(RealSpecs(), &config);
    std::set<std::string> problems;
    const auto check = [&](const std::string& where) {
        screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
        std::map<std::string, int> seen;
        for (Control* c : screen.KeyStopsForTest()) {
            std::string what = where + ": " + typeid(*c).name();
            if (auto* b = dynamic_cast<ButtonControl*>(c)) what += " " + ombra::NarrowUtf8(b->label);
            if (c->id.empty()) problems.insert(what + " has no id");
            else if (++seen[c->id] == 2) problems.insert(what + " repeats " + c->id);
        }
    };
    screen.SeedGamesForSnapshot();
    screen.SeedRecordingGpusForSnapshot();
    screen.SeedAddonsForSnapshot();
    for (int rail = kRailCapture; rail <= kRailAddons; ++rail) {
        screen.SetActiveRail(rail);
        screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
        const auto* tabs = screen.SubTabBarForTest();
        const int n = tabs ? static_cast<int>(tabs->tabs.size()) : 1;
        for (int sub = 0; sub < n; ++sub) {
            screen.SetActiveSubTab(sub);
            check("page " + std::to_string(rail) + "/" + std::to_string(sub));
        }
    }
    screen.SetActiveRail(kRailCapture);
    screen.SetActiveSubTab(0);
    screen.SeedMonitorsForSnapshot(3, true);
    check("monitors");
    screen.SeedWindowsForSnapshot(4, "");
    check("windows");
    screen.SetActiveSubTab(1);
    screen.SeedAudioForSnapshot(0.0f);
    check("audio");
    screen.SetActiveRail(kRailAdvanced);
    screen.SetActiveSubTab(1);
    for (const char* state : {"idle", "checking", "downloading", "available", "ready", "installing", "failed"})
        for (const char* kind : {"installer", "portable"}) {
            screen.SeedUpdateForSnapshot(state, kind, "9.9.9");
            check(std::string("update ") + state + " " + kind);
        }
    screen.SetActiveRail(kRailAppearance);
    screen.SetActiveSubTab(kLook);
    screen.OpenThemeGalleryForTest(true);
    check("themes");
    screen.SetActiveRail(kRailAddons);
    for (const auto& a : screen.AddonsForTest()) {
        screen.OpenAddonPage(a.id);
        check("add-on " + a.id);
        // Every game row open.
        for (Control* c : screen.KeyStopsForTest())
            if (c->id.ends_with(":fold")) {
                c->focused = true;
                c->OnKeyDown(VK_RETURN);
                break;
            }
        check("add-on " + a.id + " unfolded");
    }
    screen.OpenAddonPage("");
    screen.SetActiveSubTab(0);
    for (const char* kind : {"confined", "full", "update", "refused"}) {
        screen.SeedAddonOfferForSnapshot(kind);
        check(std::string("offer ") + kind);
    }
    for (const char* state : {"list", "missing", "offline", "stale", "downloading", "refused", "offer"}) {
        screen.SeedCatalogForSnapshot(state);
        check(std::string("browse ") + state);
    }
    screen.SetActiveRail(kRailCapture);
    screen.ApplySettingChangeForTest("ui.card_borders", JsonValue::MakeBool(false));
    check("save bar");
    // One sent record, open.
    namespace fs = std::filesystem;
    const fs::path dir = ombra::sent_records::Dir();
    fs::create_directories(dir);
    const fs::path record = dir / L"9c0d1e2f.txt";
    std::ofstream(record) << ombra::sent_records::kErrorTitle << "9c0d1e2f\n\nEvent:\n{}\n";
    screen.SetActiveRail(kRailAdvanced);
    screen.SetActiveSubTab(1);
    screen.ReloadSentRecords();
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    for (Control* c : screen.KeyStopsForTest())
        if (c->id.starts_with("sent:")) {
            c->focused = true;
            c->OnKeyDown(VK_RETURN);
            break;
        }
    check("sent record");
    CHECK(screen.SentListForTest()->open == 0);
    fs::remove(record);
    for (const auto& p : problems) FAIL_CHECK(p);
}

namespace {
}  // namespace

TEST_CASE("ui: Tab goes round every stop of a Settings page and Shift+Tab back, each in view") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    auto config = DefaultConfigJson();
    config.Set("ui.themes", ombra::SerializeUserThemes({{"user1", "Mine", ombra::kUiPalettes[0].colors}}));
    config.Set("ui.theme", JsonValue::MakeStr("user1"));
    screen.InitSchema(RealSpecs(), &config);
    const auto layout = [&] { screen.Layout(Rect{0, 0, 1100, 460}, 1.0f); };
    std::set<std::string> problems;
    const auto round = [&](const std::string& where) {
        layout();
        std::vector<std::string> ids;
        for (Control* c : screen.KeyStopsForTest()) ids.push_back(c->id);
        REQUIRE(!ids.empty());
        const auto at = [&]() -> Control* {
            Control* on = nullptr;
            for (Control* c : screen.KeyStopsForTest())
                if (c->focused) {
                    if (on) problems.insert(where + ": both " + on->id + " and " + c->id + " focused");
                    on = c;
                }
            return on;
        };
        // From nothing to the last stop, so that the next Tab is on the first.
        for (Control* c : screen.KeyStopsForTest()) c->focused = c->focus_visible = false;
        screen.KeyStopsForTest().back()->focused = true;
        const auto step = [&](const std::string& want) {
            screen.OnKeyDown(VK_TAB);
            screen.RebuildForTest();  // as a reply landing does
            layout();
            Control* on = at();
            if (!on || on->id != want) {
                problems.insert(where + ": on " + (on ? on->id : "nothing") + ", not " + want);
                return;
            }
            if (!on->focus_visible) problems.insert(where + ": no ring on " + want);
            bool in_page = false;
            std::vector<Widget*> open;
            for (const auto& c : screen.PageChildrenForTest()) open.push_back(c.get());
            while (!open.empty() && !in_page) {
                Widget* w = open.back();
                open.pop_back();
                in_page = w == on;
                w->AppendChildren(open);
            }
            if (!in_page) return;
            const Rect view = screen.PageViewForTest(), r = on->FocusRect();
            const float y = screen.PageScrollForTest();
            const bool top_in = r.top - y >= view.top - 0.5f && r.top - y < view.bottom;
            const bool fits = r.bottom - r.top <= view.bottom - view.top;
            if (!top_in || (fits && r.bottom - y > view.bottom + 0.5f)) problems.insert(where + ": out of view: " + want);
            const Rect clip = screen.ScrollAreaForTest().ClipRect(host.GetTheme(), 1.0f);
            const float room = host.GetTheme().size.focus_room() - 0.01f;
            if (r.left - room < clip.left || r.right + room > clip.right || r.top - y - room < clip.top ||
                (fits && r.bottom - y + room > clip.bottom))
                problems.insert(where + ": ring cut off: " + want);
        };
        for (const auto& id : ids) step(id);
        step(ids.front());
        HoldShift(true);
        for (size_t i = ids.size(); i-- > 0;) step(ids[i]);
        HoldShift(false);
    };
    screen.SeedGamesForSnapshot();
    screen.SeedAddonsForSnapshot();
    for (int rail = kRailCapture; rail <= kRailAddons; ++rail) {
        screen.SetActiveRail(rail);
        layout();
        const auto* tabs = screen.SubTabBarForTest();
        const int n = tabs ? static_cast<int>(tabs->tabs.size()) : 1;
        for (int sub = 0; sub < n; ++sub) {
            screen.SetActiveSubTab(sub);
            round("page " + std::to_string(rail) + "/" + std::to_string(sub));
        }
    }
    screen.SetActiveRail(kRailAppearance);
    screen.SetActiveSubTab(kLook);
    screen.OpenThemeGalleryForTest(true);
    round("themes");
    screen.ApplySettingChangeForTest("ui.card_borders", JsonValue::MakeBool(false));
    round("themes, Save bar up");
    for (const auto& p : problems) FAIL_CHECK(p);
}

TEST_CASE("ui: the keys stay where they were when Settings changes under them") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    auto config = DefaultConfigJson();
    screen.InitSchema(RealSpecs(), &config);
    const auto layout = [&] { screen.Layout(Rect{0, 0, 1280, 800}, 1.0f); };
    const auto key = [&](UINT vk) {
        const bool took = screen.OnKeyDown(vk);
        layout();
        return took;
    };
    const auto on = [&] {
        std::string id;
        for (Control* c : screen.KeyStopsForTest())
            if (c->focused) id += c->id + ";";
        return id;
    };
    const auto tab_to = [&](const std::string& id) {
        for (int i = 0; i < 200 && on() != id + ";"; ++i) key(VK_TAB);
        REQUIRE(on() == id + ";");
    };
    layout();

    SUBCASE("the rail keeps them while its arrows change the page") {
        key(VK_TAB);
        CHECK(on() == "rail;");
        CHECK(key(VK_DOWN));
        CHECK(key(VK_DOWN));
        CHECK(on() == "rail;");
    }
    SUBCASE("a page opened by key takes them on its first stop, and so does the page it goes back to") {
        screen.SetActiveRail(kRailAppearance);
        screen.SetActiveSubTab(kLook);
        layout();
        tab_to("themes-open");
        CHECK(key(VK_RETURN));
        CHECK(on() == "themes-back;");
        CHECK(key(VK_RETURN));
        CHECK(on() != "");
    }
    SUBCASE("the file name: Tab leaves it with the edit kept, Esc then Tab goes on after it") {
        screen.SetActiveRail(kRailReplay);
        screen.SetActiveSubTab(1);
        layout();
        std::string field;
        for (Control* c : screen.KeyStopsForTest())
            if (dynamic_cast<TemplateFieldControl*>(c)) field = c->id;
        REQUIRE(!field.empty());
        tab_to(field);
        CHECK(screen.OnChar(L'x'));
        layout();
        CHECK(on() == field + ";");
        key(VK_TAB);
        const std::string after = on();
        CHECK(after != field + ";");
        CHECK(after != "");
        CHECK(screen.KeyStopsForTest().back()->id == "save");  // staged
        HoldShift(true);
        key(VK_TAB);
        HoldShift(false);
        CHECK(on() == field + ";");
        key(VK_ESCAPE);
        CHECK(on() == "");
        key(VK_TAB);
        CHECK(on() == after);
    }
    SUBCASE("a link to another page goes there on the key, onto its first stop") {
        screen.SeedRecordingGpusForSnapshot();
        screen.SetActiveRail(kRailReplay);
        screen.SetActiveSubTab(0);
        layout();
        tab_to("gpu-change");
        CHECK(key(VK_RETURN));
        for (Control* c : screen.KeyStopsForTest())
            if (auto* r = dynamic_cast<NavRail*>(c)) CHECK(r->selected == kRailAdvanced);
        CHECK(on() != "");
    }
    SUBCASE("a row removed by key: Tab goes on to the next row, Shift+Tab to the one before") {
        screen.SeedAudioForSnapshot(0.0f);
        screen.SetActiveRail(kRailCapture);
        screen.SetActiveSubTab(1);
        layout();
        screen.EditAudioListForTest();  // every source but the first gets its Remove
        layout();
        std::vector<std::string> ids, removes;
        const auto stops = [&] {
            ids.clear();
            removes.clear();
            for (Control* c : screen.KeyStopsForTest()) {
                ids.push_back(c->id);
                if (c->id.starts_with("audio.remove:")) removes.push_back(c->id);
            }
        };
        stops();
        REQUIRE(removes.size() >= 2);
        const std::string gone = removes[0];
        const std::vector<std::string> before = ids;
        for (const bool back : {false, true}) {
            tab_to(back ? removes[1] : gone);
            const std::string from = back ? removes[1] : gone;
            CHECK(key(VK_RETURN));
            stops();
            // The nearest stop on that side that is still there.
            std::string want;
            const auto at = std::find(before.begin(), before.end(), from);
            const auto left = [&](const std::string& id) { return std::find(ids.begin(), ids.end(), id) != ids.end(); };
            if (back) {
                for (auto it = at; it != before.begin() && want.empty();) if (left(*--it)) want = *it;
            } else {
                for (auto it = at + 1; it != before.end() && want.empty(); ++it) if (left(*it)) want = *it;
            }
            REQUIRE(!left(from));
            HoldShift(back);
            key(VK_TAB);
            HoldShift(false);
            CHECK(on() == want + ";");
        }
    }
    SUBCASE("a control scrolled away is back in view before its menu opens") {
        screen.SetActiveRail(kRailAppearance);
        screen.SetActiveSubTab(kLook);
        screen.Layout(Rect{0, 0, 1100, 300}, 1.0f);
        for (Control* c : screen.KeyStopsForTest())
            if (c->id == "ui.language") c->focused = true;
        REQUIRE(on() == "ui.language;");
        screen.OnMouseWheel(-40.0f);
        const float away = screen.PageScrollForTest();
        REQUIRE(away > 0.0f);
        screen.OnKeyDown(VK_SPACE);
        CHECK(screen.PageScrollForTest() < away);  // at once, not at the next Layout
    }
    SUBCASE("a click takes them from the rail, and a reopen from everything") {
        key(VK_TAB);
        const Rect v = screen.PageViewForTest();
        screen.OnMouseDown(Point{v.left + 1, v.bottom - 1});
        CHECK(on() == "");
        key(VK_TAB);
        CHECK(on() == "rail;");
        screen.InitSchema(RealSpecs(), &config);
        layout();
        CHECK(on() == "");
    }
}

// Every staged change rebuilds the page's widgets, so a second arrow key used to go nowhere.
TEST_CASE("ui: a settings control keeps the keyboard focus across the rebuild its change causes") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    auto config = DefaultConfigJson();
    ombra::JsonValue desktop = ombra::JsonValue::MakeObject();
    desktop.Set("id", JsonValue::MakeStr("desktop"));
    desktop.Set("kind", JsonValue::MakeStr("output_loopback"));
    desktop.Set("device", JsonValue::MakeStr("default"));
    desktop.Set("mode", JsonValue::MakeStr("all"));
    desktop.Set("target", JsonValue::MakeStr(""));
    desktop.Set("enabled", JsonValue::MakeBool(true));
    desktop.Set("gain_db", JsonValue::MakeNum(0.0));
    ombra::JsonValue sources = ombra::JsonValue::MakeArray();
    sources.arr.push_back(desktop);
    config.Set("audio.sources", sources);
    screen.InitSchema(RealSpecs(), &config);
    const auto layout = [&] { screen.Layout(Rect{0, 0, 1280, 800}, 1.0f); };  // every frame does
    const auto key = [&](UINT vk) {
        const bool took = screen.OnKeyDown(vk);
        layout();
        return took;
    };
    const auto page = [&](int rail, int sub) {
        screen.SetActiveRail(rail);
        screen.SetActiveSubTab(sub);
        layout();
    };
    const auto control = [&](const char* k) {
        auto c = std::dynamic_pointer_cast<Control>(screen.ControlForTest(k));
        REQUIRE(c);
        return c;
    };

    SUBCASE("a segmented row steps twice, and keeps its ring") {
        page(kRailAppearance, 2);
        const auto seg = [&] { return std::dynamic_pointer_cast<SegmentedControl>(control("ui.toast_duration")); };
        const int first = seg()->selected;
        REQUIRE(first + 2 < static_cast<int>(seg()->options.size()));
        seg()->focused = seg()->focus_visible = true;
        CHECK(key(VK_RIGHT));
        CHECK(key(VK_RIGHT));
        CHECK(seg()->selected == first + 2);
        CHECK(seg()->focus_visible);
        CHECK(FocusedIn(screen).size() == 1);
    }
    SUBCASE("the notification position moves twice") {
        page(kRailAppearance, 2);
        const auto at = [&] { return std::dynamic_pointer_cast<ToastPositionControl>(control("ui.toast_position")); };
        at()->on_change(static_cast<int>(ToastSpot::TopLeft));
        layout();
        at()->focused = true;
        CHECK(key(VK_RIGHT));
        CHECK(key(VK_RIGHT));
        CHECK(at()->selected == static_cast<int>(ToastSpot::TopRight));
        CHECK_FALSE(at()->focus_visible);  // focused without a ring, as a click leaves it
    }
    SUBCASE("sharing tiles step twice") {
        page(kRailAdvanced, 1);
        const auto tiles = [&] { return std::dynamic_pointer_cast<LevelTilesControl>(control("diagnostics.sharing")); };
        tiles()->focused = true;
        CHECK(key(VK_LEFT));
        CHECK(tiles()->selected == 0);
        CHECK(key(VK_RIGHT));
        CHECK(tiles()->selected == 1);
    }
    SUBCASE("an audio source's volume steps twice") {
        page(kRailCapture, 1);
        const auto gain = [&]() -> StepperControl* {
            std::vector<Widget*> open;
            for (const auto& c : screen.PageChildrenForTest()) open.push_back(c.get());
            while (!open.empty()) {
                Widget* w = open.back();
                open.pop_back();
                if (auto* st = dynamic_cast<StepperControl*>(w)) return st;
                w->AppendChildren(open);
            }
            return nullptr;
        };
        REQUIRE(gain());
        const double first = gain()->value;
        gain()->focused = true;
        CHECK(key(VK_LEFT));
        const double second = gain()->value;
        CHECK(second < first);
        CHECK(key(VK_LEFT));
        CHECK(gain()->value < second);
    }
    SUBCASE("an accent steps twice") {
        page(kRailAppearance, 0);
        const auto colors = [&] { return std::dynamic_pointer_cast<ColorPickerControl>(control("ui.accent")); };
        const int first = colors()->selected;
        REQUIRE(first + 2 < static_cast<int>(colors()->presets.size()));
        colors()->focused = true;
        CHECK(key(VK_RIGHT));
        CHECK(key(VK_RIGHT));
        CHECK(colors()->selected == first + 2);
    }
    SUBCASE("a picker keeps its place on a part it hasn't chosen") {
        page(kRailAppearance, 0);
        const auto colors = [&] { return std::dynamic_pointer_cast<ColorPickerControl>(control("ui.accent")); };
        const int custom = static_cast<int>(colors()->presets.size());
        colors()->focused = true;
        colors()->cursor = custom;
        screen.ApplySettingChangeForTest("ui.card_borders", JsonValue::MakeBool(false));
        layout();
        CHECK(colors()->focused);
        CHECK(colors()->cursor == custom);
    }
    SUBCASE("the Save bar takes keys, and comes back without them") {
        page(kRailAppearance, 2);
        auto& bar = const_cast<SaveBar&>(screen.SettingsBarForTest());
        const auto edit = [&](bool on) {
            screen.ApplySettingChangeForTest("ui.toast_enabled", JsonValue::MakeBool(on));
            layout();
        };
        edit(false);
        REQUIRE(bar.visible);
        bar.discard.focused = true;
        CHECK(key(VK_RETURN));
        CHECK_FALSE(bar.visible);
        CHECK_FALSE(screen.StagedValueForTest("ui.toast_enabled"));
        edit(false);
        REQUIRE(bar.visible);
        CHECK_FALSE(key(VK_RETURN));
        CHECK(screen.StagedValueForTest("ui.toast_enabled"));
        bar.discard.focused = true;
        screen.OnMouseDown(Point{1, 1});  // off the bar
        CHECK_FALSE(bar.discard.focused);
    }
    SUBCASE("a click off the page takes the keys from a shortcut row") {
        page(kRailShortcuts, 0);
        auto row = screen.ShortcutRowForTest("hotkeys.save_replay").capture;
        REQUIRE(row);
        row->focused = true;
        screen.OnMouseDown(Point{1, 1});
        CHECK(FocusedIn(screen).empty());
        CHECK_FALSE(key(VK_RETURN));
        CHECK_FALSE(screen.IsRecordingShortcut());
    }
    SUBCASE("another page, or opening Settings again, starts unfocused") {
        page(kRailAppearance, 2);
        control("ui.toast_duration")->focused = true;
        page(kRailAppearance, 0);
        CHECK(FocusedIn(screen).empty());
        page(kRailAppearance, 2);
        CHECK(FocusedIn(screen).empty());
        control("ui.toast_duration")->focused = true;
        screen.InitSchema(RealSpecs(), &config);
        layout();
        CHECK(FocusedIn(screen).empty());
    }
    SUBCASE("a control the change takes away leaves nothing focused") {
        page(kRailAppearance, 2);
        control("ui.toast_duration")->focused = true;
        screen.ApplySettingChangeForTest("ui.toast_enabled", JsonValue::MakeBool(false));
        layout();
        CHECK_FALSE(screen.ControlForTest("ui.toast_duration"));
        CHECK(FocusedIn(screen).empty());
    }
    SUBCASE("a click in one card takes the focus from a card under it") {
        page(kRailReplay, 0);
        const auto below = control("encode.video_codec"), above = control("buffer.seconds");
        REQUIRE(above->bounds.bottom < below->bounds.top);
        below->focused = true;
        PressAt(screen, *above);
        CHECK(control("buffer.seconds")->focused);
        CHECK(FocusedIn(screen).size() == 1);
    }
    SUBCASE("a press outside the page (Save, a tab) takes the focus with it") {
        page(kRailAppearance, 2);
        control("ui.toast_duration")->focused = true;
        screen.ApplySettingChangeForTest("ui.toast_time_bar", JsonValue::MakeBool(false));  // the Save bar shows
        layout();
        REQUIRE(FocusedIn(screen).size() == 1);
        const Rect b = screen.SettingsBarForTest().discard.bounds;
        REQUIRE(b.right > b.left);
        const Point discard{(b.left + b.right) * 0.5f, (b.top + b.bottom) * 0.5f};
        CHECK(screen.OnMouseDown(discard));
        screen.OnMouseUp(discard);
        layout();
        CHECK(FocusedIn(screen).empty());
    }
    SUBCASE("a clicked button doesn't stay armed for Enter; the field it opens has the focus") {
        page(kRailAddons, 1);
        std::vector<Widget*> open;
        for (const auto& c : screen.PageChildrenForTest()) open.push_back(c.get());
        Widget* link = nullptr;
        while (!open.empty() && !link) {
            Widget* w = open.back();
            open.pop_back();
            if (w->id == "addon-link-open") link = w;
            w->AppendChildren(open);
        }
        REQUIRE(link);
        PressAt(screen, *link);
        layout();
        const auto focused = FocusedIn(screen);
        REQUIRE(focused.size() == 1);
        CHECK(focused[0]->id == "addon-link");
        // Enter submits it; what isn't a link is said there, with the field still in use.
        CHECK(screen.IsEditingText());
        for (wchar_t c : std::wstring(L"nonsense")) screen.OnChar(c);
        CHECK(screen.OnKeyDown(VK_RETURN));
        layout();
        CHECK(screen.LinkErrorForTest() != L"");
        REQUIRE(FocusedIn(screen).size() == 1);
        CHECK(FocusedIn(screen)[0]->id == "addon-link");
        // A link the engine can't look up: busy, then back in the field with the reason.
        while (!FocusedIn(screen).empty() && screen.LinkTextForTest() != L"") screen.OnKeyDown(VK_BACK);
        CHECK(screen.OnPaste(L"https://github.com/a/b"));
        CHECK(screen.LinkTextForTest() == L"https://github.com/a/b");
        host.defer_type = "addon_link";
        CHECK(screen.OnKeyDown(VK_RETURN));
        layout();
        CHECK(FocusedIn(screen).empty());
        REQUIRE(host.deferred.size() == 1);
        host.deferred[0]();
        layout();
        CHECK(screen.LinkErrorForTest() != L"");
        REQUIRE(FocusedIn(screen).size() == 1);
        CHECK(FocusedIn(screen)[0]->id == "addon-link");
        // Esc leaves the field, not the overlay.
        CHECK(screen.IsEditingText());
        CHECK(screen.OnKeyDown(VK_ESCAPE));
        CHECK_FALSE(screen.IsEditingText());
    }
}

// A value outside the presets used to leave the control on index 0: a 90 s buffer showed "30s" as
// selected, a 165 fps capture showed "30".
TEST_CASE("ui: a choice shows a current value that isn't one of its presets") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    auto config = DefaultConfigJson();
    config.Set("buffer.seconds", JsonValue::MakeNum(90.0));
    config.Set("capture.framerate", JsonValue::MakeNum(165.0));
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailReplay);
    screen.SetActiveSubTab(0);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    // Replay length has a Custom of its own: the menu says Custom and the stepper holds the length.
    auto menu = std::dynamic_pointer_cast<SelectControl>(screen.ControlForTest("buffer.seconds"));
    REQUIRE(menu);
    CHECK(menu->options[menu->selected] == L"Custom");
    auto custom = std::dynamic_pointer_cast<StepperControl>(screen.ControlForTest("buffer.seconds.custom"));
    REQUIRE(custom);
    CHECK(custom->value == doctest::Approx(90.0));
    auto fps = std::dynamic_pointer_cast<SelectControl>(screen.ControlForTest("capture.framerate"));
    REQUIRE(fps);
    CHECK(fps->options.back() == L"165 fps");
    CHECK(fps->selected == static_cast<int>(fps->options.size()) - 1);

    menu->on_change(1);
    const ombra::JsonValue* staged = screen.StagedValueForTest("buffer.seconds");
    REQUIRE(staged);
    CHECK(staged->num == doctest::Approx(30.0));
}

// The Output page's file-name field (a TemplateFieldControl). Every keystroke stages, and every
// staged edit rebuilds the page, so each check looks the field up again.
std::shared_ptr<TemplateFieldControl> FileNameField(const SettingsScreen& screen) {
    auto card = ContainerTitled(screen, L"Saved clips");
    auto row = card ? RowTitled(*card, L"File name") : nullptr;
    return row && !row->controls.empty() ? std::dynamic_pointer_cast<TemplateFieldControl>(row->controls[0]) : nullptr;
}

void OpenOutputPage(SettingsScreen& screen, JsonValue& config, const char* filename) {
    config.Set("output.filename", JsonValue::MakeStr(filename));
    screen.InitSchema(RealSpecs(), &config);
    screen.SetActiveRail(kRailReplay);
    screen.SetActiveSubTab(1);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
}

TEST_CASE("ui: the file name stages as typed; refused characters, Enter and Esc") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    auto config = DefaultConfigJson();
    OpenOutputPage(screen, config, "clip {time}");

    auto field = FileNameField(screen);
    REQUIRE(field);
    CHECK(field->text == L"clip {time}");
    CHECK(field->Preview().find(L"clip ") == 0);
    CHECK(!screen.IsEditingText());

    // Type at the end, with a character Windows rejects in between: staged on every key.
    field->focused = true;  // a click into the field
    screen.OnKeyDown(VK_END);
    for (wchar_t c : std::wstring(L" x:y")) screen.OnChar(c);
    const JsonValue* staged = screen.StagedValueForTest("output.filename");
    REQUIRE(staged);
    CHECK(staged->str == "clip {time} xy");
    field = FileNameField(screen);
    REQUIRE(field);
    CHECK(field->focused);  // the rebuilt field keeps focus and caret
    CHECK(field->Caret() == field->text.size());
    CHECK(screen.IsEditingText());

    // Esc puts back what the field held when the edit began, and leaves it.
    screen.OnKeyDown(VK_ESCAPE);
    CHECK(screen.StagedValueForTest("output.filename") == nullptr);
    field = FileNameField(screen);
    REQUIRE(field);
    CHECK(field->text == L"clip {time}");
    CHECK(!screen.IsEditingText());

    // Enter keeps what's staged.
    field->focused = true;
    screen.OnKeyDown(VK_HOME);
    for (wchar_t c : std::wstring(L"my ")) screen.OnChar(c);
    screen.OnKeyDown(VK_RETURN);
    staged = screen.StagedValueForTest("output.filename");
    REQUIRE(staged);
    CHECK(staged->str == "my clip {time}");
    CHECK(!screen.IsEditingText());
}

TEST_CASE("ui: a page rebuild mid-edit keeps the file name's focus, caret and what Esc reverts to") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    auto config = DefaultConfigJson();
    OpenOutputPage(screen, config, "clip");

    auto before = FileNameField(screen);
    REQUIRE(before);
    before->focused = true;
    screen.OnKeyDown(VK_HOME);
    for (wchar_t c : std::wstring(L"my ")) screen.OnChar(c);

    // Another staged edit rebuilds the page, as an async reply would.
    screen.ApplySettingChangeForTest("output.per_game_folders", JsonValue::MakeBool(false));
    auto after = FileNameField(screen);
    REQUIRE(after);
    CHECK(after != before);
    CHECK(after->focused);
    CHECK(after->text == L"my clip");
    CHECK(after->Caret() == 3);
    screen.OnKeyDown(VK_ESCAPE);
    CHECK(screen.StagedValueForTest("output.filename") == nullptr);
    CHECK(screen.StagedValueForTest("output.per_game_folders"));  // only the field's own edit goes
}

TEST_CASE("ui: a placeholder inserts at the caret; Reset shows off the default and puts it back") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    auto config = DefaultConfigJson();
    OpenOutputPage(screen, config, "{date}");

    auto field = FileNameField(screen);
    REQUIRE(field);
    REQUIRE(field->on_reset);  // off the default
    field->focused = true;
    screen.OnKeyDown(VK_HOME);
    for (wchar_t c : std::wstring(L"Clip ")) screen.OnChar(c);
    field = FileNameField(screen);
    REQUIRE(field);
    field->InsertToken(0);  // "+ Game"
    const JsonValue* staged = screen.StagedValueForTest("output.filename");
    REQUIRE(staged);
    CHECK(staged->str == "Clip {game}{date}");

    field = FileNameField(screen);
    REQUIRE(field);
    field->on_reset();
    staged = screen.StagedValueForTest("output.filename");
    REQUIRE(staged);
    CHECK(staged->str == "{game} {date} {time}{monitor_suffix}");
    field = FileNameField(screen);
    REQUIRE(field);
    CHECK(!field->on_reset);
}

TEST_CASE("ui: every implemented setting has an explicit form") {
    for (const auto& m : ombra::AllSettings()) {
        if (!m.implemented) continue;
        FieldForm form{};
        INFO("key ", m.key);
        CHECK(FieldFormFor(m.key, &form));
    }
}

// A Custom form only says a page draws the key; this checks one does, with the default config.
TEST_CASE("ui: every Custom setting has a control on some Settings page") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);
    std::function<void(const std::shared_ptr<Widget>&, std::set<const Widget*>&)> walk =
        [&](const std::shared_ptr<Widget>& w, std::set<const Widget*>& out) {
            if (!w) return;
            out.insert(w.get());
            if (auto f = std::dynamic_pointer_cast<FlexWidget>(w)) for (const auto& it : f->items) walk(it.widget, out);
            if (auto c = std::dynamic_pointer_cast<CardContainer>(w)) {
                for (const auto& a : c->actions) walk(a, out);
                for (const auto& r : c->rows) walk(r, out);
            }
            if (auto r = std::dynamic_pointer_cast<SettingRow>(w)) for (const auto& k : r->controls) walk(k, out);
            if (auto d = std::dynamic_pointer_cast<LevelDetail>(w)) walk(d->tiles, out);
            if (auto t = std::dynamic_pointer_cast<SwitchTable>(w))
                for (const auto& row : t->rows)
                    for (const auto& cell : row.cells) walk(cell, out);
        };
    std::set<std::string> drawn;
    for (int rail = 0; rail < kRailCount; ++rail) {
        screen.SetActiveRail(rail);
        const int subtabs = screen.SubTabBarForTest() ? static_cast<int>(screen.SubTabBarForTest()->tabs.size()) : 0;
        for (int sub = 0; sub < (std::max)(1, subtabs); ++sub) {
            if (subtabs) screen.SetActiveSubTab(sub);
            screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
            std::set<const Widget*> on_page;
            for (const auto& w : screen.PageChildrenForTest()) walk(w, on_page);
            for (const auto& spec : specs) {
                auto c = screen.ControlForTest(spec.key);
                if (c && on_page.count(c.get())) drawn.insert(spec.key);
            }
        }
    }
    const std::set<std::string> not_checked = {
        // Drawn as many controls, none registered under the key itself.
        "capture.monitors", "audio.sources", "audio.per_app_mode", "games.list", "encode.adapter",
        // Each add-on's own settings, drawn from its manifest.
        "addons",
        // Shown only once another setting allows it, which the default config doesn't.
        "encode.bitrate_kbps", "encode.cq", "encode.amf_av1_unaligned", "buffer.file_path",
        "capture.target_window", "ui.panel_attach", "ui.screen_frame_color", "ui.screen_frame_thickness",
        "ui.screen_frame_radius", "ui.themes",
        // In the HUD editor only.
        "ui.toast_with_panel",
    };
    for (const auto& spec : specs) {
        if (!spec.implemented || spec.form != FieldForm::Custom) continue;
        INFO("key ", spec.key);
        if (!not_checked.count(spec.key)) CHECK(drawn.count(spec.key));
    }
}

TEST_CASE("ui: the approved removals render nowhere, and duplicates render once") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);

    // Walk every page and collect every row title and labeled-control label.
    std::vector<std::wstring> seen;
    std::function<void(const std::shared_ptr<Widget>&)> walk = [&](const std::shared_ptr<Widget>& w) {
        if (!w) return;
        if (auto f = std::dynamic_pointer_cast<FlexWidget>(w)) for (const auto& it : f->items) walk(it.widget);
        if (auto r = std::dynamic_pointer_cast<SettingRow>(w)) seen.push_back(r->title);
        if (auto c = std::dynamic_pointer_cast<CardContainer>(w)) {
            if (!c->title.empty()) seen.push_back(c->title);
            for (const auto& row : c->rows) walk(row);
        }
    };
    for (int rail = 0; rail < kRailCount; ++rail) {
        screen.SetActiveRail(rail);
        const int subtabs = screen.SubTabBarForTest() ? static_cast<int>(screen.SubTabBarForTest()->tabs.size()) : 0;
        for (int sub = 0; sub < (std::max)(1, subtabs); ++sub) {
            if (subtabs) screen.SetActiveSubTab(sub);
            screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
            for (const auto& w : screen.PageChildrenForTest()) walk(w);
        }
    }
    auto count = [&](const wchar_t* t) { return std::count(seen.begin(), seen.end(), std::wstring(t)); };
    CHECK(count(L"Buffer size override") == 0);
    CHECK(count(L"Log size cap") == 0);
    CHECK(count(L"Overlap policy") == 0);
    CHECK(count(L"Start with Windows") == 1);
    CHECK(count(L"Hotkey method") == 1);
}

// The button's handler runs inside the card's own mouse dispatch; the page switch it asks for
// rebuilds the page (freeing that card), so it must land after dispatch returns, not during it.
TEST_CASE("ui: Video's Change GPU button opens Advanced > Encoder after the click") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailReplay);
    screen.SetActiveSubTab(0);
    screen.Layout(Rect{0, 0, 1280, 1400}, 1.0f);  // tall enough that nothing scrolls

    auto video = ContainerTitled(screen, L"Video");
    REQUIRE(video);
    auto gpu = RowTitled(*video, L"Recording GPU");
    REQUIRE(gpu);
    REQUIRE(gpu->controls.size() == 1);
    auto change = std::dynamic_pointer_cast<ButtonControl>(gpu->controls[0]);
    REQUIRE(change);
    const Rect b = change->bounds;
    const Point at{(b.left + b.right) * 0.5f, (b.top + b.bottom) * 0.5f - screen.ScrollYForTest()};
    REQUIRE(screen.OnMouseDown(at));
    screen.OnMouseUp(at);
    CHECK(screen.RailForTest().selected == kRailAdvanced);
    REQUIRE(screen.SubTabBarForTest());
    CHECK(screen.SubTabBarForTest()->selected == 0);  // Encoder
    CHECK(ContainerTitled(screen, L"Recording GPU"));
}

TEST_CASE("ui: Video rows show what each choice records; Custom adds a bitrate stepper") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    auto config = DefaultConfigJson();
    config.Set("encode.bitrate_kbps", JsonValue::MakeNum(40000));
    screen.InitSchema(specs, &config);
    screen.SeedSourceSizeForSnapshot(2560, 1440);
    screen.SeedDisplayFpsForSnapshot(144);
    screen.SetActiveRail(kRailReplay);
    screen.SetActiveSubTab(0);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    auto video = ContainerTitled(screen, L"Video");
    REQUIRE(video);
    CHECK(RowTitles(*video) ==
          std::vector<std::wstring>{ L"Resolution", L"Framerate", L"Codec", L"Bitrate", L"Recording GPU" });
    auto res = std::dynamic_pointer_cast<SelectControl>(screen.ControlForTest("capture.resolution"));
    REQUIRE(res);
    CHECK(res->options == std::vector<std::wstring>{ L"Native", L"1440p", L"1080p", L"720p" });
    CHECK(RowTitled(*video, L"Resolution")->help == L"Records 2560 × 1440");
    auto fps = std::dynamic_pointer_cast<SelectControl>(screen.ControlForTest("capture.framerate"));
    REQUIRE(fps);
    CHECK(fps->options.front() == L"Match display");
    CHECK(fps->options[1] == L"30 fps");
    CHECK(std::dynamic_pointer_cast<SegmentedControl>(screen.ControlForTest("encode.video_codec")));

    // The preset is the Bitrate menu; each choice names its number, computed the engine's way.
    auto preset = std::dynamic_pointer_cast<SelectControl>(screen.ControlForTest("encode.quality_preset"));
    REQUIRE(preset);
    REQUIRE(preset->options.size() == 5);
    const int high = ombra::QualityPresetToBitrate("high", 2560, 1440, 60, ombra::VideoCodec::AV1);
    CHECK(preset->selected == 2);
    CHECK(preset->options[2] == L"High · " + std::to_wstring(high / 1000) + L" Mbps");
    CHECK(preset->options[4] == L"Custom");
    CHECK_FALSE(screen.ControlForTest("encode.bitrate_kbps"));

    screen.ApplySettingChangeForTest("encode.quality_preset", JsonValue::MakeStr("custom"));
    auto stepper = std::dynamic_pointer_cast<StepperControl>(screen.ControlForTest("encode.bitrate_kbps"));
    REQUIRE(stepper);
    CHECK(stepper->value == doctest::Approx(40.0));
    CHECK(stepper->unit == L"Mbps");
    stepper->focused = true;
    CHECK(stepper->OnKeyDown(VK_RIGHT));
    const JsonValue* staged = screen.StagedValueForTest("encode.bitrate_kbps");
    REQUIRE(staged);
    CHECK(staged->num == doctest::Approx(41000.0));
}

TEST_CASE("ui: a Select opens its menu through the host, and a pick stages through the preset path") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailReplay);
    screen.SetActiveSubTab(0);
    screen.Layout(Rect{0, 0, 1280, 1400}, 1.0f);

    auto res = std::dynamic_pointer_cast<SelectControl>(screen.ControlForTest("capture.resolution"));
    REQUIRE(res);
    const Rect b = res->bounds;
    const Point at{(b.left + b.right) * 0.5f, (b.top + b.bottom) * 0.5f - screen.ScrollYForTest()};
    REQUIRE(screen.OnMouseDown(at));
    screen.OnMouseUp(at);
    CHECK(res->open);
    CHECK(host.dropdown_options == res->options);
    CHECK(host.dropdown_selected == res->selected);

    // Dismissed: nothing staged, the chevron back down.
    REQUIRE(host.dropdown_close);
    host.dropdown_close();
    CHECK_FALSE(res->open);
    CHECK_FALSE(screen.StagedValueForTest("capture.resolution"));

    REQUIRE(screen.OnMouseDown(at));
    screen.OnMouseUp(at);
    REQUIRE(host.dropdown_pick);
    host.dropdown_pick(2);
    const JsonValue* staged = screen.StagedValueForTest("capture.resolution");
    REQUIRE(staged);
    CHECK(staged->str == "1080p");
}

namespace {
// Clicks the Accent row's custom swatch and returns the colour editor the host was handed.
ColorEditorPopup* OpenAccentEditorForTest(SettingsScreen& screen, FakeScreenHost& host) {
    auto cp = std::dynamic_pointer_cast<ColorPickerControl>(screen.ControlForTest("ui.accent"));
    REQUIRE(cp);
    const Rect r = cp->CustomSwatchRect();
    const Point at{(r.left + r.right) * 0.5f, (r.top + r.bottom) * 0.5f - screen.ScrollYForTest()};
    REQUIRE(screen.OnMouseDown(at));
    screen.OnMouseUp(at);
    REQUIRE(host.popup);
    auto* editor = dynamic_cast<ColorEditorPopup*>(host.popup.get());
    REQUIRE(editor);
    return editor;
}
std::string StagedAccent(const SettingsScreen& screen) {
    const JsonValue* v = screen.StagedValueForTest("ui.accent");
    return v ? v->str : std::string("(not staged)");
}
}  // namespace

// Your own accent: the custom swatch opens the editor as the host's
// popup; a drag repaints with the colour and stages it once, on release; Enter stages a typed hex;
// Esc puts back what was there before it opened.
TEST_CASE("ui: the accent editor previews a drag, stages once on release, and Esc puts the old accent back") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();  // theme
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailAppearance);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    ColorEditorPopup* editor = OpenAccentEditorForTest(screen, host);
    CHECK(StagedAccent(screen) == "#f97316");  // opening it chooses your own colour, as any swatch click does
    CHECK(editor->Picked() == 0xf97316);

    // Into the square (it starts at the popup's padded top left), then along it.
    const Rect b = editor->bounds;
    const Point from{b.left + 40, b.top + 40}, to = Point{b.left + 120, b.top + 60};
    REQUIRE(editor->OnMouseDown(from));
    editor->OnMouseMove(to);
    const uint32_t dragged = editor->Picked();
    CHECK(dragged != 0xf97316);
    CHECK(host.theme.accent_id == AccentId::Custom);
    CHECK(host.theme.accent_rgb == dragged);              // the page repaints with it...
    CHECK(StagedAccent(screen) == "#f97316");             // ...but nothing is staged mid-drag
    editor->OnMouseUp(to);
    char hex[16];
    std::snprintf(hex, sizeof hex, "#%06x", dragged);
    CHECK(StagedAccent(screen) == hex);
    CHECK_FALSE(editor->Closed());  // the page rebuilt under it; the popup is the host's

    // Typing goes to the hex and starts it over; Enter stages it.
    for (wchar_t ch : std::wstring(L"#112233")) editor->OnChar(ch);
    CHECK(host.theme.accent_rgb == 0x112233);
    editor->OnKeyDown(VK_RETURN);
    CHECK(StagedAccent(screen) == "#112233");
    // Half a hex and Enter: says why, stages nothing.
    for (wchar_t ch : std::wstring(L"#12")) editor->OnChar(ch);
    editor->OnKeyDown(VK_RETURN);
    CHECK_FALSE(editor->HexField().error_text.empty());
    CHECK(StagedAccent(screen) == "#112233");

    // Esc: the first drops the half-typed hex, the second closes and puts the theme's back (no edit left).
    editor->OnKeyDown(VK_ESCAPE);
    CHECK_FALSE(editor->Closed());
    editor->OnKeyDown(VK_ESCAPE);
    CHECK(editor->Closed());
    CHECK_FALSE(screen.StagedValueForTest("ui.accent"));
    CHECK(host.theme.accent_id == AccentId::Theme);
}

TEST_CASE("ui: the accent row leads with the theme's own swatch, chosen by default") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);
    host.theme.ApplyThemeKey("mocha");
    screen.SetActiveRail(kRailAppearance);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    auto cp = std::dynamic_pointer_cast<ColorPickerControl>(screen.ControlForTest("ui.accent"));
    REQUIRE(cp);
    REQUIRE(cp->presets.size() == static_cast<size_t>(kAccentSwatchCount));
    CHECK(cp->lead == 1);
    CHECK(cp->selected == 0);
    CHECK(cp->presets[0] == 0xcba6f7u);  // Catppuccin's mauve
    REQUIRE(cp->on_change);
    cp->on_change(1);
    CHECK(StagedAccent(screen) == "mono");
    cp = std::dynamic_pointer_cast<ColorPickerControl>(screen.ControlForTest("ui.accent"));
    REQUIRE(cp);
    cp->on_change(0);
    CHECK_FALSE(screen.StagedValueForTest("ui.accent"));  // back to the default: nothing staged
}

// The near-red note is a line under the swatches: the Accent row grows to hold it, so Corners
// starts below it (it was drawn over the note, 2026-10-30), and the page still fits.
TEST_CASE("ui: an accent near the error red makes room for its note") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    auto config = DefaultConfigJson();
    config.Set("ui.accent", JsonValue::MakeStr("#830000"));
    screen.InitSchema(specs, &config);
    host.theme.ApplyAccentKey("#830000");
    screen.SetActiveRail(kRailAppearance);
    screen.Layout(Rect{0, 0, 780, 560}, 1.0f);
    auto cp = std::dynamic_pointer_cast<ColorPickerControl>(screen.ControlForTest("ui.accent"));
    auto corners = screen.ControlForTest("ui.corners");
    REQUIRE(cp);
    REQUIRE(corners);
    REQUIRE(cp->ShowsNote(host.theme));
    CHECK(cp->bounds.bottom - cp->bounds.top >= cp->HeightDip(host.theme) - 0.5f);
    CHECK(corners->bounds.top >= cp->bounds.bottom);
    CHECK(screen.MaxScrollForTest() <= 0.0f);

    screen.ApplySettingChangeForTest("ui.accent", JsonValue::MakeStr("blue"));  // no note: no extra line
    cp = std::dynamic_pointer_cast<ColorPickerControl>(screen.ControlForTest("ui.accent"));
    REQUIRE(cp);
    CHECK_FALSE(cp->ShowsNote(host.theme));
    CHECK(cp->HeightDip(host.theme) < host.theme.size.control() + 0.5f);
}

TEST_CASE("ui: a chosen custom accent reopens its editor, and a click outside keeps the colour") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    auto config = DefaultConfigJson();
    config.Set("ui.accent", JsonValue::MakeStr("#3366ff"));
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailAppearance);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    auto cp = std::dynamic_pointer_cast<ColorPickerControl>(screen.ControlForTest("ui.accent"));
    REQUIRE(cp);
    CHECK(cp->selected == static_cast<int>(cp->presets.size()));
    ColorEditorPopup* editor = OpenAccentEditorForTest(screen, host);
    CHECK(editor->Picked() == 0x3366ff);
    CHECK_FALSE(screen.StagedValueForTest("ui.accent"));  // already chosen: opening stages nothing

    for (wchar_t ch : std::wstring(L"#00aa55")) editor->OnChar(ch);
    editor->OnMouseDown(Point{editor->bounds.right + 50, editor->bounds.bottom + 50});
    CHECK(editor->Closed());
    CHECK(StagedAccent(screen) == "#00aa55");
}

TEST_CASE("ui: the colour editor blurs its shadow once per open and draws the picked and used colours") {
    HeadlessDraw h;
    REQUIRE(h.ok);
    ColorEditorPopup editor;
    editor.SetColor(0x1e3a8a);  // deep navy: on dark, the fill has to move lighter
    editor.Place(Rect{400, 100, 424, 124}, Rect{0, 0, 1000, 700}, h.theme, 1.0f);
    CHECK(editor.bounds.right == doctest::Approx(424));  // right edges aligned with the swatch
    CHECK(editor.bounds.top > 124);
    const int before = Popup::ShadowRendersForTest();
    h.Draw(editor);
    h.Draw(editor);
    CHECK(Popup::ShadowRendersForTest() == before + 1);
    // Bottom-right of the square is black (no brightness), top-left white (no saturation).
    const auto dark = h.Pixel(static_cast<UINT>(editor.bounds.right) - 24, static_cast<UINT>(editor.bounds.top) + 144);
    CHECK(dark.r + dark.g + dark.b < 0.1f);
}

TEST_CASE("ui: Match display names the rate it records at, and nothing before it is known") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    auto config = DefaultConfigJson();
    config.Set("capture.framerate", JsonValue::MakeNum(0));
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailReplay);
    screen.SetActiveSubTab(0);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    auto fps = std::dynamic_pointer_cast<SelectControl>(screen.ControlForTest("capture.framerate"));
    REQUIRE(fps);
    CHECK(fps->options[fps->selected] == L"Match display");
    auto video = ContainerTitled(screen, L"Video");
    REQUIRE(video);
    CHECK(RowTitled(*video, L"Framerate")->help.empty());  // unknown display rate: no "0 fps"

    screen.SeedDisplayFpsForSnapshot(144);
    screen.ApplySettingChangeForTest("capture.framerate", JsonValue::MakeNum(0));
    video = ContainerTitled(screen, L"Video");
    REQUIRE(video);
    CHECK(RowTitled(*video, L"Framerate")->help.find(L"Records 144 fps") == 0);
}

TEST_CASE("ui: rate control steps max bitrate under VBR, CQ under constant quality, neither under CBR") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailAdvanced);
    screen.SetActiveSubTab(0);  // Encoder
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    auto rc_row = [&] {
        auto card = ContainerTitled(screen, L"Encoding");
        return card ? RowTitled(*card, L"Rate control") : nullptr;
    };
    auto row = rc_row();
    REQUIRE(row);
    REQUIRE(row->controls.size() == 2);
    auto max = std::dynamic_pointer_cast<StepperControl>(screen.ControlForTest("encode.max_bitrate_kbps"));
    REQUIRE(max);
    CHECK(row->controls[0] == max);
    CHECK(max->min_label == L"Auto");
    CHECK(max->value == 0);
    max->focused = true;
    max->OnKeyDown(VK_RIGHT);  // Auto -> 1.25x the 40 Mbps default target, not 1 Mbps
    const JsonValue* staged = screen.StagedValueForTest("encode.max_bitrate_kbps");
    REQUIRE(staged);
    CHECK(staged->num == doctest::Approx(50000.0));

    screen.ApplySettingChangeForTest("encode.rate_control", JsonValue::MakeStr("cqp"));
    row = rc_row();
    REQUIRE(row);
    REQUIRE(row->controls.size() == 2);
    CHECK(row->controls[0] == screen.ControlForTest("encode.cq"));

    screen.ApplySettingChangeForTest("encode.rate_control", JsonValue::MakeStr("cbr"));
    row = rc_row();
    REQUIRE(row);
    CHECK(row->controls.size() == 1);
}

// The Recording GPU card: Auto plus one tile per GPU the engine reported; a click stages
// encode.adapter. Neither backend offers B-frames or lookahead: both break one-frame-in-one-out.
TEST_CASE("ui: the Recording GPU card stages encode.adapter; no B-frames or lookahead on either backend") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);
    screen.SeedRecordingGpusForSnapshot();  // RTX (recording, display) + 780M
    screen.SetActiveRail(kRailAdvanced);
    screen.SetActiveSubTab(0);  // Encoder
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    auto tiles = CardTiles(ContainerTitled(screen, L"Recording GPU"));
    REQUIRE(tiles.size() == 4);
    CHECK(tiles[0]->title == L"Auto");
    CHECK(tiles[0]->selected);
    CHECK(tiles[0]->note == L"Picks RTX 5060 Laptop GPU");
    CHECK(tiles[1]->title == L"RTX 5060 Laptop GPU");
    CHECK(tiles[1]->detail == L"NVENC · drives the display");
    CHECK(tiles[1]->note == L"Recording now");
    CHECK(tiles[1]->chips == std::vector<std::wstring>{L"H.264", L"AV1"});
    CHECK(tiles[2]->title == L"Radeon 780M");
    CHECK(tiles[2]->detail == L"AMF");
    CHECK(tiles[2]->note.empty());
    CHECK(tiles[3]->title == L"CPU");
    CHECK(tiles[3]->chips == std::vector<std::wstring>{L"H.264"});

    auto encoding_titles = [&] {
        auto card = ContainerTitled(screen, L"Encoding");
        return card ? RowTitles(*card) : std::vector<std::wstring>{};
    };
    const std::vector<std::wstring> expected{L"Rate control", L"Preset", L"Keyframes"};
    CHECK(encoding_titles() == expected);

    tiles[2]->on_change(true);
    const JsonValue* staged = screen.StagedValueForTest("encode.adapter");
    REQUIRE(staged);
    CHECK(staged->str == "amd");
    tiles = CardTiles(ContainerTitled(screen, L"Recording GPU"));
    REQUIRE(tiles.size() == 4);
    CHECK(tiles[2]->selected);
    CHECK_FALSE(tiles[0]->selected);
    CHECK(encoding_titles() == expected);
    auto preset = RowTitled(*ContainerTitled(screen, L"Encoding"), L"Preset");
    REQUIRE(preset);
    CHECK(preset->help.rfind(L"On AMD", 0) == 0);
}

// No GPU encoder would open, so Auto records on the CPU: the card says so, but the Auto and CPU
// tiles only state it; warning tone is for a cause (the AV1 row, a GPU's driver).
TEST_CASE("ui: a CPU fallback states itself on the Auto and CPU tiles without warning tone") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);
    screen.SeedRecordingGpusForSnapshot(/*cpu_fallback=*/true);
    screen.SetActiveRail(kRailAdvanced);
    screen.SetActiveSubTab(0);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    auto card = ContainerTitled(screen, L"Recording GPU");
    REQUIRE(card);
    CHECK(card->help.rfind(L"No GPU encoder would start", 0) == 0);
    auto tiles = CardTiles(card);
    REQUIRE(tiles.size() == 4);
    CHECK(tiles[0]->note == L"Fell back to the CPU");
    CHECK(tiles[0]->note_tone == SettingRow::Tone::Neutral);
    CHECK(tiles[1]->note.empty());
    CHECK(tiles[3]->note == L"Recording now");
    CHECK(tiles[3]->note_tone == SettingRow::Tone::Neutral);
    // AV1 is the default codec; the CPU records H.264, and a row says so.
    auto av1 = RowTitled(*card, L"AV1");
    REQUIRE(av1);
    CHECK(av1->help_tone == SettingRow::Tone::Warning);
}

// The NVIDIA driver predates the NVENC API: its tile is listed dimmed, says why, and the card
// tells the user to update.
TEST_CASE("ui: an NVIDIA driver too old dims its tile and names the cause") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);
    screen.SeedRecordingGpusForSnapshot(/*cpu_fallback=*/true, false, false,
                                        SettingsScreen::SnapshotNvidiaDriver::TooOld);
    screen.SetActiveRail(kRailAdvanced);
    screen.SetActiveSubTab(0);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    auto card = ContainerTitled(screen, L"Recording GPU");
    REQUIRE(card);
    CHECK(card->help.rfind(L"Your NVIDIA driver is too old", 0) == 0);
    auto tiles = CardTiles(card);
    REQUIRE(tiles.size() == 3);  // Auto, the RTX, the CPU: a desktop without another GPU
    CHECK(tiles[1]->dimmed);
    CHECK(tiles[1]->chips.empty());
    CHECK(tiles[1]->note == L"Driver too old");
    CHECK(tiles[1]->note_tone == SettingRow::Tone::Warning);
    CHECK(tiles[0]->note_tone == SettingRow::Tone::Neutral);
}

// An NVIDIA GPU without an encoder: the card names the GPU as the cause, not the driver.
TEST_CASE("ui: a GPU without an encoder says a driver update won't help") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);
    screen.SeedRecordingGpusForSnapshot(/*cpu_fallback=*/true, false, false,
                                        SettingsScreen::SnapshotNvidiaDriver::NoEncoder);
    screen.SetActiveRail(kRailAdvanced);
    screen.SetActiveSubTab(0);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    auto card = ContainerTitled(screen, L"Recording GPU");
    REQUIRE(card);
    CHECK(card->help.rfind(L"Your GPU has no video encoder", 0) == 0);
    auto tiles = CardTiles(card);
    REQUIRE(tiles.size() == 2);  // Auto and the CPU: the probe leaves the GPU out
    CHECK(tiles[0]->note == L"Fell back to the CPU");
    CHECK(tiles[1]->note == L"Recording now");
}

// A driver between NVENC API 11.1 and 13.0 records on the RTX through the 11.1 copy, H.264 only:
// the tile is a normal one without AV1, and the AV1 row names the driver instead of the GPU.
TEST_CASE("ui: a driver too old for AV1 says the driver, not the GPU, lacks it") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);
    screen.SeedRecordingGpusForSnapshot(false, false, false, SettingsScreen::SnapshotNvidiaDriver::NoAv1);
    screen.SetActiveRail(kRailAdvanced);
    screen.SetActiveSubTab(0);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    auto card = ContainerTitled(screen, L"Recording GPU");
    REQUIRE(card);
    auto tiles = CardTiles(card);
    REQUIRE(tiles.size() == 4);
    CHECK_FALSE(tiles[1]->dimmed);
    CHECK(tiles[1]->chips == std::vector<std::wstring>{L"H.264"});
    CHECK(tiles[1]->note == L"Recording now");
    auto av1 = RowTitled(*card, L"AV1");  // AV1 is the default codec
    REQUIRE(av1);
    CHECK(av1->help.rfind(L"Your NVIDIA driver is too old for AV1", 0) == 0);
    CHECK(av1->help_tone == SettingRow::Tone::Warning);
}

namespace {

// Shortcuts (and their troubleshooting), laid out, with the default config.
struct HotkeysPage {
    FakeScreenHost host;
    SettingsScreen screen{&host};
    HotkeysPage() {
        g_test_mods = 0;
        const auto specs = RealSpecs();
        const auto config = DefaultConfigJson();
        screen.InitSchema(specs, &config);
        screen.SetActiveRail(kRailShortcuts);
        screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    }
    ~HotkeysPage() { g_test_mods = 0; }
};

}  // namespace

TEST_CASE("ui: General page has one shortcut row per action and the method in its own card") {
    HotkeysPage p;
    for (const char* key : {"hotkeys.save_replay", "hotkeys.screenshot", "hotkeys.toggle_record", "hotkeys.overlay"}) {
        INFO(key);
        auto v = p.screen.ShortcutRowForTest(key);
        REQUIRE(v.row);
        REQUIRE(v.capture);
        CHECK_FALSE(v.capture->spec.empty());
        CHECK(v.capture->spec == v.default_spec);
        CHECK_FALSE(v.reset->visible);  // only off the default
    }
    // Bookmark has a row with no shortcut until one is set, as the buffer toggle.
    REQUIRE(p.screen.ShortcutRowForTest("hotkeys.bookmark").row);
    CHECK(p.screen.ShortcutRowForTest("hotkeys.bookmark").capture->spec.empty());
    CHECK(p.screen.ShortcutRowForTest("hotkeys.save_replay").row->help.rfind(L"Saves the last ", 0) == 0);
    // NVIDIA's defaults are ours too; no row says so.
    CHECK(p.screen.ShortcutRowForTest("hotkeys.overlay").row->tag.empty());
    CHECK(p.screen.ShortcutRowForTest("hotkeys.overlay").row->note.empty());
}

// Keys only, no modifiers: these use keys the rule accepts bare (F13-F24) and refuses bare (letters).
TEST_CASE("ui: recording a shortcut suspends the engine's hotkeys, refuses bad combos, commits a good one") {
    HotkeysPage p;
    auto row = p.screen.ShortcutRowForTest("hotkeys.save_replay").capture;
    REQUIRE(row);
    row->BeginRecording();
    CHECK(p.screen.IsRecordingShortcut());
    REQUIRE(p.host.hotkey_suspends.size() == 1);
    CHECK(p.host.hotkey_suspends.back() == true);

    // A bare letter would fire while typing.
    p.screen.OnShortcutKey('A', true);
    CHECK(p.screen.IsRecordingShortcut());
    CHECK_FALSE(row->Refusal().empty());
    // The row's help line says why.
    CHECK(p.screen.ShortcutRowForTest("hotkeys.save_replay").row->help == row->Refusal());
    CHECK(p.screen.StagedValueForTest("hotkeys.save_replay") == nullptr);

    // Modifier-only presses never commit.
    p.screen.OnShortcutKey(VK_SHIFT, true);
    CHECK(p.screen.IsRecordingShortcut());

    p.screen.OnShortcutKey(VK_F13, true);
    CHECK_FALSE(p.screen.IsRecordingShortcut());
    CHECK(p.host.hotkey_suspends.back() == false);
    const auto* staged = p.screen.StagedValueForTest("hotkeys.save_replay");
    REQUIRE(staged);
    CHECK(staged->str == "F13");

    // A held modifier is part of the combo.
    row->BeginRecording();
    g_test_mods = MOD_CONTROL | MOD_SHIFT;
    p.screen.OnShortcutKey(VK_SHIFT, true);
    CHECK(row->HeldModsForTest() == (MOD_CONTROL | MOD_SHIFT));  // the caps show them while held
    p.screen.OnShortcutKey(VK_F13, true);
    staged = p.screen.StagedValueForTest("hotkeys.save_replay");
    REQUIRE(staged);
    CHECK(staged->str == "Ctrl+Shift+F13");
}

TEST_CASE("ui: a shortcut another action already uses is refused against the staged values") {
    HotkeysPage p;
    p.screen.ApplySettingChangeForTest("hotkeys.screenshot", ombra::JsonValue::MakeStr("F14"));
    p.screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    auto row = p.screen.ShortcutRowForTest("hotkeys.save_replay").capture;
    REQUIRE(row);
    row->BeginRecording();
    p.screen.OnShortcutKey(VK_F14, true);
    CHECK(p.screen.IsRecordingShortcut());
    CHECK(row->Refusal().find(L"Screenshot") != std::wstring::npos);

    // Esc cancels without staging anything and hands the hotkeys back.
    p.screen.OnShortcutKey(VK_ESCAPE, true);
    CHECK_FALSE(p.screen.IsRecordingShortcut());
    CHECK(p.host.hotkey_suspends.back() == false);
    CHECK(p.screen.StagedValueForTest("hotkeys.save_replay") == nullptr);
}

TEST_CASE("ui: Backspace while recording takes any shortcut away") {
    HotkeysPage p;
    for (const char* key : {"hotkeys.save_replay", "hotkeys.overlay"}) {
        CAPTURE(key);
        auto row = p.screen.ShortcutRowForTest(key).capture;
        REQUIRE(row);
        REQUIRE_FALSE(row->spec.empty());
        row->BeginRecording();
        p.screen.OnShortcutKey(VK_BACK, true);
        CHECK_FALSE(p.screen.IsRecordingShortcut());
        CHECK(p.host.hotkey_suspends.back() == false);
        const auto* staged = p.screen.StagedValueForTest(key);
        REQUIRE(staged);
        CHECK(staged->str.empty());
        p.screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
        const auto v = p.screen.ShortcutRowForTest(key);
        CHECK(v.capture->spec.empty());
        CHECK(v.reset->visible);  // back to the default
    }
}

TEST_CASE("ui: reset to a default another action took records with the reason, in one click") {
    HotkeysPage p;
    p.screen.ApplySettingChangeForTest("hotkeys.save_replay", ombra::JsonValue::MakeStr("F13"));
    p.screen.ApplySettingChangeForTest("hotkeys.screenshot", ombra::JsonValue::MakeStr("Alt+F10"));
    p.screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    auto v = p.screen.ShortcutRowForTest("hotkeys.save_replay");
    REQUIRE(v.reset);
    REQUIRE(v.reset->visible);
    const Rect& r = v.reset->bounds;
    p.screen.OnMouseDown(Point{(r.left + r.right) * 0.5f, (r.top + r.bottom) * 0.5f});
    CHECK(p.screen.IsRecordingShortcut());
    CHECK(v.capture->Refusal().find(L"Screenshot") != std::wstring::npos);
    CHECK(v.row->help == v.capture->Refusal());
    CHECK(p.host.hotkey_suspends.back() == true);
}

TEST_CASE("ui: Backspace takes no shortcut away where the field can't be cleared") {
    KeyCaptureControl c;
    c.spec = L"Alt+F10";
    c.can_clear = false;
    c.validate = [](const std::wstring&) { return std::wstring(L"no"); };
    bool committed = false;
    c.on_commit = [&](const std::wstring&) { committed = true; };
    c.BeginRecording();
    c.OnCaptureKey(VK_BACK, true);
    CHECK_FALSE(committed);
    CHECK(c.Recording());
    c.OnCaptureKey(VK_ESCAPE, true);
    CHECK_FALSE(c.Recording());
}

TEST_CASE("ui: with every shortcut off, Settings doesn't claim they work and says how to open the overlay") {
    HotkeysPage p;
    const auto method_note = [&](const char* status) {
        p.screen.ApplyHotkeyStatusForTest(ombra::ParseJson(status));
        p.screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
        const auto card = ContainerTitled(p.screen, L"Troubleshooting");
        REQUIRE(card);
        return std::dynamic_pointer_cast<SettingRow>(card->rows.at(0))->note;
    };
    CHECK(method_note(R"({"hotkeys":{"policy":"auto","bindings":[
        {"key":"hotkeys.overlay","spec":"Alt+Z","backend":"poll","ok":true}]}})") == L"All shortcuts working, via polling.");
    CHECK(method_note(R"({"hotkeys":{"policy":"auto","bindings":[]}})").empty());

    CHECK(p.screen.ShortcutRowForTest("hotkeys.overlay").row->help == L"Opens and closes this overlay");
    p.screen.ApplySettingChangeForTest("hotkeys.overlay", ombra::JsonValue::MakeStr(""));
    p.screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    CHECK(p.screen.ShortcutRowForTest("hotkeys.overlay").row->help == L"Without a shortcut, open it from the tray icon");
}

TEST_CASE("ui: Buffer on/off has no shortcut by default; one set is taken away by the row's reset") {
    HotkeysPage p;
    auto v = p.screen.ShortcutRowForTest("hotkeys.toggle_buffer");
    REQUIRE(v.capture);
    CHECK(v.capture->spec.empty());  // drawn "Not set"
    CHECK_FALSE(v.reset->visible);
    p.screen.ApplySettingChangeForTest("hotkeys.toggle_buffer", ombra::JsonValue::MakeStr("F15"));
    p.screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    v = p.screen.ShortcutRowForTest("hotkeys.toggle_buffer");
    REQUIRE(v.reset);
    REQUIRE(v.reset->visible);
    CHECK(v.reset->tooltip == L"Remove this shortcut");
    const Rect& r = v.reset->bounds;
    p.screen.OnMouseDown(Point{(r.left + r.right) * 0.5f, (r.top + r.bottom) * 0.5f});
    CHECK_FALSE(p.screen.IsRecordingShortcut());
    // Back to the saved value (none), so nothing is left staged.
    const auto* staged = p.screen.StagedValueForTest("hotkeys.toggle_buffer");
    CHECK((!staged || staged->str.empty()));
    p.screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    CHECK(p.screen.ShortcutRowForTest("hotkeys.toggle_buffer").capture->spec.empty());
}

TEST_CASE("ui: a click outside a recording row (the Save bar) stops recording and resumes hotkeys") {
    HotkeysPage p;
    p.screen.ApplySettingChangeForTest("hotkeys.backend", ombra::JsonValue::MakeStr("poll"));
    p.screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    auto row = p.screen.ShortcutRowForTest("hotkeys.save_replay").capture;
    REQUIRE(row);
    row->BeginRecording();
    REQUIRE(p.screen.IsRecordingShortcut());
    // Bottom-right corner of the page: the Save/Discard bar, never a shortcut row.
    p.screen.OnMouseDown(Point{1270.0f, 790.0f});
    CHECK_FALSE(row->Recording());
    CHECK_FALSE(p.screen.IsRecordingShortcut());
    CHECK(p.host.hotkey_suspends.back() == false);
}

TEST_CASE("ui: leaving the General page mid-recording resumes the engine's hotkeys") {
    HotkeysPage p;
    auto row = p.screen.ShortcutRowForTest("hotkeys.overlay").capture;
    REQUIRE(row);
    row->BeginRecording();
    REQUIRE(p.host.hotkey_suspends.back() == true);
    p.screen.SetActiveRail(kRailAppearance);
    p.screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    CHECK_FALSE(p.screen.IsRecordingShortcut());
    CHECK(p.host.hotkey_suspends.back() == false);
}


TEST_CASE("ui: modal confirm and cancel buttons are hit-testable after Draw; one-button has no cancel") {
    HeadlessDraw h;
    REQUIRE(h.ok);
    for (const bool one_button : {false, true}) {
        ModalDialog m;
        m.title = L"T";
        m.message = L"Message";
        if (one_button) m.cancel_text.clear();
        m.bounds = Rect{0, 0, 1000, 700};
        h.Draw(m);
        bool saw_confirm = false, saw_cancel = false;
        float confirm_x = 0.0f, cancel_x = 0.0f;
        for (float y = 250.0f; y < 450.0f; y += 4.0f) {
            for (float x = 300.0f; x < 700.0f; x += 4.0f) {
                m.visible = true;
                m.last_result = ModalDialog::Result::None;
                const auto pt = Point{x, y};
                m.OnMouseMove(pt);
                m.OnMouseDown(pt);
                if (m.last_result == ModalDialog::Result::Confirm && !saw_confirm) { saw_confirm = true; confirm_x = x; }
                if (m.last_result == ModalDialog::Result::Cancel && !saw_cancel) { saw_cancel = true; cancel_x = x; }
            }
        }
        CHECK(saw_confirm);
        CHECK(saw_cancel == !one_button);
        if (!one_button) CHECK(cancel_x < confirm_x);  // cancel sits left of confirm
    }
}

// The card sizes to its text: a fixed 400x200 card gave the message 86 dip, which an Auto-Tune
// result (several paragraphs) overflowed into the buttons.
TEST_CASE("ui: a long modal message stays inside the card, above the buttons, at 100% and 150%") {
    HeadlessDraw h(1600, 1000);
    REQUIRE(h.ok);
    DrawProbe probe;
    g_draw_probe = &probe;
    for (const float s : {1.0f, 1.5f}) {
        CAPTURE(s);
        h.theme.SetFontScale(s);
        ModalDialog m;
        m.title = L"Auto-Tune Complete";
        m.message = L"Measured end-to-end latency p99 14.2 ms.\n\nThe encoder kept up at every preset tried, but "
                    L"the quality preset was limited by GPU load from another application during the run. "
                    L"Close other GPU-heavy programs and run Auto-Tune again for a result that reflects how "
                    L"your games will actually record.\n\nApply encoder preset p5?";
        m.bounds = Rect{0, 0, 1600, 1000};
        probe.Clear();
        h.dc->BeginDraw();
        Canvas canvas = h.Frame();
        m.Draw(canvas, h.theme, s);
        REQUIRE(SUCCEEDED(h.dc->EndDraw()));
        const DrawnText* msg = nullptr;
        const DrawnText* confirm = nullptr;
        for (const auto& t : probe.texts) {
            if (t.text == m.message) msg = &t;
            if (t.text == m.confirm_text) confirm = &t;
        }
        REQUIRE(msg);
        REQUIRE(confirm);
        CHECK(msg->lines >= 8);  // well past the old fixed 86-dip slot
        CHECK_FALSE(msg->overflow_y);
        CHECK_FALSE(msg->overflow_x);
        CHECK(msg->rect.bottom <= confirm->rect.top);
    }
    g_draw_probe = nullptr;
}

// One home per recording setting.
TEST_CASE("ui: the quality preset lives only on Replay & Quality; Auto-Tune rides on the Preset row") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);
    screen.SetActiveRail(kRailShortcuts);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    CHECK_FALSE(screen.ControlForTest("encode.quality_preset"));
    CHECK_FALSE(screen.ControlForTest("engine.autotune"));

    screen.SetActiveRail(kRailAdvanced);
    screen.SetActiveSubTab(0);  // Encoder
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    auto encoding = ContainerTitled(screen, L"Encoding");
    REQUIRE(encoding);
    auto preset = RowTitled(*encoding, L"Preset");
    REQUIRE(preset);
    REQUIRE_FALSE(preset->controls.empty());
    auto button = std::dynamic_pointer_cast<ButtonControl>(preset->controls[0]);
    REQUIRE(button);
    CHECK(button == screen.ControlForTest("engine.autotune"));
    button->on_click();
    CHECK(host.modal_count == 1);  // a confirm first: the run closes this panel
}

TEST_CASE("ui: header pills fit what they can and count the rest") {
    HeadlessDraw h;
    REQUIRE(h.ok);
    RecordingPillsControl pills;
    std::vector<RecordingPillsControl::Entry> entries;
    for (int i = 0; i < 4; ++i)
        entries.push_back({static_cast<uint64_t>(i + 1), L"App " + std::to_wstring(i), i == 1 ? L"" : L"C:\\a\\app.exe", L"1:00"});
    RecordingPillsControl::Entry stopped{};
    pills.on_stop = [&](const RecordingPillsControl::Entry& e) { stopped = e; };
    pills.SetEntries(entries);
    pills.Place(0, 2000, 50, h.theme, 1.0f);
    CHECK(pills.HitTest(Point{5, 50}));
    // A narrow header: the first pill and "+3".
    pills.Place(0, 260, 50, h.theme, 1.0f);
    CHECK(pills.bounds.right <= 260);
    std::wstring tip;
    Point at{};
    pills.OnMouseMove(Point{pills.bounds.right + 10, 50});  // on "+3"
    REQUIRE(pills.QueryTooltip(&tip, &at));
    CHECK(tip.find(L"App 3") != std::wstring::npos);
    CHECK(tip.find(L"App 0") == std::wstring::npos);
    CHECK(at.y > 50);  // below: the header has no room above

    // A pill's Stop (its rightmost button; `bounds` ends a gap past the pill) reports that entry.
    pills.SetEntries({entries[0]});
    pills.Place(0, 2000, 50, h.theme, 1.0f);
    const Point stop{pills.bounds.right - 24, 50};
    CHECK(pills.CursorAt(stop) == CursorKind::Hand);
    REQUIRE(pills.OnMouseDown(stop));
    pills.OnMouseUp(stop);
    CHECK(stopped.id == 1);
}

TEST_CASE("ui: fonts follow the monitor's DPI, and MeasureText reports layout pixels") {
    // Layout is in physical pixels (geometry * dpi_scale on a 96-DPI context). Fonts used to stay at
    // their 100% size, so at 150% the text shrank inside controls that had grown.
    HeadlessDraw h;
    REQUIRE(h.ok);
    const std::wstring text = L"Replay buffer length";
    const Size at100 = h.theme.MeasureText(h.theme.Font(TypeRole::Label), text);
    REQUIRE(at100.width > 0.0f);

    h.theme.SetFontScale(1.5f);
    const Size at150 = h.theme.MeasureText(h.theme.Font(TypeRole::Label), text);
    CHECK(at150.width == doctest::Approx(at100.width * 1.5f).epsilon(0.08));
    CHECK(at150.height == doctest::Approx(at100.height * 1.5f).epsilon(0.08));
    CHECK(h.theme.Font(TypeRole::Caption)->format->GetFontSize() == doctest::Approx(SpecFor(TypeRole::Caption).size * 1.5f));

    h.theme.SetFontScale(1.0f);
    CHECK(h.theme.MeasureText(h.theme.Font(TypeRole::Label), text).width == doctest::Approx(at100.width));
}


// --- Games page ----------------------------------------------------------------------------------


namespace {

JsonValue GamesReply() {
    JsonValue resp = JsonValue::MakeObject();
    resp.Set("ok", JsonValue::MakeBool(true));
    JsonValue games = JsonValue::MakeArray();
    auto add = [&](const char* name, const char* path, bool game, bool detected) {
        JsonValue g = JsonValue::MakeObject();
        g.Set("name", JsonValue::MakeStr(name));
        g.Set("path", JsonValue::MakeStr(path));
        g.Set("source", JsonValue::MakeStr(detected ? "steam" : "user"));
        g.Set("game", JsonValue::MakeBool(game));  // decisions applied: the page must not trust this
        g.Set("detected", JsonValue::MakeBool(detected));
        games.arr.push_back(std::move(g));
    };
    add("Apex Legends", "E:\\Games\\Steam\\steamapps\\common\\Apex Legends", true, true);
    add("SteamVR", "E:\\Games\\Steam\\steamapps\\common\\SteamVR", false, true);
    add("Discord", "C:\\Users\\Me\\AppData\\Local\\Discord", false, false);
    resp.Set("games", std::move(games));
    JsonValue seen = JsonValue::MakeArray();
    JsonValue a = JsonValue::MakeObject();
    a.Set("name", JsonValue::MakeStr("renderer.exe"));
    a.Set("path", JsonValue::MakeStr("C:\\Tools\\renderer.exe"));
    seen.arr.push_back(std::move(a));
    resp.Set("seen", std::move(seen));
    return resp;
}

// The committed games.list behind GamesReply(): SteamVR marked not a game, Discord added by hand,
// and one bare exe name carried over from the old exclusions list.
JsonValue GamesDecisions() {
    std::vector<ombra::GameEntry> d(3);
    d[0].name = L"SteamVR";
    d[0].path = L"E:\\Games\\Steam\\steamapps\\common\\SteamVR";
    d[0].source = ombra::GameSource::Steam;
    d[0].is_game = false;
    d[1].name = L"Discord";
    d[1].path = L"C:\\Users\\Me\\AppData\\Local\\Discord";
    d[1].is_game = false;
    d[2].name = L"obs64.exe";
    d[2].path = L"obs64.exe";
    d[2].is_game = false;
    return ombra::SerializeGamesList(d);
}

const GameRow* FindGameRow(const std::vector<GameRow>& list, const wchar_t* name) {
    for (const auto& r : list)
        if (r.name == name) return &r;
    return nullptr;
}

const ombra::GameEntry* FindDecision(const std::vector<ombra::GameEntry>& d, const std::wstring& path) {
    for (const auto& e : d)
        if (ombra::GameKey(e.path) == ombra::GameKey(path)) return &e;
    return nullptr;
}

struct GamesPage {
    FakeScreenHost host;
    SettingsScreen screen{&host};
    GamesPage() {
        JsonValue config = DefaultConfigJson();
        config.Set("games.list", GamesDecisions());
        screen.InitSchema(RealSpecs(), &config);
        const JsonValue reply = GamesReply();
        screen.ApplyGamesReply(&reply);
        screen.SetActiveRail(kRailGames);
        screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    }
    const std::vector<GameRow>& List() {
        REQUIRE(screen.GamesListForTest());
        return screen.GameRowsForTest();
    }
};

}  // namespace

TEST_CASE("ui: Games lists detected games, your decisions and undecided apps, games first") {
    GamesPage p;
    const auto& list = p.List();
    // The undecided app leads, then games, then not-games.
    REQUIRE(list.size() == 5);
    CHECK(list[0].decide);
    CHECK(list[0].name == L"renderer.exe");
    CHECK(list[1].name == L"Apex Legends");
    CHECK(list[1].is_game);
    CHECK_FALSE(list[1].removable);  // detected: it would come back on the next scan
    const GameRow* vr = FindGameRow(list, L"SteamVR");
    REQUIRE(vr);
    CHECK_FALSE(vr->is_game);
    const GameRow* discord = FindGameRow(list, L"Discord");
    REQUIRE(discord);
    CHECK(discord->removable);
    CHECK(discord->source == L"Added by you");
    // A migrated bare name still shows, and says it matches that name anywhere.
    const GameRow* bare = FindGameRow(list, L"obs64.exe");
    REQUIRE(bare);
    CHECK_FALSE(bare->warning.empty());
}

// Only the list scrolls. The card's title and the page stay put.
TEST_CASE("ui: the wheel over the Games list scrolls its rows, not the page") {
    GamesPage p;
    p.screen.Layout(Rect{0, 0, 1280, 340}, 1.0f);  // short enough that five rows don't fit
    auto list = p.screen.GamesListForTest();
    REQUIRE(list);
    REQUIRE(list->rows.size() == 5);
    const float view_h = list->bounds.bottom - list->bounds.top;
    CHECK(view_h < list->ContentHeight());
    CHECK(p.screen.ScrollYForTest() == 0.0f);
    const float first_top = list->rows[0]->bounds.top;

    const Point over{(list->bounds.left + list->bounds.right) / 2, list->bounds.top + 10};
    p.screen.OnMouseMove(over);
    p.screen.OnMouseWheel(-1.0f);
    CHECK(list->scroll_y > 0.0f);
    CHECK(list->rows[0]->bounds.top == doctest::Approx(first_top - list->scroll_y));
    CHECK(p.screen.ScrollYForTest() == 0.0f);

    // The offset survives the rebuild a switch causes.
    const float kept = list->scroll_y;
    auto toggle = p.List()[1].on_toggle;
    toggle(false);
    p.screen.Layout(Rect{0, 0, 1280, 420}, 1.0f);
    list = p.screen.GamesListForTest();
    REQUIRE(list);
    CHECK(list->scroll_y == doctest::Approx(kept));
}

TEST_CASE("ui: switching a detected game off stages a decision; back on unstages it") {
    GamesPage p;
    const GameRow* apex = FindGameRow(p.List(), L"Apex Legends");
    REQUIRE(apex);
    auto off = apex->on_toggle;
    off(false);
    auto staged = p.screen.StagedGameDecisions();
    const auto* d = FindDecision(staged, L"E:\\Games\\Steam\\steamapps\\common\\Apex Legends");
    REQUIRE(d);
    CHECK_FALSE(d->is_game);
    CHECK(p.screen.HasPendingChangesForTest());
    // The row stays where it was (ordered by the saved answer) and shows the staged one.
    const auto& list = p.List();
    CHECK(list[1].name == L"Apex Legends");
    CHECK_FALSE(list[1].is_game);

    auto on = list[1].on_toggle;
    on(true);
    // A detected game switched back on needs no decision, and nothing is left to save.
    CHECK(FindDecision(p.screen.StagedGameDecisions(), L"E:\\Games\\Steam\\steamapps\\common\\Apex Legends") == nullptr);
    CHECK_FALSE(p.screen.HasPendingChangesForTest());
}

TEST_CASE("ui: switching a detected not-game back on drops its decision") {
    GamesPage p;
    const GameRow* vr = FindGameRow(p.List(), L"SteamVR");
    REQUIRE(vr);
    auto on = vr->on_toggle;
    on(true);
    CHECK(FindDecision(p.screen.StagedGameDecisions(), L"E:\\Games\\Steam\\steamapps\\common\\SteamVR") == nullptr);
    CHECK(p.screen.HasPendingChangesForTest());
}

TEST_CASE("ui: × removes an entry you added; a user entry switched on keeps its decision") {
    GamesPage p;
    const GameRow* discord = FindGameRow(p.List(), L"Discord");
    REQUIRE(discord);
    auto on = discord->on_toggle;
    on(true);
    const auto decisions = p.screen.StagedGameDecisions();
    const auto* d = FindDecision(decisions, L"C:\\Users\\Me\\AppData\\Local\\Discord");
    REQUIRE(d);
    CHECK(d->is_game);

    discord = FindGameRow(p.List(), L"Discord");
    REQUIRE(discord);
    auto remove = discord->on_remove;
    remove();
    CHECK(FindDecision(p.screen.StagedGameDecisions(), L"C:\\Users\\Me\\AppData\\Local\\Discord") == nullptr);
    CHECK(FindGameRow(p.List(), L"Discord") == nullptr);
}

TEST_CASE("ui: answering a looked-like-a-game app stores its exe path and takes it off the list") {
    GamesPage p;
    auto decide = p.List()[0].on_decide;
    REQUIRE(decide);
    decide(false);
    const auto decisions = p.screen.StagedGameDecisions();
    const auto* d = FindDecision(decisions, L"C:\\Tools\\renderer.exe");
    REQUIRE(d);
    CHECK_FALSE(d->is_game);
    CHECK(d->source == ombra::GameSource::User);
    for (const auto& r : p.List()) CHECK_FALSE(r.decide);
}

namespace {
class AddGameHost : public FakeScreenHost {
public:
    std::vector<std::wstring> options;
    std::function<void(int)> pick;
    std::vector<WindowEntry> windows;
    void RequestWindowListAsync(std::function<void(std::vector<WindowEntry>)> on_result) override {
        if (on_result) on_result(windows);
    }
    void ShowDropdown(const Rect&, const std::vector<std::wstring>& opts, int,
                      std::function<void(int)> on_select, std::function<void()>) override {
        options = opts;
        pick = std::move(on_select);
    }
};

WindowEntry Win(const wchar_t* title, const char* process, uint64_t hwnd, const wchar_t* path) {
    WindowEntry w{title, process, hwnd};
    w.image_path = path;
    return w;
}
}  // namespace

TEST_CASE("ui: Add a game offers each running program by its own full path") {
    AddGameHost host;
    // Two javaw.exe: a launcher's own Java runtime and an IDE on the system JDK. The process list
    // is one entry per exe name, so it could only ever offer one of them.
    host.windows = {
        Win(L"Minecraft 1.21", "javaw.exe", 1, L"C:\\Users\\Me\\AppData\\Roaming\\PrismLauncher\\java\\bin\\javaw.exe"),
        Win(L"Minecraft 1.21 - second window", "javaw.exe", 2,
            L"C:\\Users\\Me\\AppData\\Roaming\\PrismLauncher\\java\\bin\\javaw.exe"),
        Win(L"IntelliJ Launcher", "javaw.exe", 3, L"C:\\Program Files\\Java\\jdk-21\\bin\\javaw.exe"),
        Win(L"Apex Legends", "r5apex.exe", 4, L"E:\\Games\\Steam\\steamapps\\common\\Apex Legends\\r5apex.exe"),
        Win(L"No path", "nopath.exe", 5, L""),
    };
    SettingsScreen screen(&host);
    JsonValue config = DefaultConfigJson();
    config.Set("games.list", GamesDecisions());
    screen.InitSchema(RealSpecs(), &config);
    const JsonValue reply = GamesReply();
    screen.ApplyGamesReply(&reply);
    screen.SetActiveRail(kRailGames);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    screen.OpenAddGamePickerForTest();
    // Browse, then one entry per javaw.exe path (the second window is the same program).
    // Apex is already a game; a window with no path has nothing safe to store.
    REQUIRE(host.options.size() == 3);
    REQUIRE(host.pick);
    int prism = -1, jdk = -1;
    for (int i = 1; i < static_cast<int>(host.options.size()); ++i) {
        if (host.options[i].find(L"PrismLauncher") != std::wstring::npos) prism = i;
        if (host.options[i].find(L"jdk-21") != std::wstring::npos) jdk = i;
    }
    REQUIRE(prism > 0);
    REQUIRE(jdk > 0);

    auto pick = host.pick;
    pick(prism);
    auto decisions = screen.StagedGameDecisions();
    const auto* d = FindDecision(decisions, L"C:\\Users\\Me\\AppData\\Roaming\\PrismLauncher\\java\\bin\\javaw.exe");
    REQUIRE(d);
    CHECK(d->is_game);
    // A launcher's own runtime is fine: no warning on that row.
    auto list = screen.GamesListForTest();
    REQUIRE(list);
    const GameRow* mc = FindGameRow(screen.GameRowsForTest(), d->name.c_str());
    REQUIRE(mc);
    CHECK(mc->warning.empty());

    // The system JDK's javaw.exe would make every Java program a game: that row says so.
    screen.OpenAddGamePickerForTest();
    int jdk2 = -1;
    for (int i = 1; i < static_cast<int>(host.options.size()); ++i)  // no longer a same-name twin: no path
        if (host.options[i].find(L"IntelliJ Launcher") != std::wstring::npos) jdk2 = i;
    REQUIRE(jdk2 > 0);
    pick = host.pick;
    pick(jdk2);
    decisions = screen.StagedGameDecisions();
    const auto* shared = FindDecision(decisions, L"C:\\Program Files\\Java\\jdk-21\\bin\\javaw.exe");
    REQUIRE(shared);
    list = screen.GamesListForTest();
    REQUIRE(list);
    const GameRow* ide = FindGameRow(screen.GameRowsForTest(), shared->name.c_str());
    REQUIRE(ide);
    CHECK_FALSE(ide->warning.empty());
}

TEST_CASE("ui: an app icon loads from an exe, a missing file gives none, a big image is scaled to fit") {
    ombra::ComInit com;
    wchar_t win[MAX_PATH]{};
    REQUIRE(GetWindowsDirectoryW(win, MAX_PATH) > 0);
    const FileIcon exe = LoadFileIcon(std::wstring(win) + L"\\explorer.exe", 28);
    REQUIRE(exe.image);
    CHECK(exe.image->size().width == 28);
    CHECK(exe.image->size().height == 28);
    // An icon has transparent corners and opaque pixels: not an all-black or all-clear square.
    HeadlessDraw h(28, 28);
    REQUIRE(h.ok);
    struct Plain {
        Image& image;
        void Draw(Canvas& canvas, const Theme&, float) { canvas.Draw(image, {0, 0, 28, 28}); }
    } plain{*exe.image};
    h.Draw(plain);
    bool clear = false, opaque = false;
    for (UINT y = 0; y < 28; ++y)
        for (UINT x = 0; x < 28; ++x) {
            clear = clear || h.Pixel(x, y).a == 0;
            opaque = opaque || h.Pixel(x, y).a == 1;
        }
    CHECK(clear);
    CHECK(opaque);
    CHECK(LoadFileIcon(std::wstring(win) + L"\\no-such-program.exe", 28).image == nullptr);
    CHECK(LoadFileIcon(L"", 28).image == nullptr);
    // Any image WIC reads works too (Steam's cached icons are .jpg); one bigger than asked is
    // scaled down to fit, keeping its shape.
    const std::wstring wallpaper = std::wstring(win) + L"\\Web\\Wallpaper\\Windows\\img0.jpg";
    if (GetFileAttributesW(wallpaper.c_str()) != INVALID_FILE_ATTRIBUTES) {
        const FileIcon jpg = LoadFileIcon(wallpaper, 28);
        REQUIRE(jpg.image);
        CHECK((std::max)(jpg.image->size().width, jpg.image->size().height) == 28);
    }
}

TEST_CASE("ui: Games rows draw the scan's icon or the exe's own; a file without one is asked for once") {
    ombra::ComInit com;
    wchar_t win[MAX_PATH]{};
    REQUIRE(GetWindowsDirectoryW(win, MAX_PATH) > 0);
    const std::wstring explorer = std::wstring(win) + L"\\explorer.exe";

    FakeScreenHost host;
    SettingsScreen screen(&host);
    JsonValue config = DefaultConfigJson();
    config.Set("games.list", GamesDecisions());
    screen.InitSchema(RealSpecs(), &config);
    JsonValue reply = GamesReply();
    const_cast<JsonValue*>(reply.Find("games"))->arr[0].Set("icon", JsonValue::MakeStr(ombra::NarrowUtf8(explorer)));  // Apex
    screen.ApplyGamesReply(&reply);
    screen.SetActiveRail(kRailGames);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    // One request for the page: Apex's scanned icon and the undecided app's own exe. A folder
    // entry has nothing to ask for, and neither has a bare migrated name (not a full path).
    REQUIRE(host.file_icon_requests.size() == 1);
    const auto& asked = host.file_icon_requests[0];
    CHECK(asked.size() == 2);
    CHECK(std::find(asked.begin(), asked.end(), explorer) != asked.end());
    CHECK(std::find(asked.begin(), asked.end(), L"C:\\Tools\\renderer.exe") != asked.end());

    REQUIRE(host.pending_file_icons.size() == 1);
    host.pending_file_icons[0]();
    host.pending_file_icons.clear();
    auto list = screen.GamesListForTest();
    REQUIRE(list);
    const GameRow* apex = FindGameRow(screen.GameRowsForTest(), L"Apex Legends");
    REQUIRE(apex);
    REQUIRE(apex->icon);
    REQUIRE(apex->icon->image);
    CHECK(apex->icon->image->size().width == 28);
    const GameRow* renderer = FindGameRow(screen.GameRowsForTest(), L"renderer.exe");
    REQUIRE(renderer);
    CHECK((!renderer->icon || !renderer->icon->image));  // the file isn't there: controller
    const GameRow* discord = FindGameRow(screen.GameRowsForTest(), L"Discord");
    REQUIRE(discord);
    CHECK_FALSE(discord->icon);

    // More rebuilds (a toggle, a scroll) don't ask again, for the failure either.
    screen.ScrollGamesListForTest(0.0f);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    CHECK(host.file_icon_requests.size() == 1);
}

TEST_CASE("ui: Games icons the page needed while a fetch was out are asked for once it answers") {
    ombra::ComInit com;
    wchar_t win[MAX_PATH]{};
    REQUIRE(GetWindowsDirectoryW(win, MAX_PATH) > 0);
    const std::wstring explorer = std::wstring(win) + L"\\explorer.exe";

    // Only a hand-added exe that isn't there: the first fetch loads nothing.
    std::vector<ombra::GameEntry> d(1);
    d[0].name = L"Gone";
    d[0].path = L"C:\\Nowhere\\gone.exe";
    FakeScreenHost host;
    SettingsScreen screen(&host);
    JsonValue config = DefaultConfigJson();
    config.Set("games.list", ombra::SerializeGamesList(d));
    screen.InitSchema(RealSpecs(), &config);
    screen.SetActiveRail(kRailGames);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    REQUIRE(host.file_icon_requests.size() == 1);

    // The scan's reply lands while that fetch is still out.
    JsonValue reply = GamesReply();
    const_cast<JsonValue*>(reply.Find("games"))->arr[0].Set("icon", JsonValue::MakeStr(ombra::NarrowUtf8(explorer)));
    screen.ApplyGamesReply(&reply);
    screen.ScrollGamesListForTest(0.0f);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    CHECK(host.file_icon_requests.size() == 1);  // one at a time

    auto flush = host.pending_file_icons[0];
    host.pending_file_icons.clear();
    flush();  // nothing loaded, but rows were skipped: the page rebuilds and asks for them
    REQUIRE(host.file_icon_requests.size() == 2);
    const auto& asked = host.file_icon_requests[1];
    CHECK(std::find(asked.begin(), asked.end(), explorer) != asked.end());
    CHECK(std::find(asked.begin(), asked.end(), L"C:\\Nowhere\\gone.exe") == asked.end());  // cached failure
}

TEST_CASE("ui: the Games page opens with its list and has no group on Capture") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    const auto config = DefaultConfigJson();
    screen.InitSchema(RealSpecs(), &config);
    screen.SetActiveRail(kRailCapture);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    CHECK(screen.RowCountForGroup(L"Games") == 0);
    screen.SetActiveRail(kRailGames);
    REQUIRE(screen.GamesListForTest());
}


// --- Settings, drawn and clicked as a whole ------------------------------------------------------
// The screen-level tests above call the staging functions directly. These go through the path a
// real click takes: Layout, Draw (where the rail, sub-tabs, segmented controls and toggles cache
// their hit rects) and SettingsScreen::OnMouseDown/Up at a point inside what was drawn. A widget
// that lays out but never draws, or draws somewhere its hit test doesn't look, fails here.

namespace {
constexpr float kViewW = 1280.0f, kViewH = 800.0f;

struct DrawnSettings {
    HeadlessDraw   h{static_cast<UINT>(kViewW), static_cast<UINT>(kViewH)};
    FakeScreenHost host;
    SettingsScreen screen{&host};
    std::vector<FieldSpec> specs = RealSpecs();

    DrawnSettings() {
        const auto config = DefaultConfigJson();
        screen.InitSchema(specs, &config);
    }
    void Frame() {
        screen.Layout(Rect{0, 0, kViewW, kViewH}, 1.0f);
        h.Draw(screen);
    }
    void Click(Point pt) {
        screen.OnMouseDown(pt);
        screen.OnMouseUp(pt);
        Frame();
    }
    static Point Center(const Rect& r) { return Point{(r.left + r.right) * 0.5f, (r.top + r.bottom) * 0.5f}; }
    // Where `r` (content space, as row bounds are kept) is on screen at the current scroll.
    Rect OnScreen(const Rect& r) const {
        const float y = screen.ScrollYForTest();
        return Rect{r.left, r.top - y, r.right, r.bottom - y};
    }
    // Scrolls until `key`'s control is fully inside the card above the Save bar; false if it can't be.
    bool BringIntoView(const std::string& key) {
        for (int attempt = 0; attempt < 3; ++attempt) {
            auto control = screen.ControlForTest(key);
            if (!control || !control->visible || control->bounds.right <= control->bounds.left) return false;
            const Rect c    = OnScreen(control->bounds);
            const Rect view = screen.ViewBoundsForTest();
            if (c.top >= view.top && c.bottom <= view.bottom) return true;
            screen.ScrollForTest((std::max)(0.0f, screen.ScrollYForTest() + c.top - (view.top + 60.0f)));
            Frame();
        }
        return false;
    }
};

// Every (rail, sub-tab) page the Settings panel has, by index.
std::vector<std::pair<int, int>> AllPages(SettingsScreen& screen) {
    std::vector<std::pair<int, int>> pages;
    for (int rail = 0; rail < kRailCount; ++rail) {
        screen.SetActiveRail(rail);
        screen.Layout(Rect{0, 0, kViewW, kViewH}, 1.0f);
        const TabBar* bar = screen.SubTabBarForTest();
        const int tabs = bar ? static_cast<int>(bar->tabs.size()) : 1;
        for (int t = 0; t < (std::max)(tabs, 1); ++t) pages.emplace_back(rail, t);
    }
    return pages;
}
}  // namespace

TEST_CASE("ui: Settings routes a real click to every rail tile and every sub-tab after Draw") {
    DrawnSettings d;
    REQUIRE(d.h.ok);
    d.Frame();
    REQUIRE(d.screen.RailForTest().items.size() == kRailCount);
    for (int i = kRailCount - 1; i >= 0; --i) {
        CAPTURE(i);
        d.Click(DrawnSettings::Center(d.screen.RailForTest().ItemRect(i)));
        CHECK(d.screen.RailForTest().selected == i);
        CHECK_FALSE(d.screen.PageChildrenForTest().empty());

        // Each sub-tab, by sweeping across the strip the way a pointer would.
        const TabBar* bar = d.screen.SubTabBarForTest();
        if (!bar) continue;
        const int tabs = static_cast<int>(bar->tabs.size());
        std::set<int> reached{bar->selected};
        const float y = (bar->bounds.top + bar->bounds.bottom) * 0.5f;
        for (float x = bar->bounds.left + 2.0f; x < bar->bounds.right; x += 8.0f) {
            d.Click(Point{x, y});
            bar = d.screen.SubTabBarForTest();
            REQUIRE(bar);
            reached.insert(bar->selected);
        }
        CHECK(static_cast<int>(reached.size()) == tabs);
        CHECK(d.screen.RailForTest().selected == i);  // a sub-tab click never changes the page
    }
}

TEST_CASE("ui: every on/off row on every page flips under a real click, and the Save bar saves them") {
    DrawnSettings d;
    REQUIRE(d.h.ok);
    size_t flipped = 0;
    std::set<std::string> tried;
    for (const auto& [rail, tab] : AllPages(d.screen)) {
        d.screen.SetActiveRail(rail);
        d.screen.SetActiveSubTab(tab);
        d.screen.ScrollForTest(0);
        d.Frame();
        for (const FieldSpec& spec : d.specs) {
            if (spec.kind != FieldKind::Bool || tried.count(spec.key)) continue;
            if (!d.BringIntoView(spec.key)) continue;
            tried.insert(spec.key);
            CAPTURE(spec.key);
            const auto* before_v = d.screen.StagedValueForTest(spec.key);
            const auto* committed = d.screen.CurrentConfigValueForTest(spec.key);
            const bool before = before_v ? before_v->b : (committed && committed->b);
            d.Click(DrawnSettings::Center(d.OnScreen(d.screen.ControlForTest(spec.key)->bounds)));
            const auto* after = d.screen.StagedValueForTest(spec.key);
            const bool now = after ? after->b : (committed && committed->b);
            CHECK(now != before);
            if (now != before) ++flipped;
        }
    }
    MESSAGE("on/off rows clicked: " << tried.size());
    CHECK(tried.size() >= 5);
    CHECK(flipped == tried.size());

    // The bar is drawn over the card; its Save button, clicked, sends the batch once.
    REQUIRE(d.screen.HasPendingChangesForTest());
    const int before = d.host.pipe.counts["set_config"];
    const auto& save = d.screen.SettingsBarForTest().save;
    d.Click(DrawnSettings::Center(save.bounds));
    CHECK(d.host.pipe.counts["set_config"] == before + 1);
    CHECK_FALSE(d.screen.HasPendingChangesForTest());
}

TEST_CASE("ui: a Select opens its menu under a real click and picking from it stages the choice") {
    DrawnSettings d;
    REQUIRE(d.h.ok);
    size_t picked = 0;
    std::set<std::string> tried;
    for (const auto& [rail, tab] : AllPages(d.screen)) {
        d.screen.SetActiveRail(rail);
        d.screen.SetActiveSubTab(tab);
        d.screen.ScrollForTest(0);
        d.Frame();
        for (const FieldSpec& spec : d.specs) {
            if (tried.count(spec.key) || !std::dynamic_pointer_cast<SelectControl>(d.screen.ControlForTest(spec.key))) continue;
            if (!d.BringIntoView(spec.key)) continue;
            tried.insert(spec.key);
            CAPTURE(spec.key);
            d.host.dropdown_options.clear();
            d.host.dropdown_pick = nullptr;
            d.Click(DrawnSettings::Center(d.OnScreen(d.screen.ControlForTest(spec.key)->bounds)));
            REQUIRE(d.host.dropdown_pick);
            REQUIRE(d.host.dropdown_options.size() >= 2);
            CHECK(d.screen.StagedValueForTest(spec.key) == nullptr);  // opening stages nothing
            // Another option than the current one, handed back as the real menu does.
            const int other = d.host.dropdown_selected == 0 ? 1 : 0;
            auto pick = d.host.dropdown_pick;
            pick(other);
            if (d.host.dropdown_close) d.host.dropdown_close();
            d.Frame();
            if (d.screen.StagedValueForTest(spec.key)) ++picked;
        }
    }
    MESSAGE("selects clicked: " << tried.size() << ", staged: " << picked);
    REQUIRE(tried.size() >= 1);
    CHECK(picked == tried.size());
    CHECK(d.screen.HasPendingChangesForTest());
}

TEST_CASE("ui: the Save bar's Discard, clicked, drops a staged edit without a set_config") {
    DrawnSettings d;
    REQUIRE(d.h.ok);
    std::string key;
    for (const auto& [rail, tab] : AllPages(d.screen)) {
        d.screen.SetActiveRail(rail);
        d.screen.SetActiveSubTab(tab);
        d.screen.ScrollForTest(0);
        d.Frame();
        for (const FieldSpec& spec : d.specs)
            if (spec.kind == FieldKind::Bool && d.BringIntoView(spec.key)) { key = spec.key; break; }
        if (!key.empty()) break;
    }
    REQUIRE_FALSE(key.empty());
    d.Click(DrawnSettings::Center(d.OnScreen(d.screen.ControlForTest(key)->bounds)));
    REQUIRE(d.screen.HasPendingChangesForTest());
    const int before = d.host.pipe.counts["set_config"];
    const auto& discard = d.screen.SettingsBarForTest().discard;
    d.Click(DrawnSettings::Center(discard.bounds));
    CHECK_FALSE(d.screen.HasPendingChangesForTest());
    CHECK(d.screen.StagedValueForTest(key) == nullptr);
    CHECK(d.host.pipe.counts["set_config"] == before);
}

TEST_CASE("ui: a drawn stepper increments, decrements, clamps and saves or discards its value") {
    DrawnSettings d;
    REQUIRE(d.h.ok);
    const std::string key = "encode.keyframe_sec";
    d.screen.SetActiveRail(kRailAdvanced);
    d.screen.SetActiveSubTab(0);
    d.Frame();
    REQUIRE(d.BringIntoView(key));
    auto stepper = [&] { return std::dynamic_pointer_cast<StepperControl>(d.screen.ControlForTest(key)); };
    REQUIRE(stepper());
    const double initial = stepper()->value;
    const double min = stepper()->min, max = stepper()->max, step = stepper()->step;
    REQUIRE(initial > min);
    REQUIRE(initial < max);
    REQUIRE(step > 0);
    auto click_side = [&](int direction) {
        REQUIRE(d.BringIntoView(key));
        const auto r = d.OnScreen(stepper()->bounds);
        const float inset = (r.bottom - r.top) * 0.5f;
        d.Click(Point{direction < 0 ? r.left + inset : r.right - inset, (r.top + r.bottom) * 0.5f});
    };
    const int before = d.host.pipe.counts["set_config"];
    click_side(1);
    CHECK(stepper()->value == initial + step);
    REQUIRE(d.screen.StagedValueForTest(key));
    CHECK(d.screen.StagedValueForTest(key)->num == initial + step);
    CHECK(d.screen.CurrentConfigValueForTest(key)->num == initial);
    CHECK(d.host.pipe.counts["set_config"] == before);
    click_side(-1);
    CHECK(stepper()->value == initial);

    // Click all the way through each endpoint, including two extra presses at the limit.
    const int clicks = static_cast<int>(std::ceil((max - min) / step)) + 2;
    for (int i = 0; i < clicks; ++i) click_side(-1);
    CHECK(stepper()->value == min);
    REQUIRE(d.screen.StagedValueForTest(key));
    CHECK(d.screen.StagedValueForTest(key)->num == min);
    for (int i = 0; i < clicks; ++i) click_side(1);
    CHECK(stepper()->value == max);
    REQUIRE(d.screen.StagedValueForTest(key));
    CHECK(d.screen.StagedValueForTest(key)->num == max);
    CHECK(d.host.pipe.counts["set_config"] == before);

    d.Click(DrawnSettings::Center(d.screen.SettingsBarForTest().save.bounds));
    CHECK(d.host.pipe.counts["set_config"] == before + 1);
    const auto* patch = d.host.pipe.last_set_config.Find("config");
    REQUIRE(patch);
    REQUIRE(patch->Find(key));
    CHECK(patch->Find(key)->num == max);
    CHECK(d.screen.CurrentConfigValueForTest(key)->num == max);
    CHECK_FALSE(d.screen.HasPendingChangesForTest());

    click_side(-1);
    CHECK(stepper()->value == max - step);
    REQUIRE(d.screen.StagedValueForTest(key));
    CHECK(d.screen.StagedValueForTest(key)->num == max - step);
    d.Click(DrawnSettings::Center(d.screen.SettingsBarForTest().discard.bounds));
    CHECK(stepper()->value == max);
    CHECK(d.screen.CurrentConfigValueForTest(key)->num == max);
    CHECK(d.screen.StagedValueForTest(key) == nullptr);
    CHECK_FALSE(d.screen.HasPendingChangesForTest());
    CHECK(d.host.pipe.counts["set_config"] == before + 1);
}

TEST_CASE("ui: the Save bar comes back without the hover its last click left") {
    DrawnSettings d;
    REQUIRE(d.h.ok);
    d.screen.SetActiveRail(kRailReplay);
    d.screen.SetActiveSubTab(1);
    d.Frame();
    const auto edit = [&] {
        REQUIRE(d.BringIntoView("output.per_game_folders"));
        const Point pt = DrawnSettings::Center(d.OnScreen(d.screen.ControlForTest("output.per_game_folders")->bounds));
        d.screen.OnMouseMove(pt);
        d.Click(pt);
        REQUIRE(d.screen.SettingsBarForTest().visible);
    };
    edit();
    const auto& discard = d.screen.SettingsBarForTest().discard;
    const Point on = DrawnSettings::Center(discard.bounds);
    d.screen.OnMouseMove(on);
    CHECK(discard.hovered);
    d.Click(on);
    REQUIRE_FALSE(d.screen.SettingsBarForTest().visible);
    edit();
    CHECK_FALSE(discard.hovered);
}

TEST_CASE("ui: a real click into the file name focuses it; a click elsewhere leaves it with the edit kept") {
    DrawnSettings d;
    REQUIRE(d.h.ok);
    d.screen.SetActiveRail(kRailReplay);
    d.screen.SetActiveSubTab(1);
    d.Frame();
    REQUIRE(d.BringIntoView("output.filename"));
    auto field = d.screen.ControlForTest("output.filename");
    REQUIRE(field);
    const Rect f = d.OnScreen(field->bounds);
    d.Click(Point{f.right - 60.0f, f.top + 8.0f});  // the field line, by the .mp4 suffix
    CHECK(d.screen.IsEditingText());
    for (wchar_t c : std::wstring(L"x")) d.screen.OnChar(c);
    const JsonValue* staged = d.screen.StagedValueForTest("output.filename");
    REQUIRE(staged);
    CHECK(staged->str == "{game} {date} {time}{monitor_suffix}x");

    const Rect folder = d.OnScreen(d.screen.ControlForTest("output.root")->bounds);
    d.Click(Point{folder.left - 200.0f, (folder.top + folder.bottom) * 0.5f});  // the Folder row's text
    CHECK(!d.screen.IsEditingText());
    d.screen.OnKeyDown(VK_ESCAPE);  // no edit left to revert
    staged = d.screen.StagedValueForTest("output.filename");
    REQUIRE(staged);
    CHECK(staged->str == "{game} {date} {time}{monitor_suffix}x");
}

TEST_CASE("ui: a segmented row stages the option under a real click, first and last segment") {
    DrawnSettings d;
    REQUIRE(d.h.ok);
    // Options and the chosen index, or {0, -1}.
    auto state = [&](const std::string& key) -> std::pair<int, int> {
        auto control = d.screen.ControlForTest(key);
        if (auto* seg = dynamic_cast<SegmentedControl*>(control.get()))
            return {static_cast<int>(seg->options.size()), seg->selected};
        return {0, -1};
    };
    size_t checked = 0;
    for (const auto& [rail, tab] : AllPages(d.screen)) {
        d.screen.SetActiveRail(rail);
        d.screen.SetActiveSubTab(tab);
        d.screen.ScrollForTest(0);
        d.Frame();
        for (const FieldSpec& spec : d.specs) {
            if (!d.BringIntoView(spec.key)) continue;
            const int n = state(spec.key).first;
            if (n < 2) continue;
            CAPTURE(spec.key);
            for (int target : {n - 1, 0}) {
                CAPTURE(target);
                auto control = d.screen.ControlForTest(spec.key);
                REQUIRE(control);
                const Rect c = d.OnScreen(control->bounds);
                const float w = (c.right - c.left) / static_cast<float>(n);
                d.Click(Point{c.left + w * (static_cast<float>(target) + 0.5f), (c.top + c.bottom) * 0.5f});
                CHECK(state(spec.key).second == target);
            }
            ++checked;
            d.screen.DiscardAllForTest();
            d.Frame();
        }
    }
    MESSAGE("segmented rows clicked: " << checked);
    CHECK(checked >= 3);
}

// Notifications' own picture stages the place a click lands on.
TEST_CASE("ui: a click on a place in the notifications picture stages it") {
    DrawnSettings d;
    REQUIRE(d.h.ok);
    d.screen.SetActiveRail(kRailAppearance);
    d.screen.SetActiveSubTab(2);
    d.Frame();
    auto corner = d.screen.ControlForTest("ui.toast_position");
    REQUIRE(corner);
    const Rect b = d.OnScreen(corner->bounds);
    // Into the top-left outline (the default corner is top right).
    d.Click(Point{b.left + (b.right - b.left) * 0.1f, b.top + (b.bottom - b.top) * 0.2f});
    const JsonValue* staged = d.screen.StagedValueForTest("ui.toast_position");
    REQUIRE(staged);
    CHECK(staged->str == "top_left");
    d.Frame();
    d.Click(Point{(b.left + b.right) * 0.5f, b.bottom - (b.bottom - b.top) * 0.2f});
    staged = d.screen.StagedValueForTest("ui.toast_position");
    REQUIRE(staged);
    CHECK(staged->str == "bottom_center");
}

// The Clips screen lists only the sandbox in an isolated instance (tests, --drive), whatever
// output.root says: a scripted Delete or trim must never reach the user's clips.
TEST_CASE("clips: an isolated instance lists its own clips folder, grouped by game folder") {
    const std::wstring sandbox = ombra::Instance().data_dir + L"\\clips";
    CreateDirectoryW(sandbox.c_str(), nullptr);
    CreateDirectoryW((sandbox + L"\\VALORANT").c_str(), nullptr);
    const ombra::test::H264Fixture& fx = ombra::test::StandardFixture();
    std::vector<ombra::MuxAu> aus;
    for (size_t i = 0; i < 60; ++i) aus.push_back({fx.aus[i].annexb, fx.aus[i].idr, i});
    for (const wchar_t* name : {L"\\Desktop 2026-10-19 10-00-00.mp4", L"\\VALORANT\\VALORANT 2026-10-19 11-00-00.mp4"})
        REQUIRE(ombra::MuxWriteMp4(sandbox + name, fx.sps_pps, fx.width, fx.height, fx.fps, aus));

    FakeScreenHost host;
    ClipsScreen clips(&host);
    clips.Open(L"C:\\Users\\Owner\\Videos\\Ombra");  // never listed: this is an isolated instance
    CHECK(clips.Root() == sandbox);
    REQUIRE(clips.ClipCount() == 2);

    // No video device in a fake host: the player view still opens (with its "unavailable" text)
    // and Esc returns to the grid.
    clips.OpenClipForTest(0);
    CHECK(clips.PlayerOpen());
    CHECK(clips.OnKeyDown(VK_ESCAPE));
    CHECK_FALSE(clips.PlayerOpen());

    // A refresh's reply landing with a clip open: the player follows it, or closes if it's gone.
    clips.OpenClipForTest(1);
    const std::wstring open = clips.OpenPathForTest();
    clips.ApplyListForTest({1, 0});
    CHECK(clips.OpenPathForTest() == open);
    clips.ApplyListForTest({1});  // its new index 0 left, so the other file remains
    CHECK_FALSE(clips.PlayerOpen());
    CHECK(clips.ClipCount() == 1);
}

TEST_CASE("clips: a file still being written isn't listed until it is finished") {
    const std::wstring folder = ombra::Instance().data_dir + L"\\clips";
    CreateDirectoryW(folder.c_str(), nullptr);
    FakeScreenHost host;
    ClipsScreen clips(&host);
    clips.Open(L"");
    const size_t before = clips.ClipCount();

    const ombra::test::H264Fixture& fx = ombra::test::StandardFixture();
    const std::wstring path = folder + L"\\Desktop 2026-10-19 12-00-00 - open.mp4";
    ombra::Mp4FragmentedWriter w;
    REQUIRE(w.Open(path, fx.sps_pps, fx.width, fx.height, fx.fps, ombra::VideoCodec::H264, {}, {}));
    for (size_t i = 0; i < 70; ++i) REQUIRE(w.AddVideo({fx.aus[i].idr, i}, fx.aus[i].annexb));
    clips.Open(L"");
    CHECK(clips.ClipCount() == before);

    REQUIRE(w.Finish(1, {}));
    clips.Open(L"");
    CHECK(clips.ClipCount() == before + 1);
    DeleteFileW(path.c_str());
}

TEST_CASE("clips: frame steps count frames, never round onto the same one") {
    CHECK(FrameAt(0.0, 30.0) == 0);
    CHECK(FrameAt(10.0, 30.0) == 300);                 // exactly on a frame's start
    CHECK(FrameAt(10.0 + 0.5 / 30.0, 30.0) == 300);    // inside it
    CHECK(FrameAt(301.0 / 30.0, 30.0) == 301);         // 1/30 doesn't round below its frame
    for (int64_t k : {0, 1, 59, 60, 299, 300, 1799}) {
        CHECK(FrameAt(FrameSeekTime(k, 60.0), 60.0) == k);
        CHECK(FrameAt(FrameSeekTime(k, 30.0), 30.0) == k);
    }
}

TEST_CASE("clips: the user's bookmark has the ribbon on the timeline, an app's plain marker the dot") {
    ombra::FileMarker m;
    m.label = "Bookmark";
    CHECK(MarkerIcon(m) == IconType::Bookmark);
    m.app = "Tool";  // an app may call its own marker that
    CHECK(MarkerIcon(m) == IconType::MarkerGeneric);
    m = {};
    m.type = ombra::MarkerType::kKill;
    CHECK(MarkerIcon(m) == IconType::Kill);
}

TEST_CASE("clips: a marker jump always moves, compared as frames") {
    const double fps = 60.0;
    std::vector<ombra::FileMarker> ms(5);
    ms[0].at_s = 1.0;
    ms[1].at_s = 2.004;  // mid-frame: its seek lands a quarter frame in, before 2.004
    ms[2].at_s = 2.006;  // the same frame as [1]
    ms[3].at_s = 2.030;  // the next frames
    ms[4].at_s = 2.050;
    CHECK(AdjacentMarker(ms, 0, fps, +1) == 0);
    CHECK(AdjacentMarker(ms, 0, fps, -1) == -1);
    // From marker [1]'s frame (where its seek put the playhead), next skips [2] on the same frame.
    const int64_t f1 = FrameAt(ms[1].at_s, fps);
    CHECK(FrameAt(FrameSeekTime(f1, fps), fps) == f1);
    CHECK(AdjacentMarker(ms, f1, fps, +1) == 3);
    CHECK(AdjacentMarker(ms, f1, fps, -1) == 0);
    CHECK(AdjacentMarker(ms, FrameAt(ms[3].at_s, fps), fps, +1) == 4);
    CHECK(AdjacentMarker(ms, FrameAt(ms[3].at_s, fps), fps, -1) == 2);
    CHECK(AdjacentMarker(ms, FrameAt(ms[4].at_s, fps), fps, +1) == -1);
    CHECK(AdjacentMarker({}, 10, fps, +1) == -1);
}

// Every shortcut is dispatched from the one table the shortcuts list draws from.
TEST_CASE("clips: the shortcut table has one action per key") {
    std::set<std::pair<UINT, bool>> keys;
    for (size_t i = 0; i < kClipShortcutCount; ++i) CHECK(keys.insert({kClipShortcuts[i].vk, kClipShortcuts[i].ctrl}).second);
}

// Replace: the trim takes the original's name and times; the original goes (here, in the sandbox,
// deleted: the native-window sink stands in for the Recycle Bin).
TEST_CASE("clips: the grid sorts without moving the list underneath") {
    const std::wstring sandbox = ombra::Instance().data_dir + L"\\clips";
    CreateDirectoryW(sandbox.c_str(), nullptr);
    const ombra::test::H264Fixture& fx = ombra::test::StandardFixture();
    std::vector<ombra::MuxAu> aus;
    for (size_t i = 0; i < fx.aus.size(); ++i) aus.push_back({fx.aus[i].annexb, fx.aus[i].idr, i});
    std::vector<std::wstring> made;
    for (int i = 0; i < 4; ++i) {
        made.push_back(sandbox + L"\\Sort " + std::to_wstring(i) + L".mp4");
        REQUIRE(ombra::MuxWriteMp4(made.back(), fx.sps_pps, fx.width, fx.height, fx.fps, aus));
    }
    FakeScreenHost host;
    ClipsScreen clips(&host);
    clips.Open(L"");
    const int n = static_cast<int>(clips.ClipCount());
    REQUIRE(n >= 4);
    const std::vector<std::wstring> newest = clips.GridNamesForTest(0);  // list order
    REQUIRE(newest.size() == static_cast<size_t>(n));
    for (int i = 0; i < n; ++i)
        clips.SetClipFactsForTest(i, static_cast<uint64_t>(i) + 1, static_cast<double>(i), i % 2 ? L"apex" : L"Zelda");

    std::vector<std::wstring> reversed(newest.rbegin(), newest.rend());
    CHECK(clips.GridNamesForTest(1) == reversed);  // Oldest
    CHECK(clips.GridNamesForTest(2) == reversed);  // Largest: the facts grow down the list
    CHECK(clips.GridNamesForTest(3) == reversed);  // Longest: index 0's unread duration goes last
    std::vector<std::wstring> by_game;
    for (int want : {1, 0})
        for (int i = 0; i < n; ++i)
            if (i % 2 == want) by_game.push_back(newest[i]);
    CHECK(clips.GridNamesForTest(4) == by_game);  // case-insensitive, newest first inside a game
    CHECK(clips.GridNamesForTest(0) == newest);
    clips.Leave();
    for (const std::wstring& p : made) DeleteFileW(p.c_str());
}

// An add-on run (addon_runs) shows on its clip's tile, which still opens; the screen polls while it
// shows, and the run's end relists, so the clip it made appears.
TEST_CASE("clips: a clip an add-on is working on opens, and its end lists the new clip") {
    const std::wstring sandbox = ombra::Instance().data_dir + L"\\clips";
    CreateDirectoryW(sandbox.c_str(), nullptr);
    const ombra::test::H264Fixture& fx = ombra::test::StandardFixture();
    std::vector<ombra::MuxAu> aus;
    for (size_t i = 0; i < fx.aus.size(); ++i) aus.push_back({fx.aus[i].annexb, fx.aus[i].idr, i});
    const std::wstring src = sandbox + L"\\Run 2026-11-06 10-00-00.mp4";
    const std::wstring made = sandbox + L"\\Run 2026-11-06 10-00-00 (Blur).mp4";
    REQUIRE(ombra::MuxWriteMp4(src, fx.sps_pps, fx.width, fx.height, fx.fps, aus));

    struct RunsHost : FakeScreenHost {
        std::vector<std::string> asked;
        std::wstring             running;  // the clip a run is on, empty: none
        double                   ended = 0;
        void RequestAsync(JsonValue req, uint32_t, std::function<void(std::optional<JsonValue>)> cb) override {
            asked.push_back(req.Find("type")->str);
            JsonValue resp = JsonValue::MakeObject();
            resp.Set("ok", JsonValue::MakeBool(true));
            resp.Set("ended", JsonValue::MakeNum(ended));
            JsonValue runs = JsonValue::MakeArray();
            if (!running.empty()) {
                JsonValue r = JsonValue::MakeObject();
                r.Set("addon", JsonValue::MakeStr("test.blur"));
                r.Set("name", JsonValue::MakeStr("Blur"));
                r.Set("path", JsonValue::MakeStr(ombra::NarrowUtf8(running)));
                r.Set("fraction", JsonValue::MakeNum(0.5));
                runs.arr.push_back(std::move(r));
            }
            resp.Set("runs", std::move(runs));
            if (cb) cb(resp);
        }
    } host;
    ClipsScreen clips(&host);
    int index = -1;
    host.running = src;
    clips.Open(L"");
    for (int i = 0; i < static_cast<int>(clips.ClipCount()); ++i)
        if (_wcsicmp(clips.ClipPathForTest(i).c_str(), src.c_str()) == 0) index = i;
    REQUIRE(index >= 0);
    // Asked on entering: the runs, and what the tile menu's Add-ons row offers.
    CHECK(host.asked == std::vector<std::string>{"addon_runs", "addon_clip_actions"});
    const auto polls = [&] { return std::count(host.asked.begin(), host.asked.end(), "addon_runs"); };

    // Its tile is the first (newest) or wherever it sorted: click every tile's middle until ours.
    clips.Layout(Rect{0, 0, 1600, 900}, 1.0f);
    const std::vector<std::wstring> grid = clips.GridNamesForTest(0);
    const auto pos = std::find(grid.begin(), grid.end(), std::filesystem::path(src).filename().wstring());
    REQUIRE(pos != grid.end());
    clips.OnMouseDown(clips.TileCenterForTest(static_cast<int>(pos - grid.begin())));
    CHECK(clips.OpenPathForTest() == src);
    host.asked.clear();

    // The run ends having written a clip: the next poll sees it gone and lists the new file.
    const size_t before = clips.ClipCount();
    REQUIRE(CopyFileW(src.c_str(), made.c_str(), FALSE));
    host.running.clear();
    host.ended = 1;
    clips.OnStatusTick();
    CHECK(polls() == 1);
    CHECK(host.asked.back() == "addon_clip_actions");  // a run's end may have turned its add-on off
    CHECK(clips.ClipCount() == before + 1);
    CHECK(clips.OpenPathForTest() == src);  // the open clip stays open
    clips.CloseClip();
    // A cancel sent holds off a second for that run only: the add-on's next clip can be stopped too.
    {
        const std::vector<std::string> asked = host.asked;
        const auto press_x = [&] {  // the host says yes to every question
            IconButtonControl& x = clips.RunCancelForTest(0);
            if (x.enabled) x.on_click();
            return std::count(host.asked.begin(), host.asked.end(), "addon_cancel");
        };
        host.running = src;
        clips.OnStatusTick();
        CHECK(press_x() == 1);
        CHECK(press_x() == 1);
        host.running = made;
        clips.OnStatusTick();
        CHECK(press_x() == 2);
        host.running.clear();
        clips.OnStatusTick();
        host.asked = asked;
    }
    // A run too short for any poll to list still counts as ended: its clip shows up too.
    const std::wstring quick = sandbox + L"\\Run 2026-11-06 10-00-00 (Quick).mp4";
    REQUIRE(CopyFileW(src.c_str(), quick.c_str(), FALSE));
    host.ended = 2;
    clips.OnStatusTick();
    CHECK(clips.ClipCount() == before + 2);
    clips.OnMouseDown(clips.TileCenterForTest(0));
    CHECK(clips.PlayerOpen());  // nothing holds a tile now
    clips.OnStatusTick();
    CHECK(polls() == 3);  // also with a clip open: its column shows them
    clips.Leave();
    DeleteFileW(quick.c_str());
    DeleteFileW(made.c_str());
    DeleteFileW(src.c_str());
}

TEST_CASE("clips: a tile's right-click menu acts on that clip, and on none an add-on is working on") {
    const std::wstring sandbox = ombra::Instance().data_dir + L"\\clips";
    CreateDirectoryW(sandbox.c_str(), nullptr);
    const ombra::test::H264Fixture& fx = ombra::test::StandardFixture();
    std::vector<ombra::MuxAu> aus;
    for (size_t i = 0; i < 30; ++i) aus.push_back({fx.aus[i].annexb, fx.aus[i].idr, i});
    const std::wstring a = sandbox + L"\\Menu 2026-11-07 10-00-00.mp4";
    const std::wstring b = sandbox + L"\\Menu 2026-11-07 11-00-00.mp4";
    REQUIRE(ombra::MuxWriteMp4(a, fx.sps_pps, fx.width, fx.height, fx.fps, aus));
    REQUIRE(ombra::MuxWriteMp4(b, fx.sps_pps, fx.width, fx.height, fx.fps, aus));

    FakeScreenHost host;
    ClipsScreen clips(&host);
    clips.Open(L"");
    clips.Layout(Rect{0, 0, 1600, 900}, 1.0f);
    const std::vector<std::wstring> grid = clips.GridNamesForTest(0);
    auto tile_of = [&](const std::wstring& path) {
        const auto pos = std::find(grid.begin(), grid.end(), std::filesystem::path(path).filename().wstring());
        REQUIRE(pos != grid.end());
        return clips.TileCenterForTest(static_cast<int>(pos - grid.begin()));
    };
    auto row = [&](const wchar_t* label) {
        for (size_t i = 0; i < host.menu_items.size(); ++i)
            if (host.menu_items[i].label == label) return static_cast<int>(i);
        return -1;
    };

    // Nothing under the pointer: no menu.
    CHECK_FALSE(clips.OnContextMenu(Point{5, 5}));
    CHECK(host.menu_count == 0);

    // A right-click at the tile: the menu opens at that point, Delete last in the danger colour.
    const Point at = tile_of(b);
    clips.OnContextMenu(at);
    REQUIRE(host.menu_count == 1);
    CHECK(host.menu_anchor.left == at.x);
    CHECK(host.menu_anchor.right == at.x);
    REQUIRE(row(L"Play") == 0);
    CHECK(row(L"Copy") >= 0);
    CHECK(row(L"Show in folder") >= 0);
    REQUIRE(row(L"Delete") == static_cast<int>(host.menu_items.size()) - 1);
    CHECK(host.menu_items.back().danger);
    for (const MenuItem& m : host.menu_items) CHECK(m.enabled);

    // Play opens that clip, not whichever is first.
    host.menu_pick(row(L"Play"), -1);
    REQUIRE(clips.PlayerOpen());
    CHECK(clips.OpenPathForTest() == b);
    clips.OnContextMenu(at);  // the player has no tile menu
    CHECK(host.menu_count == 1);
    CHECK(clips.OnKeyDown(VK_ESCAPE));

    // The menu key: the tile under the pointer, opened at the pointer; none off the tiles.
    clips.Layout(Rect{0, 0, 1600, 900}, 1.0f);
    clips.OnMouseMove(Point{5, 5});
    CHECK_FALSE(clips.OnContextMenu(std::nullopt));
    clips.OnMouseMove(tile_of(a));
    CHECK(clips.OnContextMenu(std::nullopt));
    REQUIRE(host.menu_count == 2);
    CHECK(host.menu_anchor.left == tile_of(a).x);
    // Delete (the fake host confirms): that file goes, the other stays.
    host.menu_pick(row(L"Delete"), -1);
    CHECK(GetFileAttributesW(a.c_str()) == INVALID_FILE_ATTRIBUTES);
    CHECK(GetFileAttributesW(b.c_str()) != INVALID_FILE_ATTRIBUTES);
    for (size_t i = 0; i < clips.ClipCount(); ++i) CHECK(clips.ClipPathForTest(static_cast<int>(i)) != a);

    // Rename: a prompt at the menu's point holding the name; a taken name stays in it with the
    // reason, Esc leaves the file alone, a good name renames it in place.
    const std::wstring taken = sandbox + L"\\Menu taken.mp4";
    REQUIRE(CopyFileW(b.c_str(), taken.c_str(), FALSE));
    auto rename_prompt = [&] {
        clips.Layout(Rect{0, 0, 1600, 900}, 1.0f);
        const std::vector<std::wstring> now = clips.GridNamesForTest(0);
        const auto pos = std::find(now.begin(), now.end(), std::filesystem::path(b).filename().wstring());
        REQUIRE(pos != now.end());
        const Point p = clips.TileCenterForTest(static_cast<int>(pos - now.begin()));
        REQUIRE(clips.OnContextMenu(p));
        REQUIRE(row(L"Rename") == row(L"Show in folder") + 1);
        CHECK(host.menu_items[row(L"Rename")].enabled);
        host.menu_pick(row(L"Rename"), -1);
        auto* prompt = dynamic_cast<TextPromptPopup*>(host.popup.get());
        REQUIRE(prompt);
        CHECK(host.popup_anchor.left == p.x);
        return prompt;
    };
    TextPromptPopup* prompt = rename_prompt();
    CHECK(prompt->Field().text == L"Menu 2026-11-07 11-00-00");
    prompt->SetText(L"Menu taken");
    prompt->OnKeyDown(VK_RETURN);
    CHECK(prompt->visible);
    CHECK(prompt->Field().error_text == L"Another file has that name");
    prompt->OnKeyDown(VK_ESCAPE);
    CHECK(GetFileAttributesW(b.c_str()) != INVALID_FILE_ATTRIBUTES);
    // A date alone left in the name is still a rename: no chip of its own.
    prompt = rename_prompt();
    prompt->SetText(L"Menu 2026-11-07 clutch");
    prompt->OnKeyDown(VK_RETURN);
    CHECK_FALSE(prompt->visible);
    {
        const std::wstring dated = sandbox + L"\\Menu 2026-11-07 clutch.mp4";
        bool found = false;
        for (size_t i = 0; i < clips.ClipCount(); ++i) {
            if (clips.ClipPathForTest(static_cast<int>(i)) != dated) continue;
            found = true;
            CHECK(clips.ClipGameForTest(static_cast<int>(i)) == L"Clips");
        }
        CHECK(found);
        REQUIRE(MoveFileW(dated.c_str(), b.c_str()));
        clips.Open(L"");
    }
    ombra::ClipEdits edits;
    edits.Load();
    edits.Keep(b, {0.1, 0.4, {}});
    clips.Open(L"");
    prompt = rename_prompt();
    prompt->SetText(L"Menu clutch");
    prompt->OnKeyDown(VK_RETURN);
    CHECK_FALSE(prompt->visible);
    const std::wstring renamed = sandbox + L"\\Menu clutch.mp4";
    edits.Load();
    CHECK(edits.Find(renamed) == ombra::ClipEdit{0.1, 0.4, {}});  // its unsaved edit goes along
    edits.Drop(renamed);
    CHECK(GetFileAttributesW(b.c_str()) == INVALID_FILE_ATTRIBUTES);
    CHECK(GetFileAttributesW(renamed.c_str()) != INVALID_FILE_ATTRIBUTES);
    {
        int found = 0;
        for (size_t i = 0; i < clips.ClipCount(); ++i) {
            const std::wstring& p = clips.ClipPathForTest(static_cast<int>(i));
            CHECK(p != b);
            if (p == renamed) {
                ++found;
                // At the top of the folder with no date left in its name: no game chip of its own.
                CHECK(clips.ClipGameForTest(static_cast<int>(i)) == L"Clips");
            }
        }
        CHECK(found == 1);
        const std::vector<std::wstring> shown = clips.GridNamesForTest(0);
        CHECK(std::find(shown.begin(), shown.end(), L"Menu clutch.mp4") != shown.end());
    }
    REQUIRE(MoveFileW(renamed.c_str(), b.c_str()));  // the rest of the test and its cleanup use b
    DeleteFileW(taken.c_str());
    clips.Open(L"");

    // An add-on working on the clip: it plays, but isn't renamed or deleted from the menu.
    ClipAddonRun run;
    run.addon = "test.blur";
    run.path = b;
    clips.SetAddonRunsForTest({run});
    clips.Layout(Rect{0, 0, 1600, 900}, 1.0f);
    {
        const std::vector<std::wstring> now = clips.GridNamesForTest(0);
        const auto pos = std::find(now.begin(), now.end(), std::filesystem::path(b).filename().wstring());
        REQUIRE(pos != now.end());
        clips.OnContextMenu(clips.TileCenterForTest(static_cast<int>(pos - now.begin())));
    }
    REQUIRE(host.menu_count == 6);
    CHECK(host.menu_items[row(L"Play")].enabled);
    CHECK_FALSE(host.menu_items[row(L"Rename")].enabled);
    CHECK_FALSE(host.menu_items[row(L"Delete")].enabled);
    CHECK(host.menu_items[row(L"Show in folder")].enabled);
    {
        const ombra::ClipBusyLock lock(b);  // as the engine holds it
        host.menu_pick(row(L"Play"), -1);
        CHECK(clips.OpenPathForTest() == b);
        clips.CloseClip();
    }
    clips.SetAddonRunsForTest({});
    clips.Leave();
    DeleteFileW(a.c_str());
    DeleteFileW(b.c_str());
}

// The tile menu's Add-ons row (PRODUCT "Right-click menus", C2): one row whose submenu groups each
// add-on's actions under its name; what wouldn't start stays listed, off, saying why.
TEST_CASE("clips: the tile menu's Add-ons submenu starts an add-on's action on that clip") {
    const std::wstring sandbox = ombra::Instance().data_dir + L"\\clips";
    CreateDirectoryW(sandbox.c_str(), nullptr);
    const ombra::test::H264Fixture& fx = ombra::test::StandardFixture();
    std::vector<ombra::MuxAu> aus;
    for (size_t i = 0; i < 30; ++i) aus.push_back({fx.aus[i].annexb, fx.aus[i].idr, i});
    const std::wstring clip = sandbox + L"\\Addons 2026-11-08 10-00-00.mp4";
    REQUIRE(ombra::MuxWriteMp4(clip, fx.sps_pps, fx.width, fx.height, fx.fps, aus));

    struct ActionsHost : FakeScreenHost {
        std::vector<JsonValue> runs_asked;  // addon_run requests
        std::vector<std::string> cancels;   // addon_cancel's add-ons
        std::vector<std::string> cancel_paths;  // and its path, "" without one
        double                 icon_time = 7;
        bool                   list = false;
        bool                   refuse = false;
        void RequestAsync(JsonValue req, uint32_t, std::function<void(std::optional<JsonValue>)> cb) override {
            const std::string type = req.Find("type")->str;
            JsonValue resp = JsonValue::MakeObject();
            resp.Set("ok", JsonValue::MakeBool(true));
            if (type == "addon_clip_actions") {
                resp.Set("addons", list ? ombra::ParseJson(R"([
                    {"addon":"a.blur","name":"Motion blur","actions":[{"id":"blur","title":"Blur motion"}],"dev":false,"state":"ready",
                     "icon":"C:\\Windows\\explorer.exe"},
                    {"addon":"a.up","name":"Upscale","actions":[{"id":"x2","title":"Upscale 2x"},{"id":"x4","title":"Upscale 4x"}],"dev":false,"state":"needs_setting"},
                    {"addon":"a.none","name":"Empty","actions":[],"dev":false,"state":"ready"},
                    {"addon":"a.off","name":"Off","actions":[{"id":"go","title":"Go"}],"dev":false,"state":"off"},
                    {"addon":"a.crash","name":"Crashed","actions":[{"id":"go","title":"Go"}],"dev":false,"state":"crashed"},
                    {"addon":"a.old","name":"Old","actions":[{"id":"go","title":"Go"}],"dev":false,"state":"outdated"}])")
                                        : JsonValue::MakeArray());
                if (list) resp.obj.back().second.arr[0].Set("icon_time", JsonValue::MakeNum(icon_time));
            } else if (type == "addon_run") {
                runs_asked.push_back(req);
                if (refuse) {
                    resp.Set("ok", JsonValue::MakeBool(false));
                    resp.Set("error", JsonValue::MakeStr("that clip can't be found"));
                }
            } else if (type == "addon_cancel") {
                cancels.push_back(req.Find("addon")->str);
                cancel_paths.push_back(req.Find("path") ? req.Find("path")->str : "");
                resp.Set("ok", JsonValue::MakeBool(true));
            } else {
                resp.Set("runs", JsonValue::MakeArray());
                resp.Set("ended", JsonValue::MakeNum(0));
            }
            if (cb) cb(resp);
        }
    } host;
    ClipsScreen clips(&host);
    auto row = [&](const wchar_t* label) {
        for (size_t i = 0; i < host.menu_items.size(); ++i)
            if (host.menu_items[i].label == label) return static_cast<int>(i);
        return -1;
    };
    auto open_menu = [&] {
        clips.Layout(Rect{0, 0, 1600, 900}, 1.0f);
        const std::vector<std::wstring> grid = clips.GridNamesForTest(0);
        const auto pos = std::find(grid.begin(), grid.end(), std::filesystem::path(clip).filename().wstring());
        REQUIRE(pos != grid.end());
        REQUIRE(clips.OnContextMenu(clips.TileCenterForTest(static_cast<int>(pos - grid.begin()))));
    };

    // None installed: no Add-ons row.
    clips.Open(L"");
    open_menu();
    CHECK(row(L"Add-ons") == -1);

    host.list = true;
    clips.Open(L"");
    open_menu();
    const int addons = row(L"Add-ons");
    REQUIRE(addons == row(L"Rename") + 1);  // after the clip's own actions, before Delete
    CHECK(row(L"Delete") == static_cast<int>(host.menu_items.size()) - 1);
    const MenuItem& r = host.menu_items[addons];
    CHECK(r.icon == IconType::Puzzle);
    // An add-on that offers nothing has no heading.
    REQUIRE(r.children.size() == 11);
    const std::pair<int, const wchar_t*> why[] = {{6, L"Turned off"}, {8, L"Turned off after crashing"}, {10, L"Needs an update"}};
    for (const auto& [i, detail] : why) {
        CHECK_FALSE(r.children[i].enabled);
        CHECK(r.children[i].detail == detail);
    }
    CHECK(r.children[0].kind == MenuItem::Kind::Heading);
    CHECK(r.children[0].label == L"Motion blur");
    CHECK(r.children[1].label == L"Blur motion");
    CHECK(r.children[1].enabled);
    CHECK(r.children[1].detail.empty());
    CHECK(r.children[2].kind == MenuItem::Kind::Heading);
    CHECK(r.children[2].label == L"Upscale");
    for (int i : {3, 4}) {
        CHECK_FALSE(r.children[i].enabled);
        CHECK(r.children[i].detail == L"Needs a setting");
    }

    // No picture loaded yet: the headings are plain. Then each has one, the puzzle where there is none.
    CHECK_FALSE(r.children[0].picture);
    REQUIRE(host.file_icon_requests.size() == 1);
    const std::wstring icon = L"C:\\Windows\\explorer.exe";  // any file that has a picture
    CHECK(host.file_icon_requests[0] == std::vector<std::wstring>{icon});
    // The picture changed while its first load was on its way: that load is dropped, the second kept.
    host.icon_time = 8;
    clips.Open(L"");
    REQUIRE(host.pending_file_icons.size() == 2);
    const auto loaded = [&] {
        open_menu();
        return host.menu_items[row(L"Add-ons")].children[0].picture.has_value();
    };
    host.pending_file_icons[0]();
    CHECK_FALSE(loaded());
    host.pending_file_icons[1]();
    CHECK(loaded());
    // Loaded and unchanged: not asked for again. Changed: asked for.
    clips.Open(L"");
    CHECK(host.file_icon_requests.size() == 2);
    host.icon_time = 9;
    clips.Open(L"");
    CHECK(host.file_icon_requests.size() == 3);

    clips.SetAddonActionsForTest({{"a.blur", L"Motion blur", {{"blur", L"Blur motion"}}, "ready", icon},
                                  {"a.off", L"Off", {{"go", L"Go"}}, "off"}},
                                 {FileIcon{icon, 1, 1, {0, 0, 0, 255}}});
    open_menu();
    {
        const std::vector<MenuItem>& c = host.menu_items[row(L"Add-ons")].children;
        REQUIRE(c.size() == 4);
        REQUIRE((c[0].picture && c[2].picture));
        CHECK(c[0].picture->picture);
        CHECK(c[0].enabled);
        CHECK_FALSE(c[2].picture->picture);
        CHECK_FALSE(c[2].enabled);  // pale, as its row on the Add-ons page
        CHECK_FALSE(c[1].picture);
    }
    clips.Open(L"");
    open_menu();

    // Picking it asks the engine to run that action on that clip.
    host.menu_pick(addons, 1);
    REQUIRE(host.runs_asked.size() == 1);
    CHECK(host.runs_asked[0].Find("addon")->str == "a.blur");
    CHECK(host.runs_asked[0].Find("action")->str == "blur");
    CHECK(ombra::WideFromUtf8(host.runs_asked[0].Find("path")->str) == clip);
    host.menu_pick(addons, 0);  // a heading: nothing
    host.menu_pick(addons, 3);  // off: the menu never picks it, nor would the callback act on it
    CHECK(host.runs_asked.size() == 1);

    // While it runs (on this clip), its action stays listed, off, with its progress.
    ClipAddonRun run;
    run.addon = "a.blur";
    run.action = "blur";
    run.path = clip;
    run.fraction = 0.42;
    clips.SetAddonRunsForTest({run});
    open_menu();
    CHECK_FALSE(host.menu_items[row(L"Add-ons")].children[1].enabled);
    CHECK(host.menu_items[row(L"Add-ons")].children[1].detail == L"42%");
    // Its tile's ✕ asks whether to stop the add-on (the host says yes).
    const auto press_x = [&] { clips.RunCancelForTest(0).on_click(); };
    {
        const int asked = host.modal_count;
        press_x();
        CHECK(host.modal_count == asked + 1);
        CHECK(host.last_modal_buttons.confirm == L"Stop it");
        REQUIRE(host.cancels.size() == 1);
        CHECK(host.cancels[0] == "a.blur");
        CHECK(host.last_modal_note.empty());
        CHECK(host.cancel_paths.back() == ombra::NarrowUtf8(run.path));
        // One is saved while the question is open: it didn't say so, that clip still gets its run.
        clips.SetAddonRunsForTest({});
        clips.SetAddonRunsForTest({run});
        host.while_modal_open = [&] {
            ClipAddonRun queued = run;
            queued.more_wait    = true;
            clips.SetAddonRunsForTest({queued});
        };
        press_x();
        host.while_modal_open = nullptr;
        CHECK(host.last_modal_note.empty());
        REQUIRE(host.cancels.size() == 2);
        CHECK(host.cancel_paths.back() == ombra::NarrowUtf8(run.path));
        // With other saved clips waiting for it, the question says they're skipped too.
        clips.SetAddonRunsForTest({});
        run.more_wait = true;
        clips.SetAddonRunsForTest({run});
        press_x();
        CHECK_FALSE(host.last_modal_note.empty());
        CHECK(host.cancels.size() == 3);
        CHECK(host.cancel_paths.back().empty());
        // It goes on to one of those while the question is open: "Stop it" still stops it.
        ClipAddonRun next = run;
        next.path = sandbox + L"\\elsewhere.mp4";
        host.while_modal_open = [&] { clips.SetAddonRunsForTest({next}); };
        clips.SetAddonRunsForTest({run});
        press_x();
        CHECK(host.cancels.size() == 4);
        CHECK(host.cancel_paths.back().empty());
        // Without any waiting, the run it's on now was started apart from the question: left alone.
        run.more_wait = false;
        clips.SetAddonRunsForTest({run});
        press_x();
        CHECK(host.cancels.size() == 4);
        host.while_modal_open = nullptr;
    }
    // A click on its tile opens it, and the column's ✕ asks the same.
    clips.SetAddonRunsForTest({});
    clips.SetAddonRunsForTest({run});
    {
        const ombra::ClipBusyLock lock(clip);
        const int asked = host.modal_count;
        clips.Layout(Rect{0, 0, 1600, 900}, 1.0f);
        clips.OnMouseDown(clips.TileCenterForTest(0));
        REQUIRE(clips.OpenPathForTest() == clip);
        CHECK(host.modal_count == asked);
        clips.Layout(Rect{0, 0, 1600, 900}, 1.0f);
        REQUIRE(clips.AddonCancelForTest(0).visible);
        CHECK_FALSE(clips.AddonButtonsForTest()[0]->visible);  // the progress has its place
        clips.DeleteOpenForTest();                             // the question's answer finds it in use
        CHECK(GetFileAttributesW(clip.c_str()) != INVALID_FILE_ATTRIBUTES);
        CHECK(clips.StatusForTest() == L"The clip is in use");
        const Rect        x = clips.AddonCancelForTest(0).bounds;
        const size_t      had = host.cancels.size();
        clips.OnMouseDown(Point{(x.left + x.right) / 2, (x.top + x.bottom) / 2});
        CHECK(host.cancels.size() == had + 1);
        CHECK(host.cancels.back() == "a.blur");
    }
    clips.SetAddonRunsForTest({});
    // Done: its button starts it again, on the open clip.
    {
        clips.Layout(Rect{0, 0, 1600, 900}, 1.0f);
        ButtonControl& go = *clips.AddonButtonsForTest()[0];
        REQUIRE((go.visible && go.enabled));
        for (size_t i = 1; i < clips.AddonButtonsForTest().size(); ++i) CHECK_FALSE(clips.AddonButtonsForTest()[i]->enabled);
        const size_t had = host.runs_asked.size();
        clips.OnMouseDown(Point{(go.bounds.left + go.bounds.right) / 2, (go.bounds.top + go.bounds.bottom) / 2});
        REQUIRE(host.runs_asked.size() == had + 1);
        CHECK(ombra::WideFromUtf8(host.runs_asked.back().Find("path")->str) == clip);
        clips.CloseClip();
    }
    // On another clip: off, "Running".
    run.path = sandbox + L"\\elsewhere.mp4";
    clips.SetAddonRunsForTest({run});
    open_menu();
    CHECK_FALSE(host.menu_items[row(L"Add-ons")].children[1].enabled);
    CHECK(host.menu_items[row(L"Add-ons")].children[1].detail == L"Running");
    clips.SetAddonRunsForTest({});

    // A refusal (the clip went since the menu opened) says so in the grid's status line.
    host.refuse = true;
    host.runs_asked.clear();
    open_menu();
    host.menu_pick(row(L"Add-ons"), 1);
    CHECK(host.runs_asked.size() == 1);
    CHECK(clips.StatusForTest() == L"Couldn't start the add-on");

    clips.Leave();
    DeleteFileW(clip.c_str());
}

TEST_CASE("clips: Replace original swaps in the trim under the original's name and times") {
    const std::wstring sandbox = ombra::Instance().data_dir + L"\\clips";
    CreateDirectoryW(sandbox.c_str(), nullptr);
    const std::wstring path = sandbox + L"\\Replace 2026-11-06 10-00-00.mp4";
    const ombra::test::H264Fixture& fx = ombra::test::StandardFixture();
    std::vector<ombra::MuxAu> aus;
    for (size_t i = 0; i < fx.aus.size(); ++i) aus.push_back({fx.aus[i].annexb, fx.aus[i].idr, i});
    REQUIRE(ombra::MuxWriteMp4(path, fx.sps_pps, fx.width, fx.height, fx.fps, aus));
    FILETIME old_write{};
    {
        HANDLE h = CreateFileW(path.c_str(), FILE_WRITE_ATTRIBUTES, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        REQUIRE(h != INVALID_HANDLE_VALUE);
        SYSTEMTIME st{2026, 10, 0, 1, 12, 0, 0, 0};
        SystemTimeToFileTime(&st, &old_write);
        SetFileTime(h, nullptr, nullptr, &old_write);
        CloseHandle(h);
    }
    std::vector<std::wstring> blocked;
    SetNativeWindowSink([&](const std::wstring& what) { blocked.push_back(what); });

    FakeScreenHost host;
    ClipsScreen clips(&host);
    clips.Open(L"");
    int index = -1;
    for (int i = 0; i < static_cast<int>(clips.ClipCount()); ++i) {
        clips.OpenClipForTest(i);
        if (std::filesystem::path(clips.OpenPathForTest()).filename() == std::filesystem::path(path).filename()) index = i;
    }
    REQUIRE(index >= 0);
    clips.OpenClipForTest(index);
    const double dur = clips.ClipDurationForTest(index);
    REQUIRE(dur > 2.5);
    clips.SetTrimForTest(1.0, 2.0);
    host.modal_count = 0;
    CHECK(clips.SaveAsForTest().selected == 0);  // a new clip, unless asked
    clips.SaveForTest(true);
    CHECK(host.modal_count == 1);  // confirmed (the fake host confirms every modal)
    SetNativeWindowSink(nullptr);

    CHECK(blocked.size() == 1);
    ombra::ClipInfo info;
    REQUIRE(ombra::ReadClipInfo(path, info));
    CHECK(info.duration_s == doctest::Approx(1.0).epsilon(0.05));
    WIN32_FILE_ATTRIBUTE_DATA a{};
    REQUIRE(GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a));
    CHECK(CompareFileTime(&a.ftLastWriteTime, &old_write) == 0);
    // No "(trim)" file left beside it, and the player is back on the (now shorter) clip.
    CHECK(GetFileAttributesW((sandbox + L"\\Replace 2026-11-06 10-00-00 (trim).mp4").c_str()) == INVALID_FILE_ATTRIBUTES);
    CHECK(std::filesystem::path(clips.OpenPathForTest()).filename() == std::filesystem::path(path).filename());
    CHECK(clips.StatusForTest().rfind(L"Replaced the original", 0) == 0);
}

TEST_CASE("clips: a save that ends after another clip was opened still updates the grid") {
    const std::wstring sandbox = ombra::Instance().data_dir + L"\\clips";
    CreateDirectoryW(sandbox.c_str(), nullptr);
    const std::wstring path = sandbox + L"\\Away 2026-12-29 10-00-00.mp4", other = sandbox + L"\\Away 2026-12-29 11-00-00.mp4";
    const ombra::test::H264Fixture& fx = ombra::test::StandardFixture();
    std::vector<ombra::MuxAu> aus;
    for (size_t i = 0; i < fx.aus.size(); ++i) aus.push_back({fx.aus[i].annexb, fx.aus[i].idr, i});
    for (const std::wstring& p : {path, other}) REQUIRE(ombra::MuxWriteMp4(p, fx.sps_pps, fx.width, fx.height, fx.fps, aus));
    DeleteFileW(ombra::ClipEditsPath().c_str());

    struct LateHost : FakeScreenHost {
        bool late = false;
        std::vector<std::function<void()>> work;
        void RunAsync(std::function<void()> fn) override {
            if (late) work.push_back(std::move(fn));
            else fn();
        }
    } host;
    ClipsScreen clips(&host);
    clips.Open(L"");
    const auto index_of = [&](const std::wstring& p) {
        for (int i = 0; i < static_cast<int>(clips.ClipCount()); ++i)
            if (clips.ClipPathForTest(i) == p) return i;
        return -1;
    };
    REQUIRE(index_of(path) >= 0);
    REQUIRE(index_of(other) >= 0);
    clips.OpenClipForTest(index_of(path));
    const double dur = clips.ClipDurationForTest(index_of(path));
    REQUIRE(dur > 2.5);
    clips.EditForTest(1.0, 2.0, {});
    CHECK(clips.EditedMarkForTest(index_of(path)));  // the grid says it is unsaved
    CHECK_FALSE(clips.EditedMarkForTest(index_of(other)));
    const size_t before = clips.ClipCount();
    int pick = 0;
    bool grid = false, reload = false;
    SUBCASE("replaced") { pick = 1; }
    SUBCASE("a new clip") {}
    SUBCASE("a new clip, back in the grid") { grid = true; }
    SUBCASE("replaced, the list loaded again and the clip open") { pick = 1; reload = true; }
    SUBCASE("a new clip, the list loaded again and the clip open") { reload = true; }
    SetNativeWindowSink([](const std::wstring&) {});
    host.late = true;
    clips.SaveForTest(pick == 1);
    REQUIRE(host.work.size() == 1);
    host.late = false;
    if (reload) clips.Open(L"");
    if (grid) clips.CloseClipForTest();
    else clips.OpenClipForTest(index_of(reload ? path : other));
    host.work[0]();
    SetNativeWindowSink(nullptr);

    CHECK(clips.OpenPathForTest() == (grid ? L"" : reload ? path : other));
    if (reload && pick) CHECK(clips.EditNowForTest().in == 0.0);  // the new file, without the edit that made it
    CHECK(clips.ClipCount() == before + (pick ? 0 : 1));
    CHECK(clips.ClipDurationForTest(index_of(path)) == doctest::Approx(pick ? 1.0 : dur).epsilon(0.05));
    if (!pick) CHECK(clips.ClipDurationForTest(0) == doctest::Approx(1.0).epsilon(0.05));
    CHECK_FALSE(clips.EditedMarkForTest(index_of(path)));  // saved
    clips.Leave();
}

TEST_CASE("clips: the clip the user switched away from opens again with its edit and file size") {
    const std::wstring sandbox = ombra::Instance().data_dir + L"\\clips";
    CreateDirectoryW(sandbox.c_str(), nullptr);
    const std::wstring path = sandbox + L"\\Left 2026-12-29 10-00-00.mp4";
    const ombra::test::H264Fixture& fx = ombra::test::StandardFixture();
    std::vector<ombra::MuxAu> aus;
    for (size_t i = 0; i < fx.aus.size(); ++i) aus.push_back({fx.aus[i].annexb, fx.aus[i].idr, i});
    REQUIRE(ombra::MuxWriteMp4(path, fx.sps_pps, fx.width, fx.height, fx.fps, aus));
    DeleteFileW(ombra::ClipEditsPath().c_str());
    FakeScreenHost host;
    ombra::LeftClip left;
    {
        ClipsScreen clips(&host);
        clips.Open(L"");
        CHECK_FALSE(clips.Left());  // the grid is nothing to come back to
        clips.Open(L"", path);
        REQUIRE(clips.OpenPathForTest() == path);
        clips.EditForTest(1.0, 2.0, {});
        REQUIRE(clips.Left());
        left = *clips.Left();
        clips.Leave();
    }
    CHECK(left.path == path);
    left.size = 1;
    ClipsScreen clips(&host);
    clips.Open(L"", left.path, left);
    REQUIRE(clips.OpenPathForTest() == path);
    CHECK(clips.EditNowForTest().in == 1.0);
    CHECK(clips.Left()->size == 1);
    clips.Open(L"", path);  // spent: opened any other way it starts as usual
    CHECK(clips.Left()->size == 0);
    clips.Leave();
    DeleteFileW(path.c_str());
}

TEST_CASE("clips: the clip left open waits for the engine's answer when something is working on it") {
    const std::wstring sandbox = ombra::Instance().data_dir + L"\\clips";
    CreateDirectoryW(sandbox.c_str(), nullptr);
    const std::wstring path = sandbox + L"\\Busy 2026-12-29 10-00-00.mp4";
    const ombra::test::H264Fixture& fx = ombra::test::StandardFixture();
    std::vector<ombra::MuxAu> aus;
    for (size_t i = 0; i < fx.aus.size(); ++i) aus.push_back({fx.aus[i].annexb, fx.aus[i].idr, i});
    REQUIRE(ombra::MuxWriteMp4(path, fx.sps_pps, fx.width, fx.height, fx.fps, aus));
    struct LateHost : FakeScreenHost {
        std::function<void(std::optional<JsonValue>)> answer;
        void RequestAsync(JsonValue req, uint32_t, std::function<void(std::optional<JsonValue>)> cb) override {
            if (req.Find("type")->str == "addon_runs") answer = std::move(cb);
        }
    } host;
    const ombra::ClipBusyLock lock(path);
    ClipsScreen clips(&host);
    clips.Open(L"", path, ombra::LeftClip{path, 1.5, 1});
    CHECK(clips.OpenPathForTest().empty());
    REQUIRE(host.answer);
    JsonValue resp = JsonValue::MakeObject(), runs = JsonValue::MakeArray();
    bool opens = false;
    SUBCASE("an add-on: it opens where it was left") {
        JsonValue r = JsonValue::MakeObject();
        r.Set("addon", JsonValue::MakeStr("test.blur"));
        r.Set("path", JsonValue::MakeStr(ombra::NarrowUtf8(path)));
        runs.arr.push_back(std::move(r));
        opens = true;
    }
    SUBCASE("a trim: the grid stays") {}
    resp.Set("runs", std::move(runs));
    std::exchange(host.answer, nullptr)(resp);
    CHECK(clips.OpenPathForTest() == (opens ? path : L""));
    if (opens) {
        REQUIRE(clips.Left());
        CHECK(clips.Left()->at_s == 1.5);  // no player here is ready: still where it goes on
        CHECK(clips.Left()->size == 1);
    }
    CHECK(host.modal_count == 0);
    clips.Leave();
    DeleteFileW(path.c_str());
}

TEST_CASE("clips: an unsaved edit outlives the overlay, and a save, a replace or a new file ends it") {
    const std::wstring sandbox = ombra::Instance().data_dir + L"\\clips";
    CreateDirectoryW(sandbox.c_str(), nullptr);
    const std::wstring path = sandbox + L"\\Kept 2026-12-27 10-00-00.mp4";
    const ombra::test::H264Fixture& fx = ombra::test::StandardFixture();
    std::vector<ombra::MuxAu> aus;
    for (size_t i = 0; i < fx.aus.size(); ++i) aus.push_back({fx.aus[i].annexb, fx.aus[i].idr, i});
    REQUIRE(ombra::MuxWriteMp4(path, fx.sps_pps, fx.width, fx.height, fx.fps, aus));
    DeleteFileW(ombra::ClipEditsPath().c_str());

    FakeScreenHost host;
    const auto index_of = [](const ClipsScreen& c, const std::wstring& p) {
        for (int i = 0; i < static_cast<int>(c.ClipCount()); ++i)
            if (c.ClipPathForTest(i) == p) return i;
        return -1;
    };
    // The clip's edit as a new overlay process would show it.
    const auto reopened = [&](const std::wstring& p, bool details = true) {
        ClipsScreen c(&host);
        c.Open(L"");
        const int i = index_of(c, p);
        REQUIRE(i >= 0);
        if (!details) c.ForgetDetailsForTest(i);
        c.OpenClipForTest(i);
        return c.EditNowForTest();
    };
    const double dur = reopened(path).out;
    REQUIRE(dur > 2.5);
    const auto edit = [&](double in, double out) {
        ClipsScreen c(&host);
        c.Open(L"");
        c.OpenClipForTest(index_of(c, path));
        c.EditForTest(in, out, {});
        c.Leave();
    };

    {  // Start here on the last frame still leaves something to save.
        ClipsScreen c(&host);
        c.Open(L"");
        c.OpenClipForTest(index_of(c, path));
        c.StartRangeAtForTest(dur - 0.01);
        CHECK(c.EditNowForTest() == ombra::ClipEdit{dur - 0.5, dur, {}});
        c.SetTrimForTest(0.0, 1.5);
        c.StartRangeAtForTest(1.2);  // too close to the end that was set: to the clip's end
        CHECK(c.EditNowForTest() == ombra::ClipEdit{1.2, dur, {}});
        c.SetTrimForTest(0.0, dur);
        c.Leave();
    }

    // A third of a second has no short decimal form: it must come back exactly.
    const ombra::ClipEdit kept{1.0 / 3.0, 2.0, {}}, whole{0.0, dur, {}};
    edit(kept.in, kept.out);
    CHECK(reopened(path) == kept);
    CHECK(reopened(path, false) == kept);  // before the grid has read its length
    edit(0.0, dur);  // put back to the whole clip
    CHECK(reopened(path) == whole);

    {  // Reset is an edit like the others: undo takes it back, and an edit after an undo drops the redo.
        ClipsScreen c(&host);
        c.Open(L"");
        c.OpenClipForTest(index_of(c, path));
        ButtonControl& reset = c.ResetButtonForTest();
        reset.on_click();  // nothing to reset
        c.UndoForTest();
        CHECK(c.EditNowForTest() == whole);
        c.EditForTest(1.0, 2.0, {});
        reset.on_click();
        CHECK(c.EditNowForTest() == whole);
        CHECK(reopened(path) == whole);
        c.UndoForTest();
        CHECK(c.EditNowForTest() == ombra::ClipEdit{1.0, 2.0, {}});
        CHECK(reopened(path) == ombra::ClipEdit{1.0, 2.0, {}});
        c.UndoForTest();
        CHECK(c.EditNowForTest() == whole);
        CHECK(reopened(path) == whole);
        c.RedoForTest();
        CHECK(c.EditNowForTest() == ombra::ClipEdit{1.0, 2.0, {}});
        c.EditForTest(0.5, 2.0, {});
        c.RedoForTest();
        CHECK(c.EditNowForTest() == ombra::ClipEdit{0.5, 2.0, {}});
        c.EditForTest(0.5, 2.0, {});  // nothing changed: no step
        c.UndoForTest();
        CHECK(c.EditNowForTest() == ombra::ClipEdit{1.0, 2.0, {}});
        reset.on_click();
        c.OpenClipForTest(index_of(c, path));  // another opening has nothing to take back
        c.UndoForTest();
        CHECK(c.EditNowForTest() == whole);
        c.Leave();
    }
    CHECK(reopened(path) == whole);

    {  // Split, delete, restore.
        ClipsScreen c(&host);
        c.Open(L"");
        c.OpenClipForTest(index_of(c, path));
        c.SetPartRemovedForTest(0, true);
        CHECK(c.EditNowForTest() == whole);
        CHECK(!c.StatusForTest().empty());  // split first
        c.SplitAtForTest(1.0);
        c.SplitAtForTest(1.05);  // too close
        c.SplitAtForTest(2.0);
        CHECK(c.EditNowForTest().splits == std::vector<double>{1.0, 2.0});
        CHECK(c.KeptForTest() == std::vector<ombra::ClipRange>{{0.0, dur}});  // splits alone cut nothing
        c.SetPartRemovedForTest(1, true);
        const std::vector<ombra::ClipRange> two{{0.0, 1.0}, {2.0, dur}};
        CHECK(c.KeptForTest() == two);
        CHECK(reopened(path) == c.EditNowForTest());
        CHECK(reopened(path, false) == c.EditNowForTest());
        c.StartRangeAtForTest(1.2);  // inside the deleted part: the start is the next kept one's
        CHECK(c.KeptForTest() == std::vector<ombra::ClipRange>{{2.0, dur}});
        c.SetPartRemovedForTest(2, true);  // the last one kept
        CHECK(c.KeptForTest() == std::vector<ombra::ClipRange>{{2.0, dur}});
        c.UndoForTest();
        CHECK(c.KeptForTest() == two);
        c.SetPartRemovedForTest(1, false);
        CHECK(c.KeptForTest() == std::vector<ombra::ClipRange>{{0.0, dur}});
        c.ResetButtonForTest().on_click();
        CHECK(c.EditNowForTest() == whole);

        // A track whose audio can't be joined: no cut while it is on, and it stays off while there is one.
        c.SetTracksForTest({L"Desktop", L"Mic"});
        c.SetJoinableForTest({true, false});
        c.SplitAtForTest(1.0);
        c.SplitAtForTest(2.0);
        c.SetPartRemovedForTest(1, true);
        CHECK(c.KeptForTest().size() == 1);
        CHECK(c.StatusForTest().find(L"Mic") != std::wstring::npos);
        c.EditForTest(0.0, dur, {true, false});
        c.SetPartRemovedForTest(1, true);
        CHECK(c.KeptForTest().size() == 2);
        c.SetPartRemovedForTest(1, false);
        c.SetPartRemovedForTest(0, true);  // one part left: nothing to join
        c.EditForTest(0.0, dur, {true, true});
        CHECK(c.KeptForTest().size() == 1);
        c.SetTrimForTest(2.0, dur);  // the first part is trimmed off instead of deleted
        c.SetPartRemovedForTest(0, false);
        c.SetPartRemovedForTest(1, true);
        REQUIRE(c.KeptForTest().size() == 1);
        c.StartRangeAtForTest(0.0);  // would bring it back, with a join
        CHECK(c.KeptForTest().size() == 1);
        CHECK(c.EditNowForTest().in == 2.0);
        c.ResetButtonForTest().on_click();
        c.Leave();
    }
    CHECK(reopened(path) == whole);

    SetNativeWindowSink([](const std::wstring&) {});
    {
        ClipsScreen c(&host);
        c.Open(L"");
        c.OpenClipForTest(index_of(c, path));
        c.EditForTest(1.0, 2.0, {});
        c.SaveForTest(false);
        CHECK(c.StatusForTest().rfind(L"Saved", 0) == 0);
    }
    CHECK(reopened(path) == whole);

    edit(1.0, 2.0);
    {
        ClipsScreen c(&host);
        c.Open(L"");
        c.OpenClipForTest(index_of(c, path));
        c.SaveForTest(true);
        CHECK(c.EditNowForTest().in == 0.0);
    }
    SetNativeWindowSink(nullptr);
    CHECK(reopened(path).in == 0.0);

    // Another file under the same name, as an export that outlived the overlay leaves it.
    edit(0.25, 0.75);
    CHECK(reopened(path).in == 0.25);
    REQUIRE(ombra::MuxWriteMp4(path, fx.sps_pps, fx.width, fx.height, fx.fps, aus));
    CHECK(reopened(path) == whole);

    // A switched-off track, on a clip kept whole.
    ombra::MuxAudioTrack desktop, mic;
    desktop.name = "Desktop";
    mic.name = "Mic";
    for (ombra::MuxAudioTrack* t : {&desktop, &mic}) {
        t->asc = {0x11, 0x90};
        for (int i = 0; i < 10; ++i) t->frames.push_back({{0x21, 0x10, 0x04, 0x60, 0x8c, 0x1c}});
    }
    REQUIRE(ombra::MuxWriteMp4(path, fx.sps_pps, fx.width, fx.height, fx.fps, aus, {desktop, mic}));
    {
        ClipsScreen c(&host);
        c.Open(L"");
        c.OpenClipForTest(index_of(c, path));
        REQUIRE(c.EditNowForTest().tracks == std::vector<bool>{true, true});
        c.EditForTest(0.0, c.EditNowForTest().out, {true, false});
    }
    CHECK(reopened(path).tracks == std::vector<bool>{true, false});

    // A file that can't be read right now isn't taken for an empty one and written over.
    ombra::ClipEdits edits;
    {
        const HANDLE h = CreateFileW(ombra::ClipEditsPath().c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        REQUIRE(h != INVALID_HANDLE_VALUE);
        edits.Load();
        CHECK_FALSE(edits.Find(path));
        CloseHandle(h);
    }
    const std::wstring copy = sandbox + L"\\Kept 2026-12-27 10-00-00 (trim).mp4";
    REQUIRE(GetFileAttributesW(copy.c_str()) != INVALID_FILE_ATTRIBUTES);
    edits.Keep(copy, {0.0, 0.5, {}});
    edits.Load();
    CHECK(edits.Find(path));
    CHECK(edits.Find(copy));
    DeleteFileW(ombra::ClipEditsPath().c_str());
    DeleteFileW(copy.c_str());
    DeleteFileW(path.c_str());
}

// Not a check: the design-language inventory. Walks every Settings
// page and writes, per setting, its schema shape and the widget that actually renders it, and per
// page, which widget types it is built from. Run on demand:
//   ombra-tests -tc="ui inventory*" --no-skip   -> <test output>\ui-inventory.md
TEST_CASE("ui inventory: every setting's shape and the widget that renders it" * doctest::skip()) {
    FakeScreenHost host;
    REQUIRE(host.GetTheme().InitFonts());
    SettingsScreen screen(&host);
    const auto specs = RealSpecs();
    const auto config = DefaultConfigJson();
    screen.InitSchema(specs, &config);

    auto utf8 = [](const std::wstring& w) {
        std::string out(WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr), 0);
        WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), static_cast<int>(out.size()), nullptr, nullptr);
        return out;
    };
    auto type_name = [](const Widget& w) {
        std::string n = typeid(w).name();
        for (const char* strip : {"class ", "ombra_ui::"})
            for (size_t at; (at = n.find(strip)) != std::string::npos;) n.erase(at, std::strlen(strip));
        return n;
    };
    // Everything reachable from a page, containers included.
    std::function<void(const std::shared_ptr<Widget>&, std::vector<const Widget*>&)> walk =
        [&](const std::shared_ptr<Widget>& w, std::vector<const Widget*>& out) {
            if (!w) return;
            out.push_back(w.get());
            if (auto f = std::dynamic_pointer_cast<FlexWidget>(w)) for (const auto& it : f->items) walk(it.widget, out);
            if (auto c = std::dynamic_pointer_cast<CardContainer>(w)) {
                for (const auto& a : c->actions) walk(a, out);
                for (const auto& r : c->rows) walk(r, out);
            }
            if (auto r = std::dynamic_pointer_cast<SettingRow>(w)) for (const auto& k : r->controls) walk(k, out);
        };

    struct Page { std::string name; std::map<std::string, int> types; };
    std::vector<Page> pages;
    std::map<std::string, std::vector<std::string>> where;  // key -> "Page: Widget"
    for (int rail = 0; rail < kRailCount; ++rail) {
        screen.SetActiveRail(rail);
        const int subtabs = screen.SubTabBarForTest() ? static_cast<int>(screen.SubTabBarForTest()->tabs.size()) : 0;
        for (int sub = 0; sub < (std::max)(1, subtabs); ++sub) {
            if (subtabs) screen.SetActiveSubTab(sub);
            screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
            Page page;
            page.name = utf8(SettingsRailLabel(rail));
            if (const auto* bar = screen.SubTabBarForTest(); bar && sub < static_cast<int>(bar->tabs.size()))
                page.name += " > " + utf8(bar->tabs[sub]);
            std::vector<const Widget*> all;
            for (const auto& w : screen.PageChildrenForTest()) walk(w, all);
            const std::set<const Widget*> on_page(all.begin(), all.end());
            for (const Widget* w : all) ++page.types[type_name(*w)];
            for (const auto& spec : specs) {
                auto c = screen.ControlForTest(spec.key);
                if (c && on_page.count(c.get())) where[spec.key].push_back(page.name + ": " + type_name(*c));
            }
            pages.push_back(std::move(page));
        }
    }

    const std::wstring path = ombra::test::TestOutputPath(L"ui-inventory.md");
    FILE* f = nullptr;
    REQUIRE(_wfopen_s(&f, path.c_str(), L"w") == 0);
    REQUIRE(f);
    std::fprintf(f, "# Settings inventory (generated by ui_tests.cpp \"ui inventory\")\n\n");
    auto join = [](const std::vector<std::string>& v) {
        std::string out;
        for (const auto& x : v) out += (out.empty() ? "" : "|") + x;
        return out;
    };
    const char* kinds[] = {"Bool", "Int", "Double", "String", "Enum", "Action"};
    const char* forms[] = {"Custom", "Hidden"};
    std::fprintf(f, "| key | title | kind | choices / range | kFieldForms | rendered as |\n|---|---|---|---|---|---|\n");
    for (const auto& spec : specs) {
        if (!spec.implemented) continue;
        std::string shape = !spec.enum_options.empty() ? join(spec.enum_options) : join(spec.presets);
        if (spec.min_val != 0 || spec.max_val != 0) {
            char buf[64];
            std::snprintf(buf, sizeof buf, "%s%g..%g", shape.empty() ? "" : " ", spec.min_val, spec.max_val);
            shape += buf;
        }
        if (!spec.unit.empty()) shape += " " + spec.unit;
        FieldForm form = FieldForm::Hidden;
        const bool has_form = FieldFormFor(spec.key, &form);
        std::string at;
        for (const auto& w : where[spec.key]) at += (at.empty() ? "" : "; ") + w;
        if (at.empty()) at = form == FieldForm::Hidden ? "-" : "(page-specific, not registered)";
        std::fprintf(f, "| %s | %s | %s | %s | %s | %s |\n", spec.key.c_str(), spec.display_name.c_str(),
                     kinds[static_cast<int>(spec.kind)], shape.c_str(),
                     has_form ? forms[static_cast<int>(form)] : "?", at.c_str());
    }
    std::fprintf(f, "\n# Widget types per page\n\n");
    for (const auto& p : pages) {
        std::string list;
        for (const auto& [t, n] : p.types) list += (list.empty() ? "" : ", ") + t + " " + std::to_string(n);
        std::fprintf(f, "- **%s**: %s\n", p.name.c_str(), list.c_str());
    }
    std::fclose(f);
    MESSAGE("wrote ", utf8(path));
}


namespace {
void PumpHostMessages(int ms) {
    const ULONGLONG until = GetTickCount64() + ms;
    while (GetTickCount64() < until) {
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        Sleep(5);
    }
}
}  // namespace

TEST_CASE("ui: a press on one flex item takes the focus from the ones after it") {
    FlexWidget flex;
    const auto first = std::make_shared<SwitchControl>(), second = std::make_shared<SwitchControl>();
    first->bounds = Rect{0, 0, 40, 20};
    second->bounds = Rect{0, 30, 40, 50};
    for (const auto& w : {first, second}) {
        flex.items.emplace_back();
        flex.items.back().widget = w;
    }
    second->focused = true;
    CHECK(flex.OnMouseDown(Point{20, 10}));
    CHECK(first->focused);
    CHECK_FALSE(second->focused);
}

TEST_CASE("overlay: holding Space on a setting's switch flips it once") {
    OverlayHost host;
    REQUIRE(host.StartHeadless(1280, 720, 1.0f, nullptr));
    SettingsScreen* screen = host.GetSettingsScreen();
    REQUIRE(screen);
    host.SwitchScreen(ActiveScreen::Settings);
    auto config = DefaultConfigJson();
    screen->InitSchema(RealSpecs(), &config);
    screen->SetActiveRail(kRailAppearance);
    screen->SetActiveSubTab(2);
    host.RenderForDriver();
    const auto sw = [&] { return std::dynamic_pointer_cast<SwitchControl>(screen->ControlForTest("ui.toast_time_bar")); };
    REQUIRE(sw());
    const bool was = sw()->on;
    sw()->focused = true;
    host.WindowForTest().Dispatch(WM_KEYDOWN, VK_SPACE, 0);
    CHECK(sw()->on != was);
    host.WindowForTest().Dispatch(WM_KEYDOWN, VK_SPACE, 1 << 30);  // auto-repeat
    CHECK(sw()->on != was);
    host.WindowForTest().Dispatch(WM_KEYDOWN, VK_SPACE, 0);
    CHECK(sw()->on == was);
}

TEST_CASE("overlay: the Enter that starts a shortcut's recording isn't taken as the shortcut") {
    OverlayHost host;
    REQUIRE(host.StartHeadless(1280, 720, 1.0f, nullptr));
    SettingsScreen* screen = host.GetSettingsScreen();
    REQUIRE(screen);
    host.SwitchScreen(ActiveScreen::Settings);
    auto config = DefaultConfigJson();
    screen->InitSchema(RealSpecs(), &config);
    screen->SetActiveRail(kRailShortcuts);
    host.RenderForDriver();
    const auto capture = [&] { return screen->ShortcutRowForTest("hotkeys.save_replay").capture; };
    REQUIRE(capture());
    capture()->focused = true;
    host.WindowForTest().Dispatch(WM_KEYDOWN, VK_RETURN, 0);
    REQUIRE(screen->IsRecordingShortcut());
    host.WindowForTest().Dispatch(WM_KEYDOWN, VK_RETURN, 1 << 30);  // auto-repeat, then let go
    host.WindowForTest().Dispatch(WM_KEYUP, VK_RETURN, 0);
    CHECK(screen->IsRecordingShortcut());
    CHECK(capture()->Refusal().empty());  // nor refused as a bare key
    host.WindowForTest().Dispatch(WM_KEYDOWN, VK_F13, 0);
    host.WindowForTest().Dispatch(WM_KEYUP, VK_F13, 0);
    CHECK_FALSE(screen->IsRecordingShortcut());
    CHECK(screen->StagedValueForTest("hotkeys.save_replay"));
}

TEST_CASE("overlay: the Space that opens a name field types nothing into it, the next one does") {
    OverlayHost host;
    REQUIRE(host.StartHeadless(1280, 720, 1.0f, nullptr));
    SettingsScreen* screen = host.GetSettingsScreen();
    REQUIRE(screen);
    host.SwitchScreen(ActiveScreen::Settings);
    auto config = DefaultConfigJson();
    config.Set("ui.themes", ombra::SerializeUserThemes({{"user1", "Mine", ombra::kUiPalettes[0].colors}}));
    config.Set("ui.theme", JsonValue::MakeStr("user1"));
    screen->InitSchema(RealSpecs(), &config);
    screen->SetActiveRail(kRailAppearance);
    screen->SetActiveSubTab(kLook);
    screen->OpenThemeGalleryForTest(true);
    host.RenderForDriver();
    const auto rename = [&]() -> Control* {
        for (Control* c : screen->KeyStopsForTest())
            if (c->id == "theme-rename") return c;
        return nullptr;
    };
    REQUIRE(rename());
    rename()->focused = true;
    const auto space = [&](LPARAM lp) {  // as TranslateMessage queues it
        host.WindowForTest().Dispatch(WM_KEYDOWN, VK_SPACE, lp);
        host.WindowForTest().Dispatch(WM_CHAR, L' ', lp);
    };
    const auto press = [&](WPARAM vk, wchar_t ch) {
        host.WindowForTest().Dispatch(WM_KEYDOWN, vk, 0);
        host.WindowForTest().Dispatch(WM_CHAR, ch, 0);
        host.WindowForTest().Dispatch(WM_KEYUP, vk, 0);
    };
    space(0);
    REQUIRE(host.PopupOpen());
    space(1 << 30);  // auto-repeat
    host.WindowForTest().Dispatch(WM_KEYUP, VK_SPACE, 0);
    press(VK_SPACE, L' ');
    press('B', L'b');
    host.WindowForTest().Dispatch(WM_KEYDOWN, VK_RETURN, 0);
    CHECK_FALSE(host.PopupOpen());
    const auto staged = screen->StagedValueForTest("ui.themes");
    REQUIRE(staged);
    CHECK(ombra::WriteJsonCompact(*staged).find("Mine b") != std::string::npos);
}

TEST_CASE("overlay: recording takes Alt shortcuts, Alt+F4 too, and ends when the focus goes") {
    OverlayHost host;
    REQUIRE(host.StartHeadless(1280, 720, 1.0f, nullptr));
    SettingsScreen* screen = host.GetSettingsScreen();
    REQUIRE(screen);
    host.SwitchScreen(ActiveScreen::Settings);
    auto config = DefaultConfigJson();
    screen->InitSchema(RealSpecs(), &config);
    screen->SetActiveRail(kRailShortcuts);
    host.RenderForDriver();
    const auto capture = [&] { return screen->ShortcutRowForTest("hotkeys.save_replay").capture; };
    // As Windows sends them: bit 29 with Alt held, 30 (was down) and 31 (goes up) on every release.
    constexpr LPARAM kAlt = LPARAM{1} << 29, kUp = LPARAM{3} << 30;
    struct Mods {
        ~Mods() { g_test_mods = 0; }
    } restore;
    const auto alt = [&](WPARAM vk, wchar_t ch) {
        g_test_mods = MOD_ALT;
        host.WindowForTest().Dispatch(WM_SYSKEYDOWN, VK_MENU, kAlt);
        host.WindowForTest().Dispatch(WM_SYSKEYDOWN, vk, kAlt);
        if (ch) host.WindowForTest().Dispatch(WM_SYSCHAR, ch, kAlt);
        host.WindowForTest().Dispatch(WM_SYSKEYUP, vk, kAlt | kUp);
        g_test_mods = 0;
        host.WindowForTest().Dispatch(WM_KEYUP, VK_MENU, kUp);
    };
    REQUIRE(capture());
    capture()->BeginRecording();
    alt('K', L'k');
    CHECK_FALSE(screen->IsRecordingShortcut());
    const auto* staged = screen->StagedValueForTest("hotkeys.save_replay");
    REQUIRE(staged);
    CHECK(staged->str == "Alt+K");

    // A held modifier shows, and its release is seen.
    host.RenderForDriver();
    capture()->BeginRecording();
    g_test_mods = MOD_SHIFT;
    host.WindowForTest().Dispatch(WM_KEYDOWN, VK_SHIFT, 0);
    CHECK(capture()->HeldModsForTest() == MOD_SHIFT);
    g_test_mods = 0;
    host.WindowForTest().Dispatch(WM_KEYUP, VK_SHIFT, kUp);
    CHECK(capture()->HeldModsForTest() == 0);

    alt(VK_F4, 0);
    PumpHostMessages(20);
    CHECK(host.HeadlessOpen());
    CHECK(screen->IsRecordingShortcut());  // refused as a shortcut, and the row says so
    CHECK_FALSE(capture()->Refusal().empty());

    host.WindowForTest().Dispatch(WM_KILLFOCUS, 0, 0);
    CHECK_FALSE(screen->IsRecordingShortcut());
}

TEST_CASE("overlay: a paste types the clipboard's first line into the field in use") {
    OverlayHost host;
    REQUIRE(host.StartHeadless(1280, 720, 1.0f, nullptr));
    SettingsScreen* screen = host.GetSettingsScreen();
    REQUIRE(screen);
    host.SwitchScreen(ActiveScreen::Settings);
    auto config = DefaultConfigJson();
    config.Set("ui.themes", ombra::SerializeUserThemes({{"user1", "Mine", ombra::kUiPalettes[0].colors}}));
    config.Set("ui.theme", JsonValue::MakeStr("user1"));
    screen->InitSchema(RealSpecs(), &config);
    screen->SetActiveRail(kRailAppearance);
    screen->SetActiveSubTab(kLook);
    screen->OpenThemeGalleryForTest(true);
    host.RenderForDriver();
    host.OnPaste(L"nowhere to go");
    Control* rename = nullptr;
    for (Control* c : screen->KeyStopsForTest())
        if (c->id == "theme-rename") rename = c;
    REQUIRE(rename);
    rename->focused = true;
    host.WindowForTest().Dispatch(WM_KEYDOWN, VK_SPACE, 0);  // still down: its guard isn't for a paste
    REQUIRE(host.PopupOpen());
    host.OnPaste(L" \r\n");
    host.OnPaste(L"\r\n  and yours \t\r\nsecond line");
    host.WindowForTest().Dispatch(WM_KEYDOWN, VK_RETURN, 0);
    const auto staged = screen->StagedValueForTest("ui.themes");
    REQUIRE(staged);
    CHECK(ombra::WriteJsonCompact(*staged).find("\"Mineand yours\"") != std::string::npos);
}

TEST_CASE("ui: a text field steps over and deletes an emoji whole") {
    TextFieldControl f;
    f.focused = true;
    f.text = L"a\xD83D\xDE00" L"b";
    f.SetCaret(3);
    f.OnKeyDown(VK_LEFT);
    CHECK(f.Caret() == 1);
    f.OnKeyDown(VK_RIGHT);
    CHECK(f.Caret() == 3);
    f.OnKeyDown(VK_BACK);
    CHECK(f.text == L"ab");
    CHECK(f.Caret() == 1);
    f.text = L"a\xD83D\xDE00" L"b";
    f.OnKeyDown(VK_DELETE);
    CHECK(f.text == L"ab");
    f.OnKeyDown(VK_DELETE);
    CHECK(f.text == L"a");
    f.OnKeyDown(VK_BACK);
    CHECK(f.text.empty());
}

TEST_CASE("ui: a paste is one edit, cut where the field is full and never through a character") {
    TextFieldControl f;
    int edits = 0;
    f.on_edit = [&](const std::wstring&) { ++edits; };
    CHECK_FALSE(f.Paste(L"x"));
    f.focused = true;
    f.text = L"ad";
    f.SetCaret(1);
    CHECK(f.Paste(L"b\tc"));
    CHECK(f.text == L"abcd");
    CHECK(f.Caret() == 3);
    CHECK(edits == 1);
    f.max_length = 5;
    f.Paste(L"\xD83D\xDE00z");  // no room for the pair, so nothing after it either
    CHECK(f.text == L"abcd");
    f.max_length = 6;
    f.Paste(L"\xD83D\xDE00z");
    CHECK(f.text == L"abc\xD83D\xDE00" L"d");
    f.max_length = 0;
    f.max_paste_bytes = 9;
    f.Paste(L"\x00E9" L"b");  // one byte left
    CHECK(f.text == L"abc\xD83D\xDE00" L"d");
    f.Paste(L"b");
    CHECK(f.text.size() == 7);

    ColorEditorPopup editor;
    Theme theme;
    editor.SetColor(0x3d7eff);
    editor.Place(Rect{0, 0, 10, 10}, Rect{0, 0, 1000, 1000}, theme, 1.0f);
    editor.OnPaste(L"red");
    CHECK(editor.HexField().text == L"#3d7eff");
    editor.HexField().focused = true;
    editor.OnPaste(L"112233");
    CHECK(editor.HexField().text == L"#112233");
    CHECK(editor.Picked() == 0x112233);
}

TEST_CASE("ui: the key that opened the colour editor doesn't start its hex field") {
    ColorEditorPopup editor;
    for (const wchar_t ch : {L'\r', L' ', L'z'}) {
        editor.OnChar(ch);
        CHECK_FALSE(editor.HexField().focused);
    }
    editor.OnChar(L'a');
    CHECK(editor.HexField().focused);
}

TEST_CASE("overlay: an Enter held since before a modal opened doesn't answer it") {
    OverlayHost host;
    REQUIRE(host.StartHeadless(1280, 720, 1.0f, nullptr));
    int confirmed = 0;
    host.ShowModal(L"Title", L"Message", true, [&] { ++confirmed; }, [] {}, ModalButtons{});
    for (const WPARAM key : {VK_RETURN, VK_SPACE}) host.WindowForTest().Dispatch(WM_KEYDOWN, key, 1 << 30);  // auto-repeat
    CHECK(confirmed == 0);
    host.WindowForTest().Dispatch(WM_KEYDOWN, VK_RETURN, 0);
    CHECK(confirmed == 1);
}

TEST_CASE("overlay: a held Esc closes the dialog, not the overlay behind it") {
    OverlayHost host;
    REQUIRE(host.StartHeadless(1280, 720, 1.0f, nullptr));
    int cancelled = 0;
    host.ShowModal(L"Title", L"Message", true, [] {}, [&] { ++cancelled; }, ModalButtons{});
    host.WindowForTest().Dispatch(WM_KEYDOWN, VK_ESCAPE, 0);
    CHECK(cancelled == 1);
    host.WindowForTest().Dispatch(WM_KEYDOWN, VK_ESCAPE, 1 << 30);  // auto-repeat
    CHECK(host.HeadlessOpen());
    host.WindowForTest().Dispatch(WM_KEYDOWN, VK_ESCAPE, 0);
    CHECK_FALSE(host.HeadlessOpen());
}

TEST_CASE("overlay: Esc on a one-button modal acknowledges it") {
    OverlayHost host;
    REQUIRE(host.StartHeadless(1280, 720, 1.0f, nullptr));
    int confirmed = 0, cancelled = 0;
    ModalButtons one;
    one.confirm = L"OK";
    one.cancel = L"";
    host.ShowModal(L"Title", L"Message", false, [&] { ++confirmed; }, [&] { ++cancelled; }, one);
    host.WindowForTest().Dispatch(WM_KEYDOWN, VK_ESCAPE, 0);
    CHECK(confirmed == 1);
    CHECK(cancelled == 0);

    confirmed = 0;
    host.ShowModal(L"Title", L"Message", false, [&] { ++confirmed; }, [&] { ++cancelled; }, ModalButtons{});
    host.WindowForTest().Dispatch(WM_KEYDOWN, VK_ESCAPE, 0);
    CHECK(confirmed == 0);
    CHECK(cancelled == 1);
}

TEST_CASE("clips: the timeline's handles, Restore and menu work with the mouse alone, a drag being one step to undo") {
    const std::wstring folder = ombra::Instance().data_dir + L"\\clips";
    CreateDirectoryW(folder.c_str(), nullptr);
    const std::wstring path = folder + L"\\Desktop 2026-10-19 10-00-00.mp4";
    const ombra::test::H264Fixture& fx = ombra::test::StandardFixture();
    std::vector<ombra::MuxAu> aus;
    for (size_t i = 0; i < 180; ++i) aus.push_back({fx.aus[i % 60].annexb, fx.aus[i % 60].idr, i});
    REQUIRE(ombra::MuxWriteMp4(path, fx.sps_pps, fx.width, fx.height, fx.fps, aus));
    DeleteFileW(ombra::ClipEditsPath().c_str());

    const auto mid = [](const Rect& r) { return Point{(r.left + r.right) / 2, (r.top + r.bottom) / 2}; };
    SUBCASE("handles and Restore") {
        OverlayHost host;
        REQUIRE(host.StartHeadless(1920, 1080, 1.0f, nullptr));
        host.SwitchScreen(ActiveScreen::Clips);
        ClipsScreen* clips = host.GetClipsScreen();
        REQUIRE(clips);
        for (int i = 0; i < 500 && clips->ClipCount() == 0; ++i) {  // the list comes from a worker
            MSG m;
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
            Sleep(10);
        }
        REQUIRE(clips->ClipCount() >= 1);
        clips->OpenClipForTest(0);
        clips->SetPlayingForTest(false);
        const double dur = clips->EditNowForTest().out;
        REQUIRE(dur > 2.5);
        clips->SplitAtForTest(1.0);
        clips->SplitAtForTest(2.0);
        clips->SetPartRemovedForTest(1, true);
        const ombra::ClipEdit cut = clips->EditNowForTest();
        host.RenderForDriver();
        const std::vector<Rect> restore = clips->RestoreButtonsForTest();
        const Rect strip = clips->StripForTest();
        REQUIRE(restore.size() == 1);
        CHECK(restore[0].left > strip.left + (strip.right - strip.left) * 1.0 / dur);
        CHECK(restore[0].right < strip.left + (strip.right - strip.left) * 2.0 / dur);
        CHECK(restore[0].top >= strip.top);
        CHECK(restore[0].bottom <= strip.bottom);

        // Dragging the start: many moves, one step.
        Point at{strip.left - 3.0f, mid(strip).y};
        REQUIRE(clips->OnMouseDown(at));
        for (int i = 0; i < 10; ++i) {
            at.x += 8.0f;
            clips->OnMouseMove(at);
        }
        clips->OnMouseUp(at);
        CHECK(clips->EditNowForTest().in > 0.0);
        CHECK(clips->EditNowForTest().out == dur);
        clips->UndoForTest();
        CHECK(clips->EditNowForTest() == cut);

        host.RenderForDriver();
        REQUIRE(clips->OnMouseDown(mid(clips->RestoreButtonsForTest().at(0))));
        clips->OnMouseUp(mid(restore[0]));
        CHECK(clips->KeptForTest() == std::vector<ombra::ClipRange>{{0.0, dur}});
        host.RenderForDriver();
        CHECK(clips->RestoreButtonsForTest().empty());
        clips->UndoForTest();
        CHECK(clips->EditNowForTest() == cut);
        clips->ResetButtonForTest().on_click();
        host.SwitchScreen(ActiveScreen::Home);
    }
    SUBCASE("menu") {
        FakeScreenHost host;
        ClipsScreen clips(&host);
        clips.Open(L"");
        clips.Layout(Rect{0, 0, 1600, 900}, 1.0f);
        clips.OpenClipForTest(0);
        clips.SetPlayingForTest(false);
        clips.Layout(Rect{0, 0, 1600, 900}, 1.0f);
        const double dur = clips.EditNowForTest().out;
        const Rect strip = clips.StripForTest();
        const auto open_at = [&](double t) {
            const int before = host.menu_count;
            REQUIRE(clips.OnContextMenu(Point{static_cast<float>(strip.left + (strip.right - strip.left) * t / dur), mid(strip).y}));
            REQUIRE(host.menu_count == before + 1);
        };
        const auto pick = [&](const wchar_t* label) {
            for (size_t i = 0; i < host.menu_items.size(); ++i) {
                if (host.menu_items[i].label != label) continue;
                CHECK(host.menu_items[i].enabled);
                host.menu_pick(static_cast<int>(i), -1);
                return;
            }
            FAIL("no such row");
        };
        CHECK_FALSE(clips.OnContextMenu(mid(clips.VideoRectForTest())));
        open_at(1.0);
        CHECK_FALSE(host.menu_items[1].enabled);  // one part: nothing to delete
        pick(L"Split here");
        open_at(2.0);
        pick(L"Split here");
        REQUIRE(clips.EditNowForTest().splits.size() == 2);
        CHECK(std::abs(clips.EditNowForTest().splits[0] - 1.0) < 0.05);
        open_at(1.5);
        pick(L"Delete part");
        CHECK(clips.KeptForTest().size() == 2);
        open_at(1.5);
        pick(L"Restore part");
        CHECK(clips.KeptForTest().size() == 1);
        open_at(0.5);
        pick(L"Start here");
        open_at(2.5);
        pick(L"End here");
        CHECK(std::abs(clips.EditNowForTest().in - 0.5) < 0.05);
        CHECK(std::abs(clips.EditNowForTest().out - 2.5) < 0.05);
        clips.ResetButtonForTest().on_click();
        clips.Leave();
    }
}

TEST_CASE("clips: an edit, a reset and its undo move nothing in the player's row, at any width") {
    const std::wstring folder = ombra::Instance().data_dir + L"\\clips";
    CreateDirectoryW(folder.c_str(), nullptr);
    const ombra::test::H264Fixture& fx = ombra::test::StandardFixture();
    std::vector<ombra::MuxAu> aus;
    for (size_t i = 0; i < 180; ++i) aus.push_back({fx.aus[i % 60].annexb, fx.aus[i % 60].idr, i});
    REQUIRE(ombra::MuxWriteMp4(folder + L"\\Desktop 2026-10-19 10-00-00.mp4", fx.sps_pps, fx.width, fx.height, fx.fps, aus));

    struct Size { int w, h; float dpi; };
    for (const Size size : {Size{1920, 1080, 1.0f}, Size{1280, 720, 1.0f}, Size{1920, 1080, 2.0f}, Size{2560, 1440, 1.5f}}) {
        for (const std::vector<std::wstring>& tracks : {std::vector<std::wstring>{}, {L"Desktop", L"Mic"},
                                                        {L"Game", L"Mic", L"A chat app with a long name"}}) {
            CAPTURE(size.w);
            CAPTURE(size.dpi);
            CAPTURE(tracks.size());
            OverlayHost host;
            REQUIRE(host.StartHeadless(size.w, size.h, size.dpi, nullptr));
            host.SwitchScreen(ActiveScreen::Clips);
            ClipsScreen* clips = host.GetClipsScreen();
            REQUIRE(clips);
            for (int i = 0; i < 500 && clips->ClipCount() == 0; ++i) {  // the list comes from a worker
                MSG m;
                while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
                Sleep(10);
            }
            REQUIRE(clips->ClipCount() >= 1);
            clips->OpenClipForTest(0);
            clips->SetPlayingForTest(true);
            clips->SetTracksForTest(tracks);
            const double dur = clips->EditNowForTest().out;
            REQUIRE(dur > 1.0);
            const std::vector<bool> all(tracks.size(), true);
            clips->EditForTest(0.0, dur, all);
            host.RenderForDriver();
            ButtonControl& reset = clips->ResetButtonForTest();
            const auto mid = Point{(reset.bounds.left + reset.bounds.right) / 2, (reset.bounds.top + reset.bounds.bottom) / 2};
            CHECK_FALSE(reset.visible);
            CHECK(clips->CursorAt(mid) == CursorKind::Arrow);

            const std::vector<Rect> row = clips->RowForTest();
            const auto overlap = [](const Rect& a, const Rect& b) {
                return a.left < b.right && b.left < a.right && a.top < b.bottom && b.top < a.bottom;
            };
            const bool speed = row[2].right <= row[3].left;
            for (size_t i = 0; i < row.size(); ++i)
                for (size_t j = i + 1; j < row.size(); ++j)
                    if (speed || (i != 2 && j != 2)) CHECK_FALSE(overlap(row[i], row[j]));  // speed gives way
            CHECK(row.back().bottom <= clips->TimelineForTest().bottom + 80.0f * size.dpi);
            CHECK(clips->VideoRectForTest().bottom > clips->VideoRectForTest().top + 100.0f);

            const auto same = [&] {
                host.RenderForDriver();
                const std::vector<Rect> now = clips->RowForTest();
                REQUIRE(now.size() == row.size());
                for (size_t i = 0; i < row.size(); ++i) CHECK(memcmp(&now[i], &row[i], sizeof(row[i])) == 0);
            };
            clips->EditForTest(0.5, dur, all);
            same();
            CHECK(reset.visible);
            reset.on_click();
            same();
            CHECK(!reset.visible);
            for (size_t i = 0; i < tracks.size(); ++i) {
                std::vector<bool> on = all;
                on[i] = false;
                clips->EditForTest(0.0, dur, on);
                same();
            }
            if (!tracks.empty()) {
                clips->EditForTest(0.0, dur, std::vector<bool>(tracks.size(), false));
                same();
            }
            clips->EditForTest(0.0, dur, all);
            host.SwitchScreen(ActiveScreen::Home);
        }
    }
}

TEST_CASE("clips: an add-on that needs a setting links to it, and Back returns to the clip") {
    const std::wstring folder = ombra::Instance().data_dir + L"\\clips";
    CreateDirectoryW(folder.c_str(), nullptr);
    const ombra::test::H264Fixture& fx = ombra::test::StandardFixture();
    std::vector<ombra::MuxAu> aus;
    for (size_t i = 0; i < 30; ++i) aus.push_back({fx.aus[i].annexb, fx.aus[i].idr, i});
    REQUIRE(ombra::MuxWriteMp4(folder + L"\\Desktop 2026-10-19 10-00-00.mp4", fx.sps_pps, fx.width, fx.height, fx.fps, aus));
    REQUIRE(ombra::MuxWriteMp4(folder + L"\\Desktop 2026-10-19 11-00-00.mp4", fx.sps_pps, fx.width, fx.height, fx.fps, aus));
    OverlayHost host;
    REQUIRE(host.StartHeadless(1920, 1080, 1.0f, nullptr));
    host.SwitchScreen(ActiveScreen::Clips);
    ClipsScreen* clips = host.GetClipsScreen();
    const auto wait = [](const std::function<bool()>& done) {  // the list comes from a worker
        for (int i = 0; i < 500 && !done(); ++i) {
            MSG m;
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
            Sleep(10);
        }
        return done();
    };
    REQUIRE(wait([&] { return clips->ClipCount() >= 2; }));
    clips->OpenClipForTest(1);
    const std::wstring open = clips->OpenPathForTest();
    clips->SetAddonActionsForTest({{"a.blur", L"Motion blur", {{"blur", L"Blur motion"}}, "ready"},
                                   {"clip-uploader", L"Clip uploader", {{"up", L"Upload"}}, "needs_setting"},
                                   {"a.off", L"Off", {{"go", L"Go"}}, "off"}});
    host.RenderForDriver();
    const std::vector<ButtonControl*> buttons = clips->AddonButtonsForTest();
    REQUIRE(buttons.size() == 3);
    CHECK(buttons[0]->visible);
    CHECK_FALSE(buttons[1]->visible);
    CHECK_FALSE(buttons[2]->visible);
    CHECK_FALSE(clips->AddonSettingForTest(0).visible);
    CHECK_FALSE(clips->AddonSettingForTest(2).visible);
    REQUIRE(clips->AddonSettingForTest(1).visible);

    clips->AddonSettingForTest(1).on_click();
    CHECK(host.ActiveScreenForTest() == ActiveScreen::Settings);
    SettingsScreen* settings = host.GetSettingsScreen();
    settings->SeedAddonsForSnapshot();  // the list, in after the page
    host.RenderForDriver();
    CHECK(settings->OpenAddonPageForTest() == "clip-uploader");
    const auto focused = [&] {
        for (const Control* c : settings->KeyStopsForTest())
            if (c->focused) return c->id;
        return std::string();
    };
    CHECK(focused() == "addon:clip-uploader:channel_key");

    host.WindowForTest().Dispatch(WM_KEYDOWN, VK_ESCAPE, 0);  // out of the field
    CHECK(host.ActiveScreenForTest() == ActiveScreen::Settings);
    host.WindowForTest().Dispatch(WM_KEYDOWN, VK_ESCAPE, 0);
    CHECK(host.ActiveScreenForTest() == ActiveScreen::Clips);
    CHECK(wait([&] { return clips->OpenPathForTest() == open; }));
    // Again with the list already in, and a key that acts on the clip, not on the header's Back.
    host.WindowForTest().Dispatch(WM_KEYDOWN, VK_SPACE, 0);
    CHECK(clips->OpenPathForTest() == open);
    host.OpenAddonSetting("clip-uploader", open);
    CHECK(settings->OpenAddonPageForTest() == "clip-uploader");
    CHECK(focused() == "addon:clip-uploader:channel_key");
    host.SwitchScreen(ActiveScreen::Home);
}

TEST_CASE("clips: add-ons in the sidebar leave the video its size, and a run moves nothing") {
    const std::wstring folder = ombra::Instance().data_dir + L"\\clips";
    CreateDirectoryW(folder.c_str(), nullptr);
    const ombra::test::H264Fixture& fx = ombra::test::StandardFixture();
    std::vector<ombra::MuxAu> aus;
    for (size_t i = 0; i < 60; ++i) aus.push_back({fx.aus[i].annexb, fx.aus[i].idr, i});
    REQUIRE(ombra::MuxWriteMp4(folder + L"\\Desktop 2026-10-19 10-00-00.mp4", fx.sps_pps, fx.width, fx.height, fx.fps, aus));
    const std::vector<ClipAddonActions> five = {{"a.blur", L"Motion blur", {{"blur", L"Blur motion"}}},
                                                {"a.up", L"Upscale", {{"x2", L"Upscale 2x"}, {"x4", L"A title far too long for the column, and then some more"}}},
                                                {"a.off", L"Off", {{"go", L"Go"}}, "off"},
                                                {"a.gif", L"GIF maker", {{"go", L"Go"}}, "crashed"},
                                                {"a.cap", L"Captions", {{"go", L"Go"}}, "outdated"}};
    struct Size { int w, h; float dpi; };
    for (const Size size : {Size{1920, 1080, 1.0f}, Size{1280, 720, 1.0f}, Size{1920, 1080, 2.0f}, Size{2560, 1440, 1.5f}}) {
        CAPTURE(size.w);
        CAPTURE(size.dpi);
        OverlayHost host;
        REQUIRE(host.StartHeadless(size.w, size.h, size.dpi, nullptr));
        host.SwitchScreen(ActiveScreen::Clips);
        ClipsScreen* clips = host.GetClipsScreen();
        REQUIRE(clips);
        for (int i = 0; i < 500 && clips->ClipCount() == 0; ++i) {  // the list comes from a worker
            MSG m;
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
            Sleep(10);
        }
        REQUIRE(clips->ClipCount() >= 1);
        clips->OpenClipForTest(0);
        clips->SetPlayingForTest(true);
        host.RenderForDriver();
        const Rect bare = clips->VideoRectForTest();
        CHECK(clips->AddonButtonsForTest().empty());

        clips->SetAddonActionsForTest(five);
        host.RenderForDriver();
        const Rect video = clips->VideoRectForTest(), view = clips->AddonViewForTest();
        CHECK(view.right > view.left);
        CHECK(view.left > video.right);
        CHECK(view.bottom > view.top + 100.0f);
        CHECK(view.right <= size.w);
        CHECK(video.right - video.left == bare.right - bare.left);
        CHECK(video.bottom - video.top == bare.bottom - bare.top);
        CHECK(clips->SidebarForTest().bottom == video.bottom);
        const std::vector<Rect> row = clips->RowForTest();
        for (const Rect& r : row) CHECK(r.top >= clips->SidebarForTest().bottom);  // under both, the full width
        for (size_t i = 0; i < row.size(); ++i)
            for (size_t j = i + 1; j < row.size(); ++j)
                if (i != 2 && j != 2)  // speed gives way
                    CHECK_FALSE((row[i].left < row[j].right && row[j].left < row[i].right && row[i].top < row[j].bottom && row[j].top < row[i].bottom));

        std::vector<ButtonControl*> buttons = clips->AddonButtonsForTest();
        REQUIRE(buttons.size() == 6);
        CHECK(buttons[0]->tooltip.empty());
        CHECK_FALSE(buttons[2]->tooltip.empty());
        std::vector<Rect> at;
        for (ButtonControl* b : buttons) at.push_back(b->bounds);
        // Where each add-on's name is drawn.
        const auto names = [&] {
            DrawProbe probe;
            g_draw_probe = &probe;
            host.RenderForDriver();
            g_draw_probe = nullptr;
            std::vector<float> ys;
            for (const DrawnText& d : probe.texts)
                if (d.text == L"Motion blur" || d.text == L"Upscale") ys.push_back((d.rect.top + d.rect.bottom) * 0.5f);
            return ys;
        };
        const std::vector<float> named = names();
        CHECK(named.size() == 2);
        const auto same = [&] {
            CHECK(names() == named);
            CHECK(clips->AddonButtonsForTest() == buttons);  // the same controls: hover stays
            for (size_t i = 0; i < buttons.size(); ++i) CHECK(memcmp(&buttons[i]->bounds, &at[i], sizeof(at[i])) == 0);
            const Rect v = clips->VideoRectForTest();
            CHECK(memcmp(&v, &video, sizeof(v)) == 0);
        };
        ClipAddonRun run;
        run.addon = "a.up";
        run.action = "x2";
        run.path = clips->ClipPathForTest(0);
        clips->SetAddonRunsForTest({run});
        same();
        CHECK_FALSE(buttons[0]->enabled);  // one at a time on a clip
        CHECK(clips->AddonCancelForTest(1).visible);
        CHECK_FALSE(clips->DeleteEnabledForTest());
        run.fraction = 0.4;
        run.text = L"Frame 40 of 100";
        clips->SetAddonRunsForTest({run});
        same();
        run.path = L"C:\\elsewhere.mp4";
        clips->SetAddonRunsForTest({run});
        same();
        CHECK(buttons[0]->enabled);
        CHECK_FALSE(buttons[1]->enabled);
        clips->SetAddonRunsForTest({});
        same();
        CHECK(buttons[1]->enabled);
        CHECK(clips->DeleteEnabledForTest());

        clips->SetFullScreen(true);
        host.RenderForDriver();
        CHECK(clips->FullScreen());
        CHECK(clips->AddonViewForTest().right == 0.0f);
        clips->SetFullScreen(false);
        clips->SetAddonActionsForTest({});
        host.SwitchScreen(ActiveScreen::Home);
    }
}

TEST_CASE("clips: the crop is dragged on the video, a file size offers its format, and both stay out of each other's way") {
    DeleteFileW((ombra::Instance().data_dir + L"\\clip-edits.json").c_str());
    const std::wstring folder = ombra::Instance().data_dir + L"\\clips";
    CreateDirectoryW(folder.c_str(), nullptr);
    const ombra::test::H264Fixture& fx = ombra::test::StandardFixture();
    std::vector<ombra::MuxAu> aus;
    for (size_t i = 0; i < 60; ++i) aus.push_back({fx.aus[i].annexb, fx.aus[i].idr, i});
    REQUIRE(ombra::MuxWriteMp4(folder + L"\\Desktop 2026-10-19 10-00-00.mp4", fx.sps_pps, fx.width, fx.height, fx.fps, aus));
    OverlayHost host;
    REQUIRE(host.StartHeadless(1920, 1080, 1.0f, nullptr));
    host.SwitchScreen(ActiveScreen::Clips);
    ClipsScreen* clips = host.GetClipsScreen();
    REQUIRE(clips);
    for (int i = 0; i < 500 && clips->ClipCount() == 0; ++i) {  // the list comes from a worker
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        Sleep(10);
    }
    REQUIRE(clips->ClipCount() >= 1);
    clips->OpenClipForTest(0);
    clips->SetPlayingForTest(true);
    host.RenderForDriver();
    CHECK_FALSE(clips->SaveButtonForTest().enabled);
    CHECK(clips->CropRectForTest().right == 0.0f);

    clips->ShapeTilesForTest().on_change(2);  // 1:1
    host.RenderForDriver();
    CHECK(clips->SaveButtonForTest().enabled);
    const Rect r = clips->CropRectForTest(), video = clips->VideoRectForTest();
    REQUIRE(r.right > r.left);
    CHECK(std::abs((r.right - r.left) - (r.bottom - r.top)) <= 4.0f);
    const ombra::ClipCrop was = clips->EditNowForTest().crop;
    const Point mid{(r.left + r.right) * 0.5f, (r.top + r.bottom) * 0.5f};
    // Moved whole, as one step to undo.
    CHECK(clips->OnMouseDown(mid));
    clips->OnMouseMove({mid.x + 40.0f, mid.y});
    clips->OnMouseMove({mid.x + 80.0f, mid.y});
    clips->OnMouseUp({mid.x + 80.0f, mid.y});
    CHECK(clips->EditNowForTest().crop.x > was.x);
    CHECK(clips->EditNowForTest().crop.w == was.w);
    clips->UndoForTest();
    CHECK(clips->EditNowForTest().crop == was);
    // By a corner: smaller, the other corner where it was.
    CHECK(clips->OnMouseDown({r.right, r.bottom}));
    clips->OnMouseMove({r.right - 100.0f, r.bottom - 100.0f});
    clips->OnMouseUp({r.right - 100.0f, r.bottom - 100.0f});
    CHECK(clips->EditNowForTest().crop.w < was.w);
    CHECK(clips->EditNowForTest().crop.x == was.x);
    CHECK(clips->EditNowForTest().crop.y == was.y);
    // A press that goes nowhere changes nothing.
    const ombra::ClipCrop kept = clips->EditNowForTest().crop;
    CHECK(clips->OnMouseDown({r.left + 60.0f, r.top + 60.0f}));
    clips->OnMouseUp({r.left + 61.0f, r.top + 60.0f});
    CHECK(clips->EditNowForTest().crop == kept);
    CHECK(clips->VideoRectForTest().right == video.right);

    // The format only where there is a choice of one, and at the same place for either size.
    CHECK_FALSE(clips->FormatForTest().visible);
    clips->SizeTilesForTest().on_change(1);
    host.RenderForDriver();
    CHECK_FALSE(clips->FormatForTest().visible);
    clips->SetCanEncodeAv1(true);
    host.RenderForDriver();
    REQUIRE(clips->FormatForTest().visible);
    CHECK(clips->FormatForTest().selected == 0);  // the clip's own
    const Rect format = clips->FormatForTest().bounds;
    CHECK_FALSE(clips->SizeMbForTest().visible);
    clips->SizeTilesForTest().on_change(2);
    host.RenderForDriver();
    REQUIRE(clips->SizeMbForTest().visible);
    CHECK(clips->FormatForTest().bounds.left == format.left);
    CHECK(clips->FormatForTest().bounds.top == format.top);
    CHECK(clips->SizeMbForTest().bounds.right <= format.left);
    clips->FormatForTest().on_change(1);
    host.RenderForDriver();
    CHECK(clips->FormatForTest().selected == 1);
    clips->SizeTilesForTest().on_change(0);
    host.RenderForDriver();
    CHECK_FALSE(clips->FormatForTest().visible);

    // An untouched clip has nothing to save at full quality, and does for a size.
    clips->ShapeTilesForTest().on_change(0);
    host.RenderForDriver();
    CHECK_FALSE(clips->SaveButtonForTest().enabled);
    CHECK(clips->CopyButtonForTest().enabled);
    clips->SizeTilesForTest().on_change(1);
    host.RenderForDriver();
    CHECK(clips->SaveButtonForTest().enabled);
    clips->CloseClipForTest();
    clips->OpenClipForTest(0);
    CHECK(clips->SizeTilesForTest().selected == 0);  // the size is chosen for each clip

    // A level's slider follows the pointer out of the sidebar, and closing the clip under it keeps the level.
    clips->SetTracksForTest({L"Desktop"});
    host.RenderForDriver();
    const Rect level = clips->LevelForTest(0).bounds;
    const float level_y = (level.top + level.bottom) * 0.5f;
    CHECK(clips->OnMouseDown({(level.left + level.right) * 0.5f, level_y}));
    clips->OnMouseMove({level.right + 300.0f, level_y});
    CHECK(clips->LevelForTest(0).value == clips->LevelForTest(0).max);
    clips->OnMouseMove({level.left + (level.right - level.left) * 0.25f, clips->SidebarForTest().bottom + 200.0f});
    const double quarter = clips->LevelForTest(0).value;
    CHECK(quarter > 0.0);
    CHECK(quarter < 100.0);
    const ombra::ClipEdit held = clips->EditNowForTest();
    clips->CloseClipForTest();
    CHECK_FALSE(clips->LevelForTest(0).pressed);
    ombra::ClipEdits stored;
    stored.Load();
    CHECK(stored.Find(clips->ClipPathForTest(0)) == held);
    DeleteFileW((ombra::Instance().data_dir + L"\\clip-edits.json").c_str());
}

TEST_CASE("clips: previous and next follow the grid's order and filter, also in full screen") {
    const std::wstring folder = ombra::Instance().data_dir + L"\\clips";
    CreateDirectoryW(folder.c_str(), nullptr);
    const ombra::test::H264Fixture& fx = ombra::test::StandardFixture();
    std::vector<ombra::MuxAu> aus;
    for (size_t i = 0; i < 60; ++i) aus.push_back({fx.aus[i].annexb, fx.aus[i].idr, i});
    for (const wchar_t* name : {L"\\Alpha 2026-10-19 10-00-00.mp4", L"\\Alpha 2026-10-19 11-00-00.mp4", L"\\Beta 2026-10-19 12-00-00.mp4",
                                L"\\Alpha 2026-10-19 13-00-00.mp4"})
        REQUIRE(ombra::MuxWriteMp4(folder + name, fx.sps_pps, fx.width, fx.height, fx.fps, aus));

    OverlayHost host;
    REQUIRE(host.StartHeadless(1280, 720, 1.0f, nullptr));
    host.SwitchScreen(ActiveScreen::Clips);
    ClipsScreen* clips = host.GetClipsScreen();
    REQUIRE(clips);
    for (int i = 0; i < 500 && clips->ClipCount() == 0; ++i) {  // the list comes from a worker
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        Sleep(10);
    }
    const std::vector<int> order = clips->VisibleForTest();
    const int n = static_cast<int>(order.size());
    REQUIRE(n >= 4);
    const auto key = [&](WPARAM vk) { host.WindowForTest().Dispatch(WM_KEYDOWN, vk, 0); };

    // Shift+F10 opens the menu of the clip under the pointer; F10 alone doesn't.
    host.RenderForDriver();
    for (int y = 100; y < 700 && !host.PopupOpen(); y += 50) {
        host.WindowForTest().Dispatch(WM_MOUSEMOVE, 0, MAKELPARAM(400, y));
        host.WindowForTest().Dispatch(WM_SYSKEYDOWN, VK_F10, 0);
        REQUIRE_FALSE(host.PopupOpen());
        HoldShift(true);
        host.WindowForTest().Dispatch(WM_SYSKEYDOWN, VK_F10, 0);
        HoldShift(false);
    }
    CHECK(host.PopupOpen());
    key(VK_ESCAPE);
    CHECK_FALSE(host.PopupOpen());

    clips->OpenClipForTest(order[0]);
    CHECK(clips->PlaceForTest() == std::pair{0, n});
    key(VK_PRIOR);  // nothing before the first
    CHECK(clips->SelectedForTest() == order[0]);
    for (int i = 1; i < n; ++i) {
        host.RenderForDriver();
        const Rect r = clips->NextClipForTest();
        const LPARAM at = MAKELPARAM(static_cast<int>((r.left + r.right) / 2), static_cast<int>((r.top + r.bottom) / 2));
        host.WindowForTest().Dispatch(WM_MOUSEMOVE, 0, at);
        host.WindowForTest().Dispatch(WM_LBUTTONDOWN, MK_LBUTTON, at);
        host.WindowForTest().Dispatch(WM_LBUTTONUP, 0, at);
        CHECK(clips->SelectedForTest() == order[i]);
        CHECK(clips->PlaceForTest() == std::pair{i, n});
    }
    key(VK_NEXT);  // nor after the last
    CHECK(clips->SelectedForTest() == order[n - 1]);
    host.WindowForTest().Dispatch(WM_KEYDOWN, VK_PRIOR, LPARAM{1} << 30);  // a held key's repeat
    CHECK(clips->SelectedForTest() == order[n - 1]);

    // Full screen stays, and an edit stays with its clip.
    clips->SetPlayingForTest(true);
    key('F');
    REQUIRE(clips->FullScreen());
    key(VK_PRIOR);
    CHECK(clips->FullScreen());
    CHECK(clips->SelectedForTest() == order[n - 2]);

    // One an add-on works on opens; one a trim holds is passed over.
    {
        ClipAddonRun run;
        run.addon = "a.blur";
        run.path = clips->ClipPathForTest(order[n - 3]);
        const ombra::ClipBusyLock busy(run.path);
        clips->SetAddonRunsForTest({run});
        key(VK_PRIOR);
        CHECK(clips->SelectedForTest() == order[n - 3]);
        CHECK(clips->FullScreen());
        clips->SetAddonRunsForTest({});
        key(VK_NEXT);
        CHECK(clips->SelectedForTest() == order[n - 2]);
    }
    {
        const ombra::ClipBusyLock busy(clips->ClipPathForTest(order[n - 3]));
        key(VK_PRIOR);
        CHECK(clips->SelectedForTest() == order[n - 4]);
        CHECK(clips->FullScreen());
    }
}

TEST_CASE("clips: full screen covers the header, goes back a step at a time, and clears the picture at rest") {
    const std::wstring folder = ombra::Instance().data_dir + L"\\clips";
    CreateDirectoryW(folder.c_str(), nullptr);
    const ombra::test::H264Fixture& fx = ombra::test::StandardFixture();
    std::vector<ombra::MuxAu> aus;
    for (size_t i = 0; i < 60; ++i) aus.push_back({fx.aus[i].annexb, fx.aus[i].idr, i});
    REQUIRE(ombra::MuxWriteMp4(folder + L"\\Desktop 2026-10-19 10-00-00.mp4", fx.sps_pps, fx.width, fx.height, fx.fps, aus));

    static double now;
    now = 10000.0;
    motion::SetClockForTest([] { return now; });
    struct Clock { ~Clock() { motion::SetClockForTest(nullptr); } } restore;

    OverlayHost host;
    REQUIRE(host.StartHeadless(1280, 720, 1.0f, nullptr));
    host.SwitchScreen(ActiveScreen::Clips);
    ClipsScreen* clips = host.GetClipsScreen();
    REQUIRE(clips);
    for (int i = 0; i < 500 && clips->ClipCount() == 0; ++i) {  // the list comes from a worker
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        Sleep(10);
    }
    REQUIRE(clips->ClipCount() >= 1);
    clips->OpenClipForTest(0);
    REQUIRE(clips->PlayerOpen());
    clips->SetPlayingForTest(true);
    host.RenderForDriver();

    const auto at = [](Point p) { return MAKELPARAM(static_cast<int>(p.x), static_cast<int>(p.y)); };
    const auto mid = [](const Rect& r) { return Point{(r.left + r.right) / 2, (r.top + r.bottom) / 2}; };
    const auto move = [&](Point p) { host.WindowForTest().Dispatch(WM_MOUSEMOVE, 0, at(p)); };
    const auto click = [&](Point p) {
        move(p);
        host.WindowForTest().Dispatch(WM_LBUTTONDOWN, MK_LBUTTON, at(p));
        host.WindowForTest().Dispatch(WM_LBUTTONUP, 0, at(p));
    };
    const Point back = mid(host.HeaderButtonBounds(false));
    const Point video = mid(clips->VideoRectForTest());

    // The rim around the full-screen button isn't the video.
    const Rect box = clips->FullButtonBoxForTest();
    click(Point{box.left + 1.0f, (box.top + box.bottom) / 2});
    CHECK(clips->PlayingForTest());
    CHECK_FALSE(clips->FullScreen());

    // A double-click changes the size and leaves the clip playing; one click only pauses it.
    click(video);
    CHECK_FALSE(clips->PlayingForTest());
    CHECK_FALSE(clips->FullScreen());
    now += 100;
    click(video);
    CHECK(clips->PlayingForTest());
    REQUIRE(clips->FullScreen());
    now += 100;
    click(video);  // a third press is a click of its own
    CHECK(clips->FullScreen());
    CHECK_FALSE(clips->PlayingForTest());
    now += 5000;
    click(video);
    CHECK(clips->FullScreen());
    CHECK(clips->PlayingForTest());

    host.RenderForDriver();
    const Rect all = clips->VideoRectForTest();
    CHECK(all.left == 0.0f);
    CHECK(all.top == 0.0f);
    CHECK(all.right == 1280.0f);
    CHECK(all.bottom == 720.0f);

    // The header isn't there: a press where Back was is a press on the video.
    click(back);
    CHECK(clips->PlayerOpen());
    CHECK(clips->FullScreen());
    CHECK_FALSE(clips->PlayingForTest());
    now += 5000;
    clips->OnFrameTimer();
    CHECK_FALSE(clips->PointerHidden());  // paused, the bar stays
    click(back);
    REQUIRE(clips->PlayingForTest());

    // At rest the bar and the pointer go; a move that moves nothing doesn't bring them back.
    now += 1900;
    clips->OnFrameTimer();
    CHECK_FALSE(clips->PointerHidden());
    now += 200;
    CHECK(clips->OnFrameTimer());
    CHECK(clips->PointerHidden());
    move(back);
    CHECK(clips->PointerHidden());
    CHECK(host.CursorForTest() == CursorKind::Hidden);
    move(Point{back.x - 5.0f, back.y});
    CHECK_FALSE(clips->PointerHidden());
    CHECK(host.CursorForTest() == CursorKind::Arrow);

    // Over the bar it stays.
    host.RenderForDriver();
    move(mid(clips->BarRectForTest()));
    now += 9000;
    clips->OnFrameTimer();
    CHECK_FALSE(clips->PointerHidden());

    // The volume's slider opens above the bar, and holds it up all the same.
    const VolumeControl& volume = clips->VolumeForTest();
    const Point speaker = mid(volume.bounds);
    move(speaker);
    REQUIRE(volume.Shown());
    const Point slider{speaker.x, clips->BarRectForTest().top - 10.0f};
    move(slider);
    REQUIRE(volume.Shown());
    now += 9000;
    clips->OnFrameTimer();
    CHECK_FALSE(clips->PointerHidden());
    // Held, neither key moves it away or changes its level.
    host.WindowForTest().Dispatch(WM_LBUTTONDOWN, MK_LBUTTON, at(slider));
    const double level = volume.value;
    CHECK(level < 1.0);
    host.WindowForTest().Dispatch(WM_KEYDOWN, 'F', 0);
    host.WindowForTest().Dispatch(WM_KEYDOWN, VK_ESCAPE, 0);
    CHECK(clips->FullScreen());
    CHECK(volume.value == level);
    host.WindowForTest().Dispatch(WM_LBUTTONUP, 0, at(slider));

    // Gone to another monitor, the pointer holds nothing up; a hidden control takes no press.
    host.WindowForTest().Dispatch(WM_MOUSELEAVE, 0, 0);
    CHECK_FALSE(volume.Shown());
    now += 2100;
    clips->OnFrameTimer();
    REQUIRE(clips->PointerHidden());
    host.WindowForTest().Dispatch(WM_LBUTTONDOWN, MK_LBUTTON, at(speaker));
    host.WindowForTest().Dispatch(WM_LBUTTONUP, 0, at(speaker));
    CHECK_FALSE(clips->PlayingForTest());  // a press on the video
    now += 5000;
    click(back);
    REQUIRE(clips->PlayingForTest());

    // A result is shown for as long as it lasts, also when it comes with the bar hidden.
    now += 2100;
    clips->OnFrameTimer();
    REQUIRE(clips->PointerHidden());
    clips->SetStatusForTest(L"Copied");
    clips->OnFrameTimer();
    CHECK_FALSE(clips->PointerHidden());
    now += 4900;
    clips->OnFrameTimer();
    CHECK_FALSE(clips->PointerHidden());

    // Held, F changes the size once.
    host.WindowForTest().Dispatch(WM_KEYDOWN, 'F', 1 << 30);
    CHECK(clips->FullScreen());

    // Esc: full screen, then the clip, then the overlay's own.
    host.WindowForTest().Dispatch(WM_KEYDOWN, VK_ESCAPE, 0);
    CHECK_FALSE(clips->FullScreen());
    CHECK(clips->PlayerOpen());
    host.WindowForTest().Dispatch(WM_KEYDOWN, 'F', 0);
    CHECK(clips->FullScreen());
    clips->Leave();
    CHECK_FALSE(clips->FullScreen());
    clips->OpenClipForTest(0);
    CHECK_FALSE(clips->FullScreen());
    host.WindowForTest().Dispatch(WM_KEYDOWN, VK_ESCAPE, 0);
    CHECK_FALSE(clips->PlayerOpen());
}

TEST_CASE("overlay: the header's Back leaves an open clip for the grid, then the grid for Home") {
    const std::wstring folder = ombra::Instance().data_dir + L"\\clips";
    CreateDirectoryW(folder.c_str(), nullptr);
    const ombra::test::H264Fixture& fx = ombra::test::StandardFixture();
    std::vector<ombra::MuxAu> aus;
    for (size_t i = 0; i < 60; ++i) aus.push_back({fx.aus[i].annexb, fx.aus[i].idr, i});
    REQUIRE(ombra::MuxWriteMp4(folder + L"\\Desktop 2026-10-19 10-00-00.mp4", fx.sps_pps, fx.width, fx.height, fx.fps, aus));

    OverlayHost host;
    REQUIRE(host.StartHeadless(1280, 720, 1.0f, nullptr));
    host.SwitchScreen(ActiveScreen::Clips);
    ClipsScreen* clips = host.GetClipsScreen();
    REQUIRE(clips);
    for (int i = 0; i < 500 && clips->ClipCount() == 0; ++i) {  // the list comes from a worker
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        Sleep(10);
    }
    REQUIRE(clips->ClipCount() >= 1);
    clips->OpenClipForTest(0);
    REQUIRE(clips->PlayerOpen());
    const auto press_back = [&] {
        host.RenderForDriver();
        const Rect b = host.HeaderButtonBounds(false);
        const LPARAM at = MAKELPARAM(static_cast<int>((b.left + b.right) / 2), static_cast<int>((b.top + b.bottom) / 2));
        host.WindowForTest().Dispatch(WM_MOUSEMOVE, 0, at);
        host.WindowForTest().Dispatch(WM_LBUTTONDOWN, MK_LBUTTON, at);
        host.WindowForTest().Dispatch(WM_LBUTTONUP, 0, at);
    };
    press_back();
    CHECK_FALSE(clips->PlayerOpen());
    CHECK(host.ActiveScreenForTest() == ActiveScreen::Clips);
    press_back();
    CHECK(host.ActiveScreenForTest() == ActiveScreen::Home);
}

namespace {
void PressKey(OverlayHost& host, UINT vk, bool shift = false) {
    HoldShift(shift);
    host.WindowForTest().Dispatch(WM_KEYDOWN, vk, 0);
    host.WindowForTest().Dispatch(WM_KEYUP, vk, 0);
    HoldShift(false);
}
void ClickAt(OverlayHost& host, const Rect& b) {
    const LPARAM at = MAKELPARAM(static_cast<int>((b.left + b.right) / 2), static_cast<int>((b.top + b.bottom) / 2));
    host.WindowForTest().Dispatch(WM_MOUSEMOVE, 0, at);
    host.WindowForTest().Dispatch(WM_LBUTTONDOWN, MK_LBUTTON, at);
    host.WindowForTest().Dispatch(WM_LBUTTONUP, 0, at);
}
int Rings(OverlayHost& host) {
    int n = host.GetHomeScreen()->FocusedForTest() ? 1 : 0;
    for (const Control* c : host.HeaderStopsForTest()) n += c->focus_visible;
    for (const Control* c : host.GetSettingsScreen()->KeyStopsForTest()) n += c->focus_visible;
    return n;
}
// The ringed control, or null. Never more than one.
Control* Ringed(OverlayHost& host) {
    CHECK(Rings(host) <= 1);
    if (Control* c = host.GetHomeScreen()->FocusedForTest()) return c;
    for (Control* c : host.HeaderStopsForTest())
        if (c->focus_visible) return c;
    for (Control* c : host.GetSettingsScreen()->KeyStopsForTest())
        if (c->focus_visible) return c;
    return nullptr;
}
}  // namespace

TEST_CASE("overlay: Tab goes round each screen and the header, and Shift+Tab back") {
    OverlayHost host;
    REQUIRE(host.StartHeadless(1280, 720, 1.0f, nullptr));
    for (const ActiveScreen screen : {ActiveScreen::Home, ActiveScreen::Settings, ActiveScreen::Clips}) {
        CAPTURE(static_cast<int>(screen));
        host.SwitchScreen(screen);
        host.RenderForDriver();
        CHECK(Rings(host) == 0);
        std::vector<Control*> seen;
        for (int i = 0; i < 200; ++i) {
            PressKey(host, VK_TAB);
            Control* c = Ringed(host);
            REQUIRE(c);
            if (!seen.empty() && c == seen.front()) break;
            CHECK(std::find(seen.begin(), seen.end(), c) == seen.end());
            seen.push_back(c);
        }
        const std::vector<Control*> header = host.HeaderStopsForTest();
        REQUIRE(seen.size() >= header.size());
        CHECK(std::equal(header.begin(), header.end(), seen.end() - static_cast<ptrdiff_t>(header.size())));
        if (screen != ActiveScreen::Clips) CHECK(seen.size() > header.size() + 2);
        for (size_t i = seen.size(); i-- > 0;) {
            PressKey(host, VK_TAB, true);
            CHECK(Ringed(host) == seen[i]);
        }
    }
}

TEST_CASE("overlay: the header's eye shows while an add-on has panels, and turns them off and on") {
    OverlayHost host;
    REQUIRE(host.StartHeadless(1280, 720, 1.0f, nullptr));
    host.RenderForDriver();
    const auto status = [&](const char* json) {
        host.ApplyStatusForTest(ombra::ParseJson(json));
        host.RenderForDriver();
    };
    const size_t without = host.HeaderStopsForTest().size();
    CHECK(host.HudBounds().right == 0);
    status(R"({"panels":{"on":true}})");
    CHECK(host.HudOnForTest() == true);
    CHECK(host.HeaderStopsForTest().size() == without + 2);
    CHECK(host.HudBounds().right <= host.HudEditBounds().left);
    CHECK(host.HudEditBounds().right < host.BellBounds().left);
    ClickAt(host, host.HudBounds());
    CHECK(host.HudOnForTest() == false);
    ClickAt(host, host.HudBounds());
    CHECK(host.HudOnForTest() == true);
    host.SwitchScreen(ActiveScreen::Settings);
    host.RenderForDriver();
    CHECK(host.HudBounds().right == 0);
    host.SwitchScreen(ActiveScreen::Home);
    status(R"({"panels":null})");
    CHECK_FALSE(host.HudOnForTest().has_value());
    CHECK(host.HeaderStopsForTest().size() == without + 1);  // the notifications can still be arranged
    CHECK(host.HudBounds().right == 0);
    CHECK(host.HudEditBounds().right > 0);
    CHECK(host.HudEditBounds().right < host.BellBounds().left);
}

TEST_CASE("overlay: Space and Enter act on Home and the header only where Tab put the ring") {
    OverlayHost host;
    REQUIRE(host.StartHeadless(1280, 720, 1.0f, nullptr));
    HomeScreen* home = host.GetHomeScreen();
    // A clicked button keeps no ring: Space after the click doesn't press it again.
    ClickAt(host, host.HeaderButtonBounds(false));
    CHECK(host.ActiveScreenForTest() == ActiveScreen::Settings);
    CHECK(Rings(host) == 0);
    host.RenderForDriver();
    ClickAt(host, host.HeaderButtonBounds(false));
    REQUIRE(host.ActiveScreenForTest() == ActiveScreen::Home);
    host.RenderForDriver();
    PressKey(host, VK_SPACE);
    CHECK(host.ActiveScreenForTest() == ActiveScreen::Home);

    // Keys open Settings with the ring on its first stop, and bring it back to the gear.
    const auto tab_to = [&](const auto& is) {
        for (int i = 0; i < 100; ++i) {
            PressKey(host, VK_TAB);
            Control* c = Ringed(host);
            if (c && is(c)) return true;
        }
        return false;
    };
    const auto at = [&](const Rect& b) {
        return [b](const Control* c) { return c->bounds.left == b.left && c->bounds.top == b.top; };
    };
    REQUIRE(tab_to(at(host.HeaderButtonBounds(false))));
    PressKey(host, VK_RETURN);
    REQUIRE(host.ActiveScreenForTest() == ActiveScreen::Settings);
    host.RenderForDriver();
    CHECK(Ringed(host) == host.GetSettingsScreen()->KeyStopsForTest().front());
    REQUIRE(tab_to(at(host.HeaderButtonBounds(false))));
    PressKey(host, VK_SPACE);
    REQUIRE(host.ActiveScreenForTest() == ActiveScreen::Home);
    host.RenderForDriver();
    REQUIRE(Ringed(host));
    CHECK(at(host.HeaderButtonBounds(false))(Ringed(host)));

    // Clips and back: on Back, then on the tile.
    REQUIRE(tab_to(at(home->OpenRecordingsCardBoundsForTest())));
    PressKey(host, VK_RETURN);
    REQUIRE(host.ActiveScreenForTest() == ActiveScreen::Clips);
    host.RenderForDriver();
    REQUIRE(Ringed(host));
    CHECK(at(host.HeaderButtonBounds(false))(Ringed(host)));
    PressKey(host, VK_RETURN);
    REQUIRE(host.ActiveScreenForTest() == ActiveScreen::Home);
    host.RenderForDriver();
    CHECK(home->FocusedForTest() != nullptr);
    CHECK(at(home->OpenRecordingsCardBoundsForTest())(Ringed(host)));

    // A press anywhere takes the ring away.
    ClickAt(host, Rect{2, 2, 4, 4});
    CHECK(Rings(host) == 0);
}

TEST_CASE("overlay: the setup has no Tab order") {
    OverlayHost host;
    REQUIRE(host.StartHeadless(1280, 720, 1.0f, nullptr));
    host.SwitchScreen(ActiveScreen::Setup);
    REQUIRE(host.ActiveScreenForTest() == ActiveScreen::Setup);
    PressKey(host, VK_TAB);
    CHECK(Rings(host) == 0);
    PressKey(host, VK_RETURN);
    CHECK(host.ActiveScreenForTest() == ActiveScreen::Setup);
}

TEST_CASE("ui: the keys stay on an app recording's button when one before it ends") {
    HeadlessDraw h(900, 200);
    REQUIRE(h.ok);
    FakeScreenHost host;
    REQUIRE(host.GetTheme().InitFonts());
    RecordingPillsControl pills;
    using Entry = RecordingPillsControl::Entry;
    const Entry a{1, L"One", L"", L"0:01"}, b{2, L"Two", L"", L"0:02"};
    pills.SetEntries({a, b});
    pills.Place(0, 900, 50, host.GetTheme(), 1.0f);
    std::vector<Control*> stops;
    pills.AppendStops(stops);
    REQUIRE(stops.size() == 2);
    stops[1]->focused = stops[1]->focus_visible = true;
    uint64_t stopped = 0;
    pills.on_stop = [&](const Entry& e) { stopped = e.id; };
    pills.SetEntries({b});
    pills.Place(0, 900, 50, host.GetTheme(), 1.0f);
    stops.clear();
    pills.AppendStops(stops);
    REQUIRE(stops.size() == 1);
    CHECK(stops[0]->focus_visible);
    stops[0]->OnKeyDown(VK_SPACE);
    CHECK(stopped == 2);
    pills.Place(0, 20, 50, host.GetTheme(), 1.0f);  // no room: folded away, it gives up the keys
    CHECK_FALSE(stops[0]->focused);
    stops[0]->focused = true;
    pills.SetEntries({a});  // its recording ended
    pills.Place(0, 900, 50, host.GetTheme(), 1.0f);
    CHECK_FALSE(stops[0]->focused);
}

TEST_CASE("overlay: back from an external window it is topmost again and checks once") {
    OverlayHost host;
    REQUIRE(host.StartHeadless(1280, 720, 1.0f, nullptr));
    host.RenderForDriver();
    const auto topmost = [&] { return (GetWindowLongW(static_cast<HWND>(host.OwnerWindow()), GWL_EXSTYLE) & WS_EX_TOPMOST) != 0; };
    const bool was_topmost = topmost();
    const LPARAM empty = MAKELPARAM(5, 700);
    int back = 0;
    host.OpenExternalWindow([] { return true; }, [&] { ++back; });
    host.WindowForTest().Dispatch(WM_KEYDOWN, VK_SHIFT, 0);  // nothing took the foreground yet: not back
    CHECK(back == 0);
    host.WindowForTest().NoteForegroundElsewhere();
    host.WindowForTest().Dispatch(WM_LBUTTONDOWN, MK_LBUTTON, empty);
    host.WindowForTest().Dispatch(WM_LBUTTONUP, 0, empty);
    CHECK(back == 1);
    CHECK(topmost() == was_topmost);
    host.WindowForTest().NoteForegroundElsewhere();
    host.WindowForTest().Dispatch(WM_KEYDOWN, VK_SHIFT, 0);
    CHECK(back == 1);  // once per open

    // It didn't open: nothing to come back from, so no check later.
    host.OpenExternalWindow([] { return false; }, [&] { ++back; });
    CHECK(topmost() == was_topmost);
    host.WindowForTest().NoteForegroundElsewhere();
    host.WindowForTest().Dispatch(WM_KEYDOWN, VK_SHIFT, 0);
    CHECK(back == 1);

    // Closed while away: nothing runs after the window is gone.
    host.OpenExternalWindow([] { return true; }, [&] { ++back; });
    host.WindowForTest().NoteForegroundElsewhere();
    host.CloseOverlay();
    CHECK(back == 1);
}

TEST_CASE("overlay: a lost graphics device closes the overlay") {
    OverlayHost host;
    REQUIRE(host.StartHeadless(1280, 720, 1.0f, nullptr));
    host.RenderForDriver();
    PumpHostMessages(20);
    REQUIRE(host.HeadlessOpen());
    host.WindowForTest().ForceFrameResultForTest(DXGI_ERROR_DEVICE_REMOVED);
    host.RenderForDriver();
    PumpHostMessages(50);
    CHECK_FALSE(host.HeadlessOpen());
}

TEST_CASE("overlay: losing the mouse mid-press ends the press") {
    OverlayHost host;
    REQUIRE(host.StartHeadless(1280, 720, 1.0f, nullptr));
    host.RenderForDriver();
    const LPARAM empty = MAKELPARAM(5, 700);
    host.WindowForTest().Dispatch(WM_LBUTTONDOWN, MK_LBUTTON, empty);
    CHECK(host.MousePressedForTest());
    host.WindowForTest().Dispatch(WM_CAPTURECHANGED, 0, 0);
    CHECK_FALSE(host.MousePressedForTest());
    host.WindowForTest().Dispatch(WM_LBUTTONDOWN, MK_LBUTTON, empty);
    host.WindowForTest().Dispatch(WM_LBUTTONUP, 0, empty);
    CHECK_FALSE(host.MousePressedForTest());
}

TEST_CASE("overlay: a press the overlay closed under is over when it opens again") {
    OverlayHost host;
    REQUIRE(host.StartHeadless(1280, 720, 1.0f, nullptr));
    host.RenderForDriver();
    host.WindowForTest().Dispatch(WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(5, 700));
    REQUIRE(host.MousePressedForTest());
    host.WindowForTest().Dispatch(WM_KEYDOWN, VK_ESCAPE, 0);
    REQUIRE_FALSE(host.HeadlessOpen());
    REQUIRE(host.StartHeadless(1280, 720, 1.0f, nullptr));
    CHECK_FALSE(host.MousePressedForTest());
}

TEST_CASE("overlay: going Home with the engine stalled neither blocks the UI nor keeps claiming ready") {
    PipeClient client;  // no engine at this instance's pipe: every request ends with no reply
    OverlayHost host;
    REQUIRE(host.StartHeadless(1280, 720, 1.0f, &client));
    host.SwitchScreen(ActiveScreen::Settings);
    const ULONGLONG before = GetTickCount64();
    host.SwitchScreen(ActiveScreen::Home);
    CHECK(GetTickCount64() - before < 500);  // a request here would wait out its 1.5 s connect
    REQUIRE(host.GetHomeScreen());
    for (int i = 0; i < 100 && host.GetHomeScreen()->ReplayDetailForTest() != L"Not responding"; ++i)
        PumpHostMessages(50);
    CHECK(host.GetHomeScreen()->ReplayDetailForTest() == L"Not responding");
}

namespace {
// An engine at this instance's pipe that answers every message `delay_ms` late, or never (< 0).
class SlowEngine {
public:
    explicit SlowEngine(int delay_ms) : delay_ms_(delay_ms) {
        for (int i = 0; i < 4; ++i) threads_.emplace_back([this] { Serve(); });
    }
    // Every instance gone before this returns: a later test expects no engine at this pipe.
    ~SlowEngine() {
        stop_ = true;
        for (auto& t : threads_) {
            while (WaitForSingleObject(t.native_handle(), 10) == WAIT_TIMEOUT) CancelSynchronousIo(t.native_handle());
            t.join();
        }
    }

    std::vector<bool> PanelsSet() {  // each `ui.panels` it was sent, in order
        std::lock_guard<std::mutex> lock(mutex_);
        return panels_;
    }

private:
    void Serve() {
        HANDLE pipe = CreateNamedPipeW(ombra::Instance().pipe_name.c_str(), PIPE_ACCESS_DUPLEX,
                                       PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, PIPE_UNLIMITED_INSTANCES,
                                       4096, 4096, 0, nullptr);
        if (pipe == INVALID_HANDLE_VALUE) return;
        while (!stop_) {  // a client at a time, as long as this lasts: the overlay's status polls keep coming
            ConnectNamedPipe(pipe, nullptr);
            std::string line;
            char c = 0;
            DWORD n = 0;
            while (!stop_ && ReadFile(pipe, &c, 1, &n, nullptr) && n == 1) {
                if (c != '\n') {
                    line += c;
                    continue;
                }
                if (delay_ms_ < 0) continue;
                Sleep(static_cast<DWORD>(delay_ms_));
                const ombra::JsonValue req = ombra::ParseJson(line);
                line.clear();
                ombra::JsonValue resp = ombra::JsonValue::MakeObject();
                if (const auto* id = req.Find("id")) resp.Set("id", *id);
                resp.Set("ok", ombra::JsonValue::MakeBool(true));
                if (const auto* config = req.Find("config"))
                    if (const auto* panels = config->Find("ui.panels")) {
                        std::lock_guard<std::mutex> lock(mutex_);
                        panels_.push_back(panels->b);
                    }
                if (const auto* type = req.Find("type"); type && type->str == "get_config") {
                    ombra::JsonValue config = ombra::JsonValue::MakeObject();
                    config.Set("buffer.seconds", ombra::JsonValue::MakeNum(30));
                    resp.Set("config", std::move(config));
                }
                const std::string out = ombra::WriteJsonCompact(resp) + "\n";
                DWORD written = 0;
                WriteFile(pipe, out.data(), static_cast<DWORD>(out.size()), &written, nullptr);
            }
            DisconnectNamedPipe(pipe);
        }
        CloseHandle(pipe);
    }
    int delay_ms_;
    std::mutex mutex_;
    std::vector<bool> panels_;
    std::atomic<bool> stop_{false};
    std::vector<std::thread> threads_;
};
}  // namespace

TEST_CASE("pipe client: a startup wait lasts while the engine lives and ends when it exits") {
    PipeClient client;
    ULONGLONG  before = GetTickCount64();
    int        asked  = 0;
    CHECK_FALSE(client.Connect(5000, [&] { return ++asked < 3; }));  // no engine: exits on the 3rd ask
    CHECK(GetTickCount64() - before < 1000);
    CHECK(asked == 3);

    std::optional<SlowEngine> engine;
    std::thread late([&] { Sleep(400); engine.emplace(0); });  // starts listening after a while
    before = GetTickCount64();
    CHECK(client.Connect(5000, [] { return true; }));
    CHECK(GetTickCount64() - before >= 300);
    late.join();
    client.Close();
}

TEST_CASE("overlay: opening on a stalled engine doesn't block, says so, and fills in if it answers") {
    SlowEngine engine(150);  // 4 round trips (hello + 3 requests) at 150 ms: past the grace, then answered
    Sleep(50);
    PipeClient client;
    REQUIRE(client.Connect(1000));
    OverlayHost host;
    const ULONGLONG before = GetTickCount64();
    REQUIRE(host.StartHeadless(1280, 720, 1.0f, &client));
    CHECK(GetTickCount64() - before < 1000);  // three blocking requests took 450 ms+ on a good day, 9 s stalled
    REQUIRE(host.GetHomeScreen());
    CHECK(host.GetHomeScreen()->ReplayDetailForTest() == L"Not responding");
    for (int i = 0; i < 100 && host.GetHomeScreen()->ReplayDetailForTest() == L"Not responding"; ++i)
        PumpHostMessages(50);
    CHECK(host.GetHomeScreen()->ReplayDetailForTest() == L"Last 30 s ready");
}

TEST_CASE("overlay: the last click on the eye reaches the engine when the overlay closes at once") {
    for (const int clicks : {1, 2, 3}) {
        CAPTURE(clicks);
        SlowEngine engine(150);
        Sleep(50);
        PipeClient client;
        REQUIRE(client.Connect(1000));
        {
            OverlayHost host;
            REQUIRE(host.StartHeadless(1280, 720, 1.0f, &client));
            host.ApplyStatusForTest(ombra::ParseJson(R"({"panels":{"on":true}})"));
            host.RenderForDriver();
            for (int i = 0; i < clicks; ++i) ClickAt(host, host.HudBounds());
            CHECK(host.HudOnForTest() == (clicks % 2 == 0));
        }
        CHECK(engine.PanelsSet() == (clicks == 2 ? std::vector<bool>{false, true} : std::vector<bool>{false}));
    }
}

TEST_CASE("overlay: a healthy engine's answers are in the first frame, the setup's too") {
    SlowEngine engine(0);
    Sleep(50);
    PipeClient client;
    REQUIRE(client.Connect(1000));
    OverlayHost host;
    REQUIRE(host.StartHeadless(1280, 720, 1.0f, &client));
    REQUIRE(host.GetHomeScreen());
    CHECK(host.GetHomeScreen()->ReplayDetailForTest() == L"Last 30 s ready");
    host.SwitchScreen(ActiveScreen::Setup);
    CHECK(host.ActiveScreenForTest() == ActiveScreen::Setup);  // on return, with nothing pumped
}

TEST_CASE("overlay: a setup asked for with the engine silent keeps the UI going and opens when it gives up") {
    SlowEngine engine(-1);
    Sleep(50);
    PipeClient client;
    REQUIRE(client.Connect(1000));
    OverlayHost host;
    REQUIRE(host.StartHeadless(1280, 720, 1.0f, &client));
    const ULONGLONG before = GetTickCount64();
    host.SwitchScreen(ActiveScreen::Setup);
    CHECK(GetTickCount64() - before < 1000);  // was up to 6 s
    CHECK(host.ActiveScreenForTest() == ActiveScreen::Home);
    for (int i = 0; i < 120 && host.ActiveScreenForTest() != ActiveScreen::Setup; ++i) PumpHostMessages(50);
    CHECK(host.ActiveScreenForTest() == ActiveScreen::Setup);
}

TEST_CASE("ui: a sent record says whether it left the PC, and why not in plain words") {
    namespace sr = ombra::sent_records;
    sr::Record r;
    r.kind = sr::Kind::Crash;
    r.summary = "Ombra crashed: access violation";
    r.status = sr::Status::Sent;
    r.result = "HTTP 200";
    SentList::Item it = SentItem(r);
    CHECK(it.title == L"Crash report");
    CHECK(it.status == L"Sent");
    CHECK(it.tone == SettingRow::Tone::Good);
    r.status = sr::Status::Failed;
    r.result = "WinHTTP error 12007";
    CHECK(SentItem(r).status == L"Not sent: no connection");
    CHECK(SentItem(r).tone == SettingRow::Tone::Warning);
    r.result = "HTTP 429";
    CHECK(SentItem(r).status == L"Not sent: too many reports, tried again later");
    r.result = "HTTP 503";
    CHECK(SentItem(r).status == L"Not sent: server error (HTTP 503)");
    r.status = sr::Status::Unconfirmed;
    r.result.clear();
    CHECK(SentItem(r).status == L"Not confirmed");
    r.kind = sr::Kind::DailyUsage;
    r.day = "2026-11-10";
    CHECK(SentItem(r).title == L"Daily usage");
    CHECK(SentItem(r).summary == L"Settings and performance for 2026-11-10");
}

TEST_CASE("ui: a sent record's preview keeps the first lines and never splits a character") {
    bool cut = true;
    CHECK(SentPreview("a\r\nb\r\n", 10, 1000, &cut) == L"a\nb");
    CHECK_FALSE(cut);
    CHECK(SentPreview("1\n2\n3\n4\n", 2, 1000, &cut) == L"1\n2");
    CHECK(cut);
    // A two-byte character; a byte cap of 2 lands inside it.
    CHECK(SentPreview("a\xC3\xA9z", 10, 2, &cut) == L"a");
    CHECK(cut);
}

TEST_CASE("ui: Now words the engine's frame conditions, in their tone") {
    const auto status_with = [](std::vector<JsonValue> list) {
        JsonValue conditions = JsonValue::MakeArray();
        conditions.arr = std::move(list);
        JsonValue status = JsonValue::MakeObject();
        status.Set("conditions", std::move(conditions));
        return status;
    };
    const auto condition = [](const char* kind, const char* severity, double seconds, double dropped_pct) {
        JsonValue c = JsonValue::MakeObject();
        c.Set("kind", JsonValue::MakeStr(kind));
        c.Set("severity", JsonValue::MakeStr(severity));
        c.Set("seconds", JsonValue::MakeNum(seconds));
        c.Set("dropped_pct", JsonValue::MakeNum(dropped_pct));
        return c;
    };
    CHECK(NowItemsFromStatus(JsonValue::MakeObject()).empty());  // an older engine
    CHECK(NowItemsFromStatus(status_with({})).empty());

    auto items = NowItemsFromStatus(status_with({condition("frames_dropped", "warning", 120, 1.583)}));
    REQUIRE(items.size() == 1);
    CHECK(items[0].title == L"Last 2 min: Ombra dropped 2% of frames, so clips may stutter");
    CHECK(items[0].tone == ToastCard::Tone::Warning);
    items = NowItemsFromStatus(status_with({condition("frames_dropped", "danger", 25, 9.1)}));
    REQUIRE(items.size() == 1);
    CHECK(items[0].title == L"Last 25 s: Ombra dropped 9% of frames, so clips may stutter");
    CHECK(items[0].tone == ToastCard::Tone::Danger);

    JsonValue slow = condition("source_fps", "warning", 120, 0);
    slow.Set("sent_fps", JsonValue::MakeNum(47.0));
    slow.Set("fps", JsonValue::MakeNum(60));
    items = NowItemsFromStatus(status_with({slow}));
    REQUIRE(items.size() == 1);
    CHECK(items[0].title == L"Last 2 min: the game sent 47 of 60 fps; Ombra dropped none");
    // A few drops under the warning's 1% aren't "none".
    slow.Set("dropped_pct", JsonValue::MakeNum(0.4));
    slow.Set("seconds", JsonValue::MakeNum(45));
    items = NowItemsFromStatus(status_with({slow}));
    REQUIRE(items.size() == 1);
    CHECK(items[0].title == L"Last 45 s: the game sent 47 of 60 fps");

    // Recording is down, and whether the GPU is why.
    JsonValue down = condition("recording_down", "danger", 180, 0);
    down.Set("cause", JsonValue::MakeStr("gpu"));
    items = NowItemsFromStatus(status_with({down}));
    REQUIRE(items.size() == 1);
    CHECK(items[0].title == L"Not recording");
    CHECK(items[0].detail == L"The GPU stopped responding. Ombra keeps trying to start again.");
    CHECK(items[0].tone == ToastCard::Tone::Danger);
    down.Set("cause", JsonValue::MakeStr("other"));
    items = NowItemsFromStatus(status_with({down}));
    REQUIRE(items.size() == 1);
    CHECK(items[0].detail == L"Capture keeps failing. Ombra keeps trying to start again.");

    // Only some of the displays: which, as a warning.
    down.Set("displays", ombra::DisplaysDownToJson({2, 3, 0, false}));
    items = NowItemsFromStatus(status_with({down}));
    REQUIRE(items.size() == 1);
    CHECK(items[0].title == L"2 of 3 displays aren't recording");
    CHECK(items[0].tone == ToastCard::Tone::Warning);

    // A kind from a newer engine is left out, not shown blank.
    items = NowItemsFromStatus(status_with({condition("something_new", "danger", 60, 0), slow}));
    CHECK(items.size() == 1);
}

TEST_CASE("ui: Now leads with a game in exclusive fullscreen, its How to fix closing the panel") {
    const auto status = [](bool enabled, bool fixed) {
        JsonValue s = JsonValue::MakeObject();
        s.Set("enabled", JsonValue::MakeBool(enabled));
        s.Set("armed", JsonValue::MakeBool(false));
        s.Set("target", JsonValue::MakeStr("game"));
        JsonValue e = JsonValue::MakeObject();
        e.Set("game", JsonValue::MakeStr("Game"));
        e.Set("exe", JsonValue::MakeStr("C:\\Games\\game.exe"));
        e.Set("flag", JsonValue::MakeStr("user"));
        e.Set("fixed", JsonValue::MakeBool(fixed));
        s.Set("exclusive_fullscreen", std::move(e));
        return s;
    };
    CHECK(NowItemsFromStatus(status(false, false)).empty());  // switched off: nothing to fix
    auto items = NowItemsFromStatus(status(true, false));
    REQUIRE(items.size() == 1);
    CHECK(items[0].title == L"Game can't be recorded in this fullscreen mode");
    CHECK(items[0].tone == ToastCard::Tone::Warning);
    CHECK(items[0].primary == NowAction::ExclusiveHowTo);
    items = NowItemsFromStatus(status(true, true));
    REQUIRE(items.size() == 1);
    CHECK(items[0].title == L"Restart Game to record it");
    CHECK(items[0].primary == NowAction::None);  // a restart is all that's left

    // The button sits inside its card, and a click on it closes the panel and reports the action.
    HeadlessDraw h(900, 800);
    REQUIRE(h.ok);
    FakeScreenHost host;
    REQUIRE(host.GetTheme().InitFonts());
    const Theme& theme = host.GetTheme();
    NotificationsPanel panel;
    panel.now = NowItemsFromStatus(status(true, false));
    NowAction got = NowAction::None;
    panel.on_now_action = [&](NowAction a) { got = a; };
    panel.Place(Rect{800, 10, 840, 50}, Rect{0, 0, 900, 800}, theme, 1.0f);
    DrawProbe probe;
    g_draw_probe = &probe;
    h.dc->BeginDraw();
    Canvas canvas = h.Frame();
    panel.Draw(canvas, theme, 1.0f);
    const HRESULT hr = h.dc->EndDraw();
    g_draw_probe = nullptr;
    REQUIRE(SUCCEEDED(hr));
    const DrawnText* button = nullptr;
    for (const auto& d : probe.texts)
        if (d.text == L"How to fix") button = &d;
    REQUIRE(button);
    CHECK(PointIn(panel.bounds, Point{button->rect.left, button->rect.bottom}));
    const Point at{(button->rect.left + button->rect.right) / 2, (button->rect.top + button->rect.bottom) / 2};
    CHECK(panel.CursorAt(at) == CursorKind::Hand);
    CHECK(panel.OnMouseDown(at));
    CHECK(got == NowAction::ExclusiveHowTo);
    CHECK(panel.Closed());
}

TEST_CASE("ui: Tab goes round the Notifications panel, and the keys follow their entry") {
    HeadlessDraw h(900, 800);
    REQUIRE(h.ok);
    FakeScreenHost host;
    REQUIRE(host.GetTheme().InitFonts());
    const Theme& theme = host.GetTheme();
    NotificationsPanel panel;
    NowItem card;
    card.title = L"Slow";
    card.primary = NowAction::UseAutoPreset;
    panel.now = {card};
    const auto entry = [](uint64_t id, NoticeAction action) {
        EarlierItem e;
        e.id = id;
        e.title = L"Entry";
        e.when = L"14:02";
        e.action = action;
        return e;
    };
    for (uint64_t id = 1; id <= 12; ++id) panel.earlier.push_back(entry(id, id == 1 ? NoticeAction::ShowLog : NoticeAction::None));
    panel.earlier_loaded = true;
    std::vector<uint64_t> gone;
    panel.on_dismiss = [&](uint64_t id) { gone.push_back(id); };
    NowAction acted = NowAction::None;
    panel.on_now_action = [&](NowAction a) { acted = a; };
    panel.Place(Rect{800, 10, 840, 50}, Rect{0, 0, 900, 400}, theme, 1.0f);  // short: it scrolls
    const auto tab = [&](bool back = false) {
        HoldShift(back);
        panel.OnKeyDown(VK_TAB);
        HoldShift(false);
        return panel.KeyForTest();
    };
    CHECK(panel.OnKeyDown(VK_RETURN));  // nothing ringed, nothing done
    CHECK_FALSE(panel.Closed());
    const std::wstring now = L"now " + std::to_wstring(static_cast<int>(NowAction::UseAutoPreset));
    CHECK(tab() == now);
    CHECK(tab() == L"clear 0");
    CHECK(tab() == L"dismiss 1");
    CHECK(tab() == L"action 1");
    CHECK(tab() == L"dismiss 2");
    for (int id = 3; id <= 12; ++id) {
        CHECK(tab() == L"dismiss " + std::to_wstring(id));
        const Rect r = panel.KeyRectForTest();
        CHECK(r.top >= panel.bounds.top);
        CHECK(r.bottom <= panel.bounds.bottom);
    }
    CHECK(tab() == now);
    CHECK(tab(true) == L"dismiss 12");

    // Dismissed, the last one hands on to the one before; one in the middle to the next.
    panel.OnKeyDown(VK_RETURN);
    CHECK(gone == std::vector<uint64_t>{12});
    CHECK(panel.KeyForTest() == L"dismiss 11");
    CHECK(tab(true) == L"dismiss 10");
    panel.OnKeyDown(VK_SPACE);
    CHECK(panel.KeyForTest() == L"dismiss 11");

    // Wheeled out of view, Enter brings it back and does nothing else.
    panel.OnMouseWheel(100.0f);
    const size_t held = gone.size();
    panel.OnKeyDown(VK_RETURN);
    CHECK(gone.size() == held);
    CHECK(panel.KeyForTest() == L"dismiss 11");
    CHECK(panel.KeyRectForTest().bottom <= panel.bounds.bottom);

    // A newer entry on top: the keys stay on theirs.
    panel.earlier.insert(panel.earlier.begin(), entry(20, NoticeAction::None));
    panel.Relayout(theme, 1.0f);
    CHECK(panel.KeyForTest() == L"dismiss 11");
    // Theirs gone: no ring, Enter does nothing, and Tab goes on from there.
    panel.earlier.resize(3);
    panel.Relayout(theme, 1.0f);
    CHECK(panel.KeyForTest().empty());
    const size_t before = gone.size();
    panel.OnKeyDown(VK_RETURN);
    CHECK(gone.size() == before);
    CHECK(tab(true) == L"dismiss 2");

    // A press takes the ring away; the card's button closes the panel and acts.
    panel.OnMouseDown(Point{panel.bounds.left + 2, panel.bounds.top + 2});
    CHECK(panel.KeyForTest().empty());
    CHECK(tab() == now);
    panel.OnKeyDown(VK_SPACE);
    CHECK(panel.Closed());
    CHECK(acted == NowAction::UseAutoPreset);
}

TEST_CASE("ui: Add-ons stage settings as a per-add-on diff and switches as addon_set_enabled on Save") {
    struct AddonHost : FakeScreenHost {
        std::vector<JsonValue> switches;
        int lists = 0;
        bool accept = true;
        void RequestAsync(JsonValue req, uint32_t timeout, std::function<void(std::optional<JsonValue>)> cb) override {
            const JsonValue* t = req.Find("type");
            if (t && t->str == "addon_set_enabled") {
                switches.push_back(req);
                JsonValue resp = JsonValue::MakeObject();
                resp.Set("ok", JsonValue::MakeBool(accept));
                if (!accept) resp.Set("error", JsonValue::MakeStr("not now"));
                if (cb) cb(resp);
                return;
            }
            if (t && t->str == "addon_list") { ++lists; return; }  // never answered: keeps the rows
            FakeScreenHost::RequestAsync(std::move(req), timeout, std::move(cb));
        }
    } host;
    SettingsScreen screen(&host);
    JsonValue config = DefaultConfigJson();
    config.Set("addons", ombra::ParseJson(R"({"blur":{"amount":0.5},"sorter":{"by":"game"}})"));
    screen.InitSchema(RealSpecs(), &config);
    const JsonValue reply = ombra::ParseJson(R"({"ok":true,"addons":[
        {"addon":"blur","state":"ready","name":"Blur","settings":[{"id":"amount","type":"number","default":1,"min":0,"max":2,"step":0.1}]},
        {"addon":"sorter","state":"off","name":"Sorter","settings":[{"id":"by","type":"text","default":""}]}]})");
    screen.ApplyAddonsReply(&reply);
    screen.SetActiveRail(kRailAddons);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    // The diff names only what changed; an id missing from the staged object goes out as null.
    const JsonValue saved = *config.Find("addons");
    CHECK(screen.AddonsPatchForTest(saved).obj.empty());
    JsonValue staged = saved;
    staged.Set("blur", ombra::ParseJson(R"({"amount":1.5})"));
    staged.obj.erase(std::remove_if(staged.obj.begin(), staged.obj.end(),
                                    [](const auto& kv) { return kv.first == "sorter"; }), staged.obj.end());
    const JsonValue diff = screen.AddonsPatchForTest(staged);
    REQUIRE(diff.obj.size() == 2);
    REQUIRE(diff.Find("blur"));
    CHECK(diff.Find("blur")->Find("amount")->num == 1.5);
    REQUIRE(diff.Find("sorter"));
    CHECK(diff.Find("sorter")->type == JsonValue::Type::Null);

    // Setting a value back to what is saved leaves nothing staged.
    screen.StageAddonValueForTest("blur", "amount", JsonValue::MakeNum(1.5));
    CHECK(screen.HasPendingChangesForTest());
    screen.StageAddonValueForTest("blur", "amount", JsonValue::MakeNum(0.5));
    CHECK_FALSE(screen.HasPendingChangesForTest());

    // A switch back to its current state unstages; Discard drops both kinds of edit.
    screen.StageAddonSwitchForTest("sorter", true);
    CHECK(screen.StagedAddonSwitchesForTest().size() == 1);
    screen.StageAddonSwitchForTest("sorter", false);
    CHECK(screen.StagedAddonSwitchesForTest().empty());
    screen.StageAddonSwitchForTest("blur", false);
    screen.StageAddonValueForTest("blur", "amount", JsonValue::MakeNum(2.0));
    screen.DiscardAllForTest();
    CHECK(screen.StagedAddonSwitchesForTest().empty());
    CHECK_FALSE(screen.HasPendingChangesForTest());

    // Saved from elsewhere (the panel layout's card): what is staged for the others stays staged.
    screen.StageAddonValueForTest("sorter", "by", JsonValue::MakeStr("day"));
    screen.AdoptSavedValue("addons", ombra::ParseJson(R"({"blur":{"amount":1.5},"sorter":{"by":"game"}})"));
    CHECK(screen.HasPendingChangesForTest());
    screen.StageAddonValueForTest("blur", "amount", JsonValue::MakeNum(1.5));  // what is saved now
    CHECK(screen.HasPendingChangesForTest());
    screen.StageAddonValueForTest("sorter", "by", JsonValue::MakeStr("game"));
    CHECK_FALSE(screen.HasPendingChangesForTest());
    screen.StageAddonValueForTest("blur", "amount", JsonValue::MakeNum(2.0));
    screen.AdoptSavedValue("addons", ombra::ParseJson(R"({"blur":{"amount":2.0},"sorter":{"by":"game"}})"));
    CHECK_FALSE(screen.HasPendingChangesForTest());
    screen.AdoptSavedValue("addons", saved);

    // Save: the switch goes as addon_set_enabled, the value as set_config's diff of "addons".
    screen.StageAddonSwitchForTest("blur", false);
    screen.StageAddonValueForTest("sorter", "by", JsonValue::MakeStr("day"));
    screen.SaveAllForTest();
    REQUIRE(host.switches.size() == 1);
    CHECK(host.switches[0].Find("addon")->str == "blur");
    CHECK(host.switches[0].Find("enabled")->type == JsonValue::Type::Bool);
    CHECK_FALSE(host.switches[0].Find("enabled")->b);
    CHECK(screen.StagedAddonSwitchesForTest().empty());
    const JsonValue* patch = host.pipe.last_set_config.Find("config");
    REQUIRE(patch);
    const JsonValue* addons = patch->Find("addons");
    REQUIRE(addons);
    CHECK(addons->obj.size() == 1);
    REQUIRE(addons->Find("sorter"));
    CHECK(addons->Find("sorter")->Find("by")->str == "day");
    CHECK(host.lists >= 1);  // the rows are asked for again after Save
    CHECK_FALSE(screen.HasPendingChangesForTest());

    // A refused switch stays staged, so Save can try it again.
    host.accept = false;
    screen.StageAddonSwitchForTest("sorter", true);
    screen.SaveAllForTest();
    REQUIRE(host.switches.size() == 2);
    CHECK(screen.StagedAddonSwitchesForTest().size() == 1);
    CHECK(screen.HasPendingChangesForTest());

    // An add-on the list no longer has is left out of the diff (the engine would refuse the key).
    JsonValue staged2 = ombra::ParseJson(R"({"blur":{"amount":0.5},"sorter":{"by":"day"},"gone":{"x":1}})");
    CHECK(screen.AddonsPatchForTest(staged2).obj.empty());
}

TEST_CASE("ui: an add-on's picture is loaded once, and again when its file changes") {
    ombra::ComInit com;
    const std::wstring path = ombra::test::TestOutputPath(L"addon-picture.png");
    REQUIRE(ombra::EnsureParentDir(path));
    REQUIRE(ombra::WriteBgraPng(path, 64, 64, 64 * 4, std::vector<uint8_t>(64 * 64 * 4, 0x80)));

    FakeScreenHost host;
    SettingsScreen screen(&host);
    JsonValue config = DefaultConfigJson();
    screen.InitSchema(RealSpecs(), &config);
    const auto apply = [&](double time) {
        JsonValue reply = ombra::ParseJson(R"({"ok":true,"addons":[
            {"addon":"a","state":"ready","name":"A","settings":[]},
            {"addon":"b","state":"ready","name":"B","settings":[]}]})");
        JsonValue& a = const_cast<JsonValue*>(reply.Find("addons"))->arr[0];
        a.Set("icon", JsonValue::MakeStr(ombra::NarrowUtf8(path)));
        a.Set("icon_time", JsonValue::MakeNum(time));
        screen.ApplyAddonsReply(&reply);
        screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
        screen.SetActiveRail(kRailCapture);  // the page is built again
        screen.SetActiveRail(kRailAddons);
        screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    };
    const auto picture = [&](const wchar_t* name) -> std::shared_ptr<const FileIcon> {
        std::vector<std::shared_ptr<AddonRow>> rows;
        for (const auto& w : screen.PageChildrenForTest()) FindAllIn<AddonRow>(w, rows);
        for (const auto& r : rows)
            if (r->name == name) return r->icon.picture;
        FAIL("no such row");
        return nullptr;
    };
    apply(1);
    REQUIRE(host.file_icon_requests.size() == 1);
    CHECK(host.file_icon_requests[0] == std::vector<std::wstring>{path});
    CHECK_FALSE(picture(L"A"));
    host.pending_file_icons[0]();
    REQUIRE(picture(L"A"));
    CHECK(picture(L"A")->image);
    CHECK_FALSE(picture(L"B"));

    apply(1);
    CHECK(host.file_icon_requests.size() == 1);
    CHECK(picture(L"A"));
    apply(2);
    CHECK(host.file_icon_requests.size() == 2);
    // Changed again while that load runs: what it brings is already old.
    apply(3);
    CHECK(host.file_icon_requests.size() == 2);
    host.pending_file_icons[1]();
    REQUIRE(host.file_icon_requests.size() == 3);
    CHECK_FALSE(picture(L"A"));
    host.pending_file_icons[2]();
    CHECK(picture(L"A"));
    CHECK(host.file_icon_requests.size() == 3);
}

TEST_CASE("ui: a see-through picture that would vanish into what it sits on gets a tile") {
    const auto flat = [](uint8_t premultiplied, uint8_t alpha, size_t painted) {
        std::vector<uint8_t> px(100 * 4);
        for (size_t i = 0; i < painted; ++i) {
            for (size_t c = 0; c < 3; ++c) px[i * 4 + c] = premultiplied;
            px[i * 4 + 3] = alpha;
        }
        return PictureLuminance(px);
    };
    const Color dark = ToColor(RgbFromHex(0x1C1C21)), light = ToColor(RgbFromHex(0xFFFFFF));
    const float black = flat(0, 255, 40), white = flat(255, 255, 40), faint_white = flat(128, 128, 40);
    CHECK(black == doctest::Approx(0));
    CHECK(white == doctest::Approx(1));
    CHECK(faint_white == doctest::Approx(1));
    CHECK(NeedsTile(black, dark));
    CHECK_FALSE(NeedsTile(black, light));
    CHECK(NeedsTile(white, light));
    CHECK_FALSE(NeedsTile(white, dark));
    // Opaque all over, or nothing there at all.
    CHECK_FALSE(NeedsTile(flat(0, 255, 100), dark));
    CHECK_FALSE(NeedsTile(flat(0, 0, 100), dark));
}

TEST_CASE("ui: an add-on that comes with Ombra is tagged Official and offers no Uninstall") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    JsonValue config = DefaultConfigJson();
    screen.InitSchema(RealSpecs(), &config);
    const JsonValue reply = ombra::ParseJson(R"({"ok":true,"addons":[
        {"addon":"events","state":"ready","name":"Events","author":"Ombra","bundled":true,"scopes":["clips","cs2_data"],"settings":[]},
        {"addon":"fake","state":"ready","name":"Fake","author":"Ombra","settings":[]}]})");
    screen.ApplyAddonsReply(&reply);
    screen.SetActiveRail(kRailAddons);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    REQUIRE(screen.AddonsForTest().size() == 2);
    CHECK(screen.AddonsForTest()[0].scopes == std::vector<std::string>{"clips", "cs2_data"});

    auto row = [&](const wchar_t* name) -> std::shared_ptr<AddonRow> {
        auto card = PageCard(screen, L"Add-ons");
        REQUIRE(card);
        for (const auto& r : card->rows)
            if (auto found = std::dynamic_pointer_cast<AddonRow>(r); found && found->name == name) return found;
        return nullptr;
    };
    auto has_more = [](const AddonRow& r) {
        return std::any_of(r.controls.begin(), r.controls.end(),
                           [](const auto& c) { return std::dynamic_pointer_cast<IconButtonControl>(c) != nullptr; });
    };
    REQUIRE(row(L"Events"));
    CHECK(row(L"Events")->official);
    CHECK(row(L"Events")->by.empty());
    CHECK_FALSE(has_more(*row(L"Events")));
    REQUIRE(row(L"Fake"));  // the author it claims proves nothing
    CHECK_FALSE(row(L"Fake")->official);
    CHECK(row(L"Fake")->by == L"by Ombra");
    CHECK(has_more(*row(L"Fake")));
}

TEST_CASE("ui: an add-on with panels is arranged from its own page, once it runs") {
    struct Host : FakeScreenHost {
        std::vector<std::string> arranged;
        void ArrangeAddon(const std::string& addon, const std::wstring&) override { arranged.push_back(addon); }
    } host;
    SettingsScreen screen(&host);
    JsonValue config = DefaultConfigJson();
    screen.InitSchema(RealSpecs(), &config);
    const JsonValue reply = ombra::ParseJson(R"({"ok":true,"addons":[
        {"addon":"stats","state":"ready","name":"Stats","scopes":["panels"],"games":["*"],"settings":[]},
        {"addon":"off","state":"off","name":"Off","scopes":["panels"],"games":["*"],"settings":[]},
        {"addon":"new","state":"too_new","name":"New","scopes":["panels"],"games":["*"],"settings":[]},
        {"addon":"no-game","state":"ready","name":"No game","scopes":["panels"],"settings":[]},
        {"addon":"plain","state":"ready","name":"Plain","scopes":["clips"],"games":["*"],"settings":[]}]})");
    screen.ApplyAddonsReply(&reply);
    screen.SetActiveRail(kRailAddons);
    const auto arrange = [&](const char* addon) {
        screen.OpenAddonPage(addon);
        screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
        std::shared_ptr<ButtonControl> found;
        for (const auto& w : screen.PageChildrenForTest())
            if (auto card = std::dynamic_pointer_cast<CardContainer>(w))
                for (const auto& r : card->rows)
                    if (auto row = std::dynamic_pointer_cast<SettingRow>(r))
                        for (const auto& c : row->controls)
                            if (c->id == "addon-arrange") found = std::dynamic_pointer_cast<ButtonControl>(c);
        return found;
    };
    CHECK_FALSE(arrange("plain"));
    CHECK_FALSE(arrange("new"));
    CHECK_FALSE(arrange("no-game"));
    REQUIRE(arrange("off"));
    CHECK_FALSE(arrange("off")->enabled);
    const auto button = arrange("stats");
    REQUIRE(button);
    CHECK(button->enabled);
    button->on_click();
    CHECK(host.arranged == std::vector<std::string>{"stats"});

    // Its panels alone are reason enough for a way to the page.
    const auto linked = [&](const std::string& addon) {
        screen.OpenAddonPage("");
        screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
        auto card = PageCard(screen, L"Add-ons");
        REQUIRE(card);
        for (const auto& r : card->rows)
            if (auto row = std::dynamic_pointer_cast<AddonRow>(r))
                for (const auto& c : row->controls)
                    if (c->id == "addon-settings:" + addon) return true;
        return false;
    };
    CHECK(linked("stats"));
    CHECK_FALSE(linked("plain"));

    // Back from the editor: that page again, whatever was opened meanwhile.
    screen.SetActiveRail(0);
    screen.ReturnToAddon("stats");
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    CHECK(screen.OpenAddonPageForTest() == "stats");
    CHECK(screen.FocusById("addon-arrange"));
    CHECK_FALSE(screen.FocusById("no-such-control"));
}

TEST_CASE("ui: an add-on's name line fits its row: a linked folder shortens before the name") {
    HeadlessDraw h(1200, 200);
    REQUIRE(h.ok);
    AddonRow row;
    auto unlink = std::make_shared<ButtonControl>();
    unlink->label = L"Unlink";
    row.controls.push_back(unlink);

    DrawProbe probe;
    auto draw = [&](float w) {  // probe.texts: the name, then `by`
        const LayoutContext ctx{1.0f, &h.theme};
        row.Arrange(Rect{0, 0, w, row.Measure(LayoutConstraints::Available(w), ctx).height}, ctx);
        probe.Clear();
        g_draw_probe = &probe;
        h.dc->BeginDraw();
        Canvas canvas = h.Frame();
        row.Draw(canvas, h.theme, 1.0f);
        const HRESULT hr = h.dc->EndDraw();
        g_draw_probe = nullptr;
        REQUIRE(SUCCEEDED(hr));
        REQUIRE(probe.texts.size() >= 2);
    };
    auto hover = [&](const DrawnText& t) {
        row.OnMouseMove(Point{t.rect.left + 4, (t.rect.top + t.rect.bottom) * 0.5f});
        std::wstring tip;
        return row.QueryTooltip(&tip, nullptr) ? tip : std::wstring();
    };

    const std::wstring folder = L"E:\\Projects\\ombra-addons\\build\\Release\\addons\\motion-blur";
    row.name = L"Motion blur";
    row.by = folder;
    row.by_is_folder = true;
    draw(1100);
    CHECK(probe.texts[1].text == folder);
    CHECK(hover(probe.texts[1]).empty());  // all of it shows

    draw(460);
    CHECK_FALSE(probe.texts[0].trimmed);
    CHECK(probe.texts[1].text.starts_with(L"E:\\\x2026\\"));
    CHECK(probe.texts[1].text.ends_with(L"\\motion-blur"));
    CHECK_FALSE(probe.texts[1].trimmed);
    CHECK(probe.texts[0].rect.right <= probe.texts[1].rect.left);
    CHECK(probe.texts[1].rect.right <= unlink->bounds.left);
    CHECK(hover(probe.texts[1]) == folder);
    CHECK(hover(probe.texts[0]).empty());

    // A rebuilt row hears where the mouse is before its first draw.
    AddonRow rebuilt = row;
    const Rect by_at = probe.texts[1].rect;
    row = AddonRow();
    row.name = rebuilt.name;
    row.by = folder;
    row.by_is_folder = true;
    row.controls = rebuilt.controls;
    row.OnMouseMove(Point{by_at.left + 4, (by_at.top + by_at.bottom) * 0.5f});
    draw(460);
    std::wstring tip;
    CHECK(row.QueryTooltip(&tip, nullptr));
    CHECK(tip == folder);

    // A name that fills the line leaves the folder some of it.
    row.name = L"An add-on whose name goes on for much longer than the row that it is in";
    draw(460);
    CHECK(probe.texts[0].trimmed);
    CHECK(probe.texts[1].rect.right - probe.texts[1].rect.left > 60);
    CHECK(probe.texts[1].rect.right <= unlink->bounds.left);
    CHECK(hover(probe.texts[1]) == folder);

    // Whoever made it keeps their place over a long name...
    row.by_is_folder = false;
    row.name = L"An add-on whose name goes on for much longer than the row that it is in";
    row.by = L"by mirelle";
    draw(460);
    CHECK(probe.texts[0].trimmed);
    CHECK_FALSE(probe.texts[1].trimmed);
    // ...but a link longer than the row is cut, and leaves the name room.
    row.name = L"Motion blur";
    row.by = L"by mirelle  \x00b7  github.com/someone-with-a-long-name/a-repository-with-a-long-name";
    draw(460);
    CHECK_FALSE(probe.texts[0].trimmed);
    CHECK(probe.texts[1].trimmed);
    CHECK(probe.texts[0].rect.right <= probe.texts[1].rect.left);
    CHECK(probe.texts[1].rect.right <= unlink->bounds.left);
}

TEST_CASE("ui: an add-on whose Counter-Strike 2 must restart says so, unless it or that game is off") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    JsonValue config = DefaultConfigJson();
    screen.InitSchema(RealSpecs(), &config);
    const JsonValue reply = ombra::ParseJson(R"({"ok":true,"addons":[
        {"addon":"events","state":"ready","name":"Events","version":"1.0.0","cs2_restart":true,
         "scopes":["cs2_data"],"games":["Counter-Strike 2","Racer"],
         "settings":[{"id":"cs2","type":"checkbox","title":"Counter-Strike 2","default":true},
                     {"id":"racer","type":"checkbox","title":"Racer","default":true}],
         "game_settings":[{"game":"cs2.exe","title":"Counter-Strike 2","switch":"cs2","settings":[]},
                          {"game":"racer.exe","title":"Racer","switch":"racer","settings":[]}]}]})");
    screen.ApplyAddonsReply(&reply);
    screen.SetActiveRail(kRailAddons);
    screen.OpenAddonPage("events");
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    // Built afresh by every change, so looked up each time.
    auto header = [&] {
        std::vector<std::shared_ptr<AddonRow>> out;
        for (const auto& w : screen.PageChildrenForTest()) FindAllIn<AddonRow>(w, out);
        REQUIRE(out.size() == 1);
        return out[0];
    };
    auto flip = [&](size_t game, bool on) {
        std::vector<std::shared_ptr<GameSettingsRow>> rows;
        for (const auto& w : screen.PageChildrenForTest()) FindAllIn<GameSettingsRow>(w, rows);
        REQUIRE(rows.size() == 2);
        rows[game]->on->on_change(on);
    };
    CHECK(header()->status == L"Restart Counter-Strike 2 to get its events");
    CHECK(header()->tone == AddonRow::Tone::Warning);
    flip(1, false);
    CHECK(header()->status == L"Restart Counter-Strike 2 to get its events");
    flip(1, true);
    flip(0, false);
    CHECK(header()->status == L"Runs while you play Racer");
    flip(0, true);
    CHECK(header()->status == L"Restart Counter-Strike 2 to get its events");
    screen.StageAddonSwitchForTest("events", false);
    CHECK(header()->status == L"Off");
}

TEST_CASE("ui: an add-on's dropdown opens its menu, and an edit drops what the add-on no longer declares") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    JsonValue config = DefaultConfigJson();
    config.Set("addons", ombra::ParseJson(R"({"p":{"gone":1,"mode":"a"}})"));
    screen.InitSchema(RealSpecs(), &config);
    const JsonValue reply = ombra::ParseJson(R"({"ok":true,"addons":[
        {"addon":"p","state":"ready","name":"P","settings":[
            {"id":"mode","type":"dropdown","title":"Mode","default":"a",
             "options":[{"value":"a","title":"First"},{"value":"b","title":"Second"}]}]}]})");
    screen.ApplyAddonsReply(&reply);
    screen.SetActiveRail(kRailAddons);
    screen.OpenAddonPage("p");
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    std::shared_ptr<SelectControl> mode;
    std::vector<std::shared_ptr<SettingRow>> rows;
    for (const auto& w : screen.PageChildrenForTest()) FindAllIn<SettingRow>(w, rows);
    for (const auto& r : rows)
        if (r->title == L"Mode") mode = std::dynamic_pointer_cast<SelectControl>(r->controls.at(0));
    REQUIRE(mode);
    REQUIRE(mode->on_open);
    mode->on_open(*mode);
    CHECK(host.dropdown_options == std::vector<std::wstring>{L"First", L"Second"});
    REQUIRE(host.dropdown_pick);
    host.dropdown_pick(1);
    // The engine refuses the whole edit over a setting it doesn't know.
    CHECK(ombra::WriteJsonCompact(screen.StagedAddonValuesForTest()) == R"({"p":{"mode":"b"}})");
}

TEST_CASE("ui: a stored value an add-on no longer takes shows its default and goes with the next edit") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    JsonValue config = DefaultConfigJson();
    config.Set("addons", ombra::ParseJson(
        R"({"p":{"gone":1,"mode":"old","kill":"all","amount":9,"fine":0.25,"key":"toolong","on":false},"q":{"gone":1},"r":{"kept":1}})"));
    screen.InitSchema(RealSpecs(), &config);
    const JsonValue reply = ombra::ParseJson(R"({"ok":true,"addons":[
        {"addon":"p","state":"ready","name":"P","settings":[
            {"id":"mode","type":"dropdown","title":"Mode","default":"b",
             "options":[{"value":"a","title":"First"},{"value":"b","title":"Second"}]},
            {"id":"kill","type":"event","title":"Kill","default":"marker"},
            {"id":"amount","type":"number","title":"Amount","default":1,"min":0,"max":2,"step":0.5},
            {"id":"fine","type":"number","title":"Fine","default":0.5,"min":0,"max":1,"step":0.05},
            {"id":"thirds","type":"number","title":"Thirds","default":0,"min":0,"max":1,"step":0.3},
            {"id":"key","type":"text","title":"Key","default":"","max_length":4},
            {"id":"on","type":"checkbox","title":"On","default":true}]},
        {"addon":"q","state":"ready","name":"Q","settings":[{"id":"on","type":"checkbox","title":"On","default":true}]},
        {"addon":"r","state":"too_new","name":"R","needs_ombra":"9.0.0","settings":[]}]})");
    screen.ApplyAddonsReply(&reply);
    screen.SetActiveRail(kRailAddons);
    screen.OpenAddonPage("p");
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    auto row = [&](const wchar_t* title) {
        std::vector<std::shared_ptr<SettingRow>> rows;
        for (const auto& w : screen.PageChildrenForTest()) FindAllIn<SettingRow>(w, rows);
        for (const auto& r : rows)
            if (r->title == title) return r;
        return std::shared_ptr<SettingRow>();
    };
    REQUIRE(row(L"Mode"));
    CHECK(std::dynamic_pointer_cast<SelectControl>(row(L"Mode")->controls.at(0))->selected == 1);
    REQUIRE(row(L"Kill"));
    CHECK(std::dynamic_pointer_cast<SegmentedControl>(row(L"Kill")->controls.at(0))->selected == 1);
    CHECK_FALSE(row(L"Kill")->faded);
    REQUIRE(row(L"Amount"));
    CHECK(std::dynamic_pointer_cast<SliderControl>(row(L"Amount")->controls.at(0))->value == 1.0);

    // An edit sends only what the engine takes; undone, nothing is left to save.
    screen.StageAddonValueForTest("p", "on", JsonValue::MakeBool(true));
    CHECK(ombra::WriteJsonCompact(screen.StagedAddonValuesForTest().Find("p") ? *screen.StagedAddonValuesForTest().Find("p")
                                                                              : JsonValue{}) == R"({"fine":0.25,"on":true})");
    CHECK(screen.HasPendingChangesForTest());
    // One too new for this Ombra declares nothing here, and keeps what is stored for it.
    CHECK_FALSE(screen.AddonsPatchForTest(screen.StagedAddonValuesForTest()).Find("r"));
    CHECK(screen.AddonsPatchForTest(JsonValue::MakeObject()).Find("p"));
    CHECK_FALSE(screen.AddonsPatchForTest(JsonValue::MakeObject()).Find("r"));
    screen.StageAddonValueForTest("p", "on", JsonValue::MakeBool(false));
    CHECK_FALSE(screen.HasPendingChangesForTest());

    // A slider ends at the last whole step, so its far end is a value the engine takes too.
    REQUIRE(row(L"Thirds"));
    const auto thirds = std::dynamic_pointer_cast<SliderControl>(row(L"Thirds")->controls.at(0));
    REQUIRE(thirds);
    CHECK(thirds->max == doctest::Approx(0.9));
    thirds->on_change(1.0);
    const JsonValue far_end = screen.AddonsPatchForTest(screen.StagedAddonValuesForTest());
    REQUIRE(far_end.Find("p"));
    REQUIRE(far_end.Find("p")->Find("thirds"));
    CHECK(far_end.Find("p")->Find("thirds")->num == doctest::Approx(0.9));
    screen.DiscardAllForTest();

    // An emoji typed comes in two halves, and the page rebuilds between edits.
    const auto key = [&] { return std::dynamic_pointer_cast<TextFieldControl>(row(L"Key")->controls.at(0)); };
    REQUIRE(key());
    key()->focused = true;
    CHECK(screen.OnChar(L'\xD83D'));
    CHECK(screen.OnChar(L'\xDE00'));
    CHECK(key()->text == L"\xD83D\xDE00");
    const JsonValue typed = screen.StagedAddonValuesForTest();
    REQUIRE(typed.Find("p"));
    REQUIRE(typed.Find("p")->Find("key"));
    CHECK(typed.Find("p")->Find("key")->str == "\xF0\x9F\x98\x80");
    screen.DiscardAllForTest();

    // Nor after a Reset where nothing stored was of use.
    screen.OpenAddonPage("q");
    screen.StageAddonValueForTest("q", "on", JsonValue::MakeBool(false));
    CHECK(screen.HasPendingChangesForTest());
    const auto card = PageCard(screen, L"Settings");
    REQUIRE(card);
    std::dynamic_pointer_cast<ButtonControl>(card->actions.at(0))->on_click();
    CHECK_FALSE(screen.HasPendingChangesForTest());
}

TEST_CASE("ui: an add-on's template stages as typed, each field its own edit") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    JsonValue config = DefaultConfigJson();
    config.Set("addons", ombra::ParseJson(R"({"p":{"a":"{fps} now"}})"));
    screen.InitSchema(RealSpecs(), &config);
    const JsonValue reply = ombra::ParseJson(R"({"ok":true,"addons":[{"addon":"p","state":"ready","name":"P","settings":[
        {"id":"a","type":"template","title":"A","default":"{fps} fps","max_length":14,"variables":[
            {"id":"fps","title":"FPS","sample":"144"},{"id":"temp","title":"Temperature","sample":"62"}]},
        {"id":"b","type":"template","title":"B","default":"","max_length":14,"variables":[{"id":"fps","title":"FPS","sample":"144"}]}]}]})");
    screen.ApplyAddonsReply(&reply);
    screen.SetActiveRail(kRailAddons);
    screen.OpenAddonPage("p");
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    const auto field = [&](const wchar_t* title) {
        std::vector<std::shared_ptr<SettingRow>> rows;
        for (const auto& w : screen.PageChildrenForTest()) FindAllIn<SettingRow>(w, rows);
        for (const auto& r : rows)
            if (r->title == title) return std::dynamic_pointer_cast<TemplateFieldControl>(r->controls.at(0));
        return std::shared_ptr<TemplateFieldControl>();
    };
    const auto stored = [&](const char* id) {
        const JsonValue all = screen.StagedAddonValuesForTest();
        const JsonValue* p = all.Find("p");
        const JsonValue* v = p ? p->Find(id) : nullptr;
        return v ? v->str : std::string("-");
    };
    REQUIRE(field(L"A"));
    REQUIRE(field(L"B"));
    CHECK(field(L"A")->Preview() == L"144 now");
    CHECK(field(L"A")->on_reset);
    CHECK_FALSE(field(L"B")->on_reset);

    field(L"A")->focused = true;
    field(L"A")->SetCaret(0);
    CHECK(screen.IsEditingText());
    for (wchar_t c : std::wstring(L"a\u00b7bcdef")) CHECK(screen.OnChar(c));  // room for five bytes
    CHECK(stored("a") == "a\xc2\xb7" "bc{fps} now");
    CHECK(field(L"A")->focused);
    CHECK(field(L"A")->Caret() == 4);
    CHECK_FALSE(field(L"B")->focused);

    // The other field's edit begins with its own text, and Esc there leaves the first alone.
    screen.OnKeyDown(VK_RETURN);
    CHECK_FALSE(screen.IsEditingText());
    field(L"B")->focused = true;
    screen.OnChar(L'x');
    CHECK(stored("b") == "x");
    CHECK(field(L"B")->focused);
    screen.OnKeyDown(VK_ESCAPE);
    CHECK(field(L"B")->text.empty());
    CHECK(stored("a") == "a\xc2\xb7" "bc{fps} now");

    field(L"A")->focused = true;  // as the click on Reset does
    field(L"A")->on_reset();
    CHECK(field(L"A")->text == L"{fps} fps");
    CHECK_FALSE(field(L"A")->on_reset);
    screen.OnKeyDown(VK_ESCAPE);
    CHECK(stored("a") == "a\xc2\xb7" "bc{fps} now");
}

TEST_CASE("ui: an add-on's games are cards of their own, folded, locked while switched off") {
    FakeScreenHost host;
    SettingsScreen screen(&host);
    JsonValue config = DefaultConfigJson();
    config.Set("addons", ombra::ParseJson(R"({"events":{"kill":"clip","goal":"off","volume":2}})"));
    screen.InitSchema(RealSpecs(), &config);
    const JsonValue reply = ombra::ParseJson(R"({"ok":true,"addons":[
        {"addon":"events","state":"ready","name":"Events","scopes":["clips"],"games":["Shooter","Racer"],"settings":[
            {"id":"shooter","type":"checkbox","title":"Shooter","default":true},
            {"id":"kill","type":"event","title":"Kill","default":"marker","kind":"kill","important":true},
            {"id":"death","type":"event","title":"Death","default":"off"},
            {"id":"note","type":"info","title":"Ranked matches only"},
            {"id":"racer","type":"checkbox","title":"Racer","default":true},
            {"id":"goal","type":"event","title":"Goal","default":"marker"},
            {"id":"volume","type":"number","title":"Volume","default":1,"min":0,"max":3,"step":1}],
         "game_settings":[
            {"game":"shooter.exe","title":"Shooter","switch":"shooter","settings":["kill","death","note"]},
            {"game":"racer.exe","title":"Racer","switch":"racer","settings":["goal"]},
            {"game":"odd.exe","title":"Odd","switch":"nothing","settings":[]}]}]})");
    screen.ApplyAddonsReply(&reply);
    screen.SetActiveRail(kRailAddons);
    screen.OpenAddonPage("events");
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    // Built afresh by every change, so looked up each time.
    auto rows = [&] {
        std::vector<std::shared_ptr<GameSettingsRow>> out;
        for (const auto& w : screen.PageChildrenForTest()) FindAllIn<GameSettingsRow>(w, out);
        return out;
    };
    auto header = [&] {
        std::vector<std::shared_ptr<AddonRow>> out;
        for (const auto& w : screen.PageChildrenForTest()) FindAllIn<AddonRow>(w, out);
        REQUIRE(out.size() == 1);
        return out[0];
    };
    auto staged = [&](const char* id) -> const JsonValue* {
        static JsonValue all;
        all = screen.StagedAddonValuesForTest();
        const JsonValue* events = all.Find("events");
        return events ? events->Find(id) : nullptr;
    };
    REQUIRE(rows().size() == 2);  // the one whose switch isn't declared is left out
    CHECK_FALSE(rows()[0]->open);
    CHECK(rows()[0]->rows.empty());
    CHECK(rows()[0]->summary == L"1 clipped, 1 off");
    CHECK(rows()[1]->summary == L"1 off");
    CHECK(header()->status == L"Runs while you play Shooter, Racer");

    // Open: a row per event, and a Reset that leaves the other game and the page's own settings.
    rows()[0]->head->focused = true;
    CHECK(screen.OnKeyDown(VK_SPACE));
    REQUIRE(rows()[0]->open);
    CHECK(rows()[0]->head->focused);  // still there to fold it again
    CHECK_FALSE(rows()[1]->open);
    REQUIRE(rows()[0]->rows.size() == 3);  // its line of text too, there and not in Settings
    auto kill = [&] {
        const auto row = std::dynamic_pointer_cast<SettingRow>(rows()[0]->rows[0]);
        REQUIRE(row);
        const auto seg = std::dynamic_pointer_cast<SegmentedControl>(row->controls.at(0));
        REQUIRE(seg);
        return seg;
    };
    CHECK(kill()->selected == 2);
    // Each with the marker a clip's timeline would show, pale while it places none.
    auto row = [&](size_t i) { return std::dynamic_pointer_cast<SettingRow>(rows()[0]->rows.at(i)); };
    CHECK(row(0)->mark == IconType::Kill);
    CHECK(row(0)->mark_important);
    CHECK_FALSE(row(0)->faded);
    CHECK(row(1)->mark == IconType::MarkerGeneric);
    CHECK(row(1)->faded);
    kill()->on_change(0);
    CHECK(row(0)->faded);
    REQUIRE(staged("kill"));
    CHECK(staged("kill")->str == "off");
    CHECK(rows()[0]->summary == L"2 off");
    CHECK(rows()[0]->open);  // an edit rebuilds the page, folded as it was
    rows()[0]->reset->on_click();
    CHECK_FALSE(staged("kill"));
    REQUIRE(staged("goal"));
    CHECK(staged("goal")->str == "off");
    CHECK(staged("volume"));
    CHECK_FALSE(rows()[0]->reset->enabled);

    // Off: its choices stay and can't be changed, and the add-on no longer runs with it.
    kill()->on_change(2);
    rows()[0]->on->on_change(false);
    CHECK(rows()[0]->summary == L"Off");
    CHECK(rows()[0]->open);
    CHECK_FALSE(kill()->enabled);
    CHECK(kill()->selected == 2);
    CHECK_FALSE(rows()[0]->reset->enabled);
    CHECK(rows()[0]->on->enabled);
    CHECK(header()->status == L"Runs while you play Racer");
    rows()[1]->on->on_change(false);
    CHECK(header()->status == L"All its games are off");

    // The setting no game has keeps the Settings card, whose Reset leaves the games alone.
    const auto card = PageCard(screen, L"Settings");
    REQUIRE(card);
    CHECK(card->rows.size() == 1);
    REQUIRE(card->actions.size() == 1);
    std::dynamic_pointer_cast<ButtonControl>(card->actions[0])->on_click();
    CHECK_FALSE(staged("volume"));
    REQUIRE(staged("kill"));
    CHECK(staged("kill")->str == "clip");
    REQUIRE(staged("shooter"));
    CHECK_FALSE(staged("shooter")->b);

    // Folded again the next time the page is opened.
    screen.OpenAddonPage("events");
    CHECK_FALSE(rows()[0]->open);
}

TEST_CASE("ui: a catalog add-on's Update by itself stages as addon_set_updates, and Check now reports") {
    struct AddonHost : FakeScreenHost {
        std::vector<JsonValue> sent;  // addon_set_updates, addon_check_updates, addon_fetch_cancel
        std::function<void(std::optional<JsonValue>)> check_cb;
        std::optional<JsonValue> list_reply;  // what addon_list answers, once set
        std::optional<JsonValue> update_reply;
        int lists = 0;
        void RequestAsync(JsonValue req, uint32_t timeout, std::function<void(std::optional<JsonValue>)> cb) override {
            const JsonValue* t = req.Find("type");
            if (t && t->str == "update_status") return cb(update_reply);
            if (t && t->str == "addon_check_updates") {  // answered by the test
                sent.push_back(req);
                check_cb = std::move(cb);
                return;
            }
            if (t && (t->str == "addon_set_updates" || t->str == "addon_fetch_cancel")) {
                sent.push_back(req);
                if (cb) cb(ombra::ParseJson(R"({"ok":true})"));
                return;
            }
            if (t && t->str == "addon_list") {
                ++lists;
                if (list_reply && cb) cb(*list_reply);
                return;
            }
            FakeScreenHost::RequestAsync(std::move(req), timeout, std::move(cb));
        }
    } host;
    SettingsScreen screen(&host);
    JsonValue config = DefaultConfigJson();
    screen.InitSchema(RealSpecs(), &config);
    const JsonValue reply = ombra::ParseJson(R"({"ok":true,"addons":[
        {"addon":"blur","state":"ready","name":"Blur","catalog":true,"updates":false,"settings":[]},
        {"addon":"mine","state":"ready","name":"Mine","settings":[]}]})");
    host.list_reply = reply;
    screen.ApplyAddonsReply(&reply);
    REQUIRE(screen.AddonsForTest().size() == 2);
    CHECK_FALSE(screen.AddonsForTest()[0].updates);
    CHECK(screen.AddonsForTest()[1].updates);  // absent: on
    screen.SetActiveRail(kRailAddons);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    auto more = [&](const wchar_t* name) -> std::shared_ptr<IconButtonControl> {
        auto card = PageCard(screen, L"Add-ons");
        REQUIRE(card);
        for (const auto& r : card->rows)
            if (auto row = std::dynamic_pointer_cast<AddonRow>(r); row && row->name == name)
                for (const auto& c : row->controls)
                    if (auto b = std::dynamic_pointer_cast<IconButtonControl>(c)) return b;
        return nullptr;
    };
    // Only a catalog add-on has the item; unticked here, as the list says.
    REQUIRE(more(L"Mine"));
    more(L"Mine")->on_click();
    REQUIRE(host.menu_items.size() == 1);
    CHECK(host.menu_items[0].label == L"Uninstall");
    REQUIRE(more(L"Blur"));
    more(L"Blur")->on_click();
    REQUIRE(host.menu_items.size() == 2);
    CHECK(host.menu_items[0].label == L"Update by itself");
    CHECK(host.menu_items[0].icon == IconType::None);
    CHECK(host.menu_items[0].enabled);

    // Picking it stages the tick; picking again puts it back and unstages.
    host.menu_pick(0, -1);
    CHECK(screen.StagedAddonUpdatesForTest().at("blur"));
    CHECK(screen.HasPendingChangesForTest());
    more(L"Blur")->on_click();
    CHECK(host.menu_items[0].icon == IconType::Check);
    host.menu_pick(0, -1);
    CHECK(screen.StagedAddonUpdatesForTest().empty());

    // With Update add-ons automatically staged off, the item is greyed.
    screen.ApplySettingChangeForTest("updates.addons", JsonValue::MakeBool(false));
    more(L"Blur")->on_click();
    CHECK_FALSE(host.menu_items[0].enabled);
    screen.DiscardAllForTest();

    // Save sends it and clears it once the engine takes it; Discard drops it.
    more(L"Blur")->on_click();
    host.menu_pick(0, -1);
    screen.DiscardAllForTest();
    CHECK(screen.StagedAddonUpdatesForTest().empty());
    more(L"Blur")->on_click();
    host.menu_pick(0, -1);
    screen.SaveAllForTest();
    REQUIRE(host.sent.size() == 1);
    CHECK(host.sent[0].Find("type")->str == "addon_set_updates");
    CHECK(host.sent[0].Find("addon")->str == "blur");
    CHECK(host.sent[0].Find("updates")->b);
    CHECK(screen.StagedAddonUpdatesForTest().empty());
    CHECK_FALSE(screen.HasPendingChangesForTest());

    // Check now: busy (Cancel), then what it installed, by name.
    auto updates_card = [&] { return PageCard(screen, L"Updates"); };
    auto check = [&] {
        auto card = updates_card();
        REQUIRE(card);
        REQUIRE(card->actions.size() == 1);
        return std::dynamic_pointer_cast<ButtonControl>(card->actions[0]);
    };
    auto note = [&] {
        auto card = updates_card();
        REQUIRE(card);
        auto row = std::dynamic_pointer_cast<SettingRow>(card->rows.at(0));
        REQUIRE(row);
        return row->note;
    };
    REQUIRE(check());
    CHECK(check()->label == L"Check now");
    CHECK(check()->enabled);
    // It checks with the saved switches: an unsaved one holds it.
    screen.ApplySettingChangeForTest("updates.addons", JsonValue::MakeBool(false));
    CHECK_FALSE(check()->enabled);
    screen.DiscardAllForTest();
    CHECK(check()->enabled);
    check()->on_click();
    REQUIRE(host.sent.size() == 2);
    CHECK(host.sent[1].Find("type")->str == "addon_check_updates");
    CHECK(check()->label == L"Cancel");
    CHECK(note() == L"Looking for updates\u2026");
    const int lists = host.lists;
    host.check_cb(ombra::ParseJson(R"({"ok":true,"installed":["blur 1.1.0"]})"));
    CHECK(note() == L"Updated Blur to 1.1.0.");
    CHECK(check()->label == L"Check now");
    CHECK(host.lists == lists + 1);

    // Nothing installed and nothing waiting: up to date. An error says so.
    check()->on_click();
    host.check_cb(ombra::ParseJson(R"({"ok":true,"installed":[]})"));
    CHECK(note() == L"Every add-on is up to date.");
    // An update this Ombra can't run isn't "up to date": the row says what it needs, without Update.
    auto blur_status = [&](const char* state, const char* needs) {
        const JsonValue blocked = ombra::ParseJson(
            std::string(R"({"ok":true,"addons":[{"addon":"blur","name":"Blur","version":"1.0.0","catalog":true,"settings":[],)") +
            R"("blocked":"1.1.0","needs_ombra":")" + needs + R"(","state":")" + state + R"("}]})");
        host.list_reply = blocked;
        check()->on_click();
        host.check_cb(ombra::ParseJson(R"({"ok":true,"installed":[]})"));
        CHECK(note().empty());
        auto card = PageCard(screen, L"Add-ons");
        REQUIRE(card);
        for (const auto& r : card->rows) {
            auto row = std::dynamic_pointer_cast<AddonRow>(r);
            if (!row || row->name != L"Blur") continue;
            for (const auto& c : row->controls)
                if (auto b = std::dynamic_pointer_cast<ButtonControl>(c)) CHECK(b->label != L"Update");
            return row->status;
        }
        return std::wstring();
    };
    CHECK(blur_status("ready", "9.0.0") == L"1.0.0 installed  \u00b7  1.1.0 needs " OMBRA_PRODUCT_NAME " 9.0.0 or newer");
    CHECK(blur_status("ready", "") == L"1.0.0 installed  \u00b7  1.1.0 needs a newer " OMBRA_PRODUCT_NAME);
    CHECK(blur_status("outdated", "9.0.0") == L"Needs " OMBRA_PRODUCT_NAME " 9.0.0 or newer");
    CHECK(blur_status("too_new", "9.0.0") == L"Needs " OMBRA_PRODUCT_NAME " 9.0.0 or newer");
    CHECK_FALSE(screen.AddonsForTest()[0].Switchable());
    // A linked folder is its developer's to update: it doesn't count.
    for (const char* state : {"outdated", "too_new"}) {
        host.list_reply = ombra::ParseJson(
            std::string(R"({"ok":true,"addons":[{"addon":"blur","state":"ready","name":"Blur","catalog":true,"settings":[]},)") +
            R"({"addon":"mine","dev":true,"name":"Mine","settings":[],"state":")" + state + R"("}]})");
        check()->on_click();
        host.check_cb(ombra::ParseJson(R"({"ok":true,"installed":[]})"));
        CHECK(note() == L"Every add-on is up to date.");
    }
    host.list_reply = reply;
    check()->on_click();
    host.check_cb(ombra::ParseJson(R"({"ok":true,"installed":[],"fetch_error":"the computer looks offline"})"));
    CHECK(note() == L"Couldn't look for updates: the computer looks offline");
    check()->on_click();
    host.check_cb(ombra::ParseJson(R"({"ok":true,"installed":["blur 1.1.0"],"fetch_error":"GitHub didn't answer"})"));
    CHECK(note() == L"Updated Blur to 1.1.0, but couldn't look for the rest: GitHub didn't answer");

    // Cancel: addon_fetch_cancel, and the late reply says nothing.
    check()->on_click();
    auto late = host.check_cb;
    check()->on_click();
    CHECK(host.sent.back().Find("type")->str == "addon_fetch_cancel");
    CHECK(check()->label == L"Check now");
    late(ombra::ParseJson(R"({"ok":true,"installed":["blur 1.2.0"]})"));
    CHECK(note() != L"Updated Blur to 1.2.0.");

    // Below the note, whatever it says: what needs a newer Ombra, its button following update_status.
    auto needs = [&] {
        auto card = updates_card();
        REQUIRE(card);
        return card->rows.size() > 1 ? std::dynamic_pointer_cast<SettingRow>(card->rows[1]) : nullptr;
    };
    CHECK_FALSE(needs());
    host.list_reply = ombra::ParseJson(
        R"({"ok":true,"addons":[{"addon":"blur","name":"Blur","version":"1.0.0","catalog":true,"settings":[],"state":"ready",)"
        R"("blocked":"1.1.0","needs_ombra":"9.0.0"},{"addon":"mine","state":"ready","name":"Mine","settings":[]}]})");
    check()->on_click();
    CHECK_FALSE(needs());  // busy
    host.update_reply = ombra::ParseJson(R"({"ok":true,"state":"ready","latest":"9.0.0","install_kind":"installer"})");
    host.check_cb(ombra::ParseJson(R"({"ok":true,"installed":["mine 1.1.0"]})"));
    CHECK(note() == L"Updated Mine to 1.1.0.");
    REQUIRE(needs());
    CHECK(needs()->title == L"Update " OMBRA_PRODUCT_NAME " to get the latest version of Blur");
    REQUIRE(needs()->controls.size() == 1);
    auto update = std::dynamic_pointer_cast<ButtonControl>(needs()->controls[0]);
    REQUIRE(update);
    CHECK(update->label == L"Update " OMBRA_PRODUCT_NAME);
    update->on_click();
    REQUIRE(host.sheet);
    CHECK(host.sheet->title == L"What's new");
}

TEST_CASE("ui: add-ons that need a newer Ombra: the row says which and offers only an update that covers them") {
    using Button = OmbraRowText::Button;
    static constexpr int64_t now = 1'800'000'000;
    const auto addon = [](const wchar_t* name, const char* state, const wchar_t* blocked, const wchar_t* needs) {
        AddonView a;
        a.name = name;
        a.state = state;
        a.blocked = blocked;
        a.needs_ombra = needs;
        return a;
    };
    const auto update = [](const char* state, const char* latest, int64_t checked = now) {
        UpdateView u;
        u.state = state;
        u.latest = latest;
        u.kind = "installer";
        u.page_url = "https://example.com";
        u.last_check_unix = checked;
        return u;
    };
    const AddonView works = addon(L"Blur", "ready", L"2.0", L"0.10.0"), stuck = addon(L"Tagger", "too_new", L"", L"0.6.0");
    const auto row = [&](std::vector<AddonView> addons, const UpdateView& u) { return AddonsNeedOmbra(addons, u, now); };
    const std::wstring ombra = L"" OMBRA_PRODUCT_NAME;

    // Nothing to say: up to date, its author's to fix, an update that can install, a linked folder.
    AddonView newer = works, dev = stuck;
    newer.newer = L"1.5";
    dev.dev = true;
    CHECK(row({addon(L"A", "ready", L"", L""), addon(L"B", "outdated", L"", L""), newer, dev}, update("ready", "0.10.0")).title.empty());

    // Out: by what updating does for them. An installed version that can't run isn't "the latest" to get.
    OmbraRowText r = row({works}, update("ready", "0.10.0"));
    CHECK(r.title == L"Update " + ombra + L" to get the latest version of Blur");
    CHECK(r.help == ombra + L" 0.10.0 is ready to install.");
    CHECK(r.button == Button::Update);
    r = row({stuck}, update("available", "0.10.0"));
    CHECK(r.title == L"Update " + ombra + L" to use Tagger");
    CHECK(r.help == ombra + L" 0.10.0 is out.");
    // needs_ombra is the installed version's here, so the one blocked behind it is no promise.
    CHECK(row({addon(L"Tagger", "too_new", L"2.0", L"0.6.0")}, update("ready", "0.6.0")).title == L"Update " + ombra + L" to use Tagger");
    CHECK(row({works, works}, update("ready", "0.10.0")).title == L"Update " + ombra + L" to get the latest version of 2 add-ons");
    CHECK(row({stuck, stuck}, update("ready", "0.10.0")).title == L"Update " + ombra + L" to use 2 add-ons");
    CHECK(row({works, stuck}, update("ready", "0.10.0")).title == L"Update " + ombra + L" to use or update 2 add-ons");
    // Only those it covers ("0.9.0" is below "0.10.0").
    CHECK(row({works, stuck}, update("ready", "0.9.0")).title == L"Update " + ombra + L" to use Tagger");

    // Not out, or not enough: no Update. "Isn't out yet" only from a recent look.
    r = row({works}, update("ready", "0.9.0"));
    CHECK(r.title == L"The latest version of Blur needs " + ombra + L" 0.10.0");
    CHECK(r.help == L"It isn't out yet.");
    CHECK(r.button == Button::None);
    r = row({stuck}, update("up_to_date", "0.5.0", now - 7200));
    CHECK(r.title == L"Tagger needs " + ombra + L" 0.6.0");
    CHECK(r.help == L"It wasn't out when " + ombra + L" last looked.");
    CHECK(r.button == Button::Look);
    CHECK(row({works, stuck}, update("up_to_date", "0.5.0")).title == L"2 add-ons need a newer " + ombra + L" to run or update");
    for (const char* state : {"idle", "failed"}) CHECK(row({stuck}, update(state, "", 0)).button == Button::Look);
    for (const char* state : {"", "off", "unreachable", "checking", "downloading", "installing"}) {
        r = row({stuck}, update(state, "0.6.0"));
        CHECK(r.button == Button::None);
        CHECK(r.help != L"It isn't out yet.");
    }

    // It doesn't say which it needs: no promise.
    const AddonView vague = addon(L"Blur", "ready", L"2.0", L"");
    r = row({vague}, update("ready", "0.10.0"));
    CHECK(r.title == L"The latest version of Blur needs a newer " + ombra);
    CHECK(r.help == ombra + L" 0.10.0 is out and may be enough.");
    CHECK(r.button == Button::Update);
}

TEST_CASE("ui: a linked add-on's Update that needs a newer Ombra says so in the row, other failures in red") {
    struct AddonHost : FakeScreenHost {
        JsonValue list_reply, link_reply;
        void RequestAsync(JsonValue req, uint32_t timeout, std::function<void(std::optional<JsonValue>)> cb) override {
            const JsonValue* t = req.Find("type");
            if (t && t->str == "addon_list") return cb(list_reply);
            if (t && t->str == "addon_link") return cb(link_reply);
            if (t && (t->str == "addon_install" || t->str == "addon_uninstall")) return cb(ombra::ParseJson(R"({"ok":true})"));
            FakeScreenHost::RequestAsync(std::move(req), timeout, std::move(cb));
        }
    } host;
    SettingsScreen screen(&host);
    JsonValue config = DefaultConfigJson();
    screen.InitSchema(RealSpecs(), &config);
    const auto list = [](const std::string& more) {
        // The id of the offer SeedAddonOfferForSnapshot("confined") opens.
        return ombra::ParseJson(R"({"ok":true,"addons":[{"addon":"callout-captions","state":"ready","name":"Blur",)"
                                R"("version":"1.0.0","link":"github.com/a/b","settings":[],)" + more + "}]}");
    };
    const JsonValue offered = list(R"("newer":"1.1.0")");
    host.list_reply = offered;
    screen.ApplyAddonsReply(&offered);
    screen.SetActiveRail(kRailAddons);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    const auto row = [&]() -> std::shared_ptr<AddonRow> {
        const auto card = PageCard(screen, L"Add-ons");
        REQUIRE(card);
        for (const auto& r : card->rows)
            if (auto a = std::dynamic_pointer_cast<AddonRow>(r); a && a->name == L"Blur") return a;
        return nullptr;
    };
    const auto update = [&]() -> std::shared_ptr<ButtonControl> {
        const auto r = row();
        REQUIRE(r);
        for (const auto& c : r->controls)
            if (auto b = std::dynamic_pointer_cast<ButtonControl>(c); b && b->label == L"Update") return b;
        return nullptr;
    };

    host.link_reply = ombra::ParseJson(R"({"ok":false,"error":"the computer looks offline"})");
    REQUIRE(update());
    update()->on_click();
    CHECK(row()->status == L"the computer looks offline");
    CHECK(row()->tone == AddonRow::Tone::Danger);

    // Gone once the add-on is installed another way, or uninstalled.
    REQUIRE(screen.SeedAddonOfferForSnapshot("confined"));
    std::shared_ptr<AccessCard> access;
    for (const auto& r : PageCard(screen, L"Add-ons")->rows)
        if (auto a = std::dynamic_pointer_cast<AccessCard>(r)) access = a;
    REQUIRE(access);
    access->install->on_click();
    CHECK(row()->status != L"the computer looks offline");
    REQUIRE(update());
    update()->on_click();
    CHECK(row()->status == L"the computer looks offline");
    for (const auto& c : row()->controls)
        if (auto more = std::dynamic_pointer_cast<IconButtonControl>(c)) more->on_click();
    REQUIRE(host.menu_items.size() == 1);
    host.menu_pick(0, -1);
    std::shared_ptr<SettingRow> ask;
    for (const auto& r : PageCard(screen, L"Add-ons")->rows)
        if (auto s = std::dynamic_pointer_cast<SettingRow>(r); s && s->title == L"Uninstall Blur?") ask = s;
    REQUIRE(ask);
    std::dynamic_pointer_cast<ButtonControl>(ask->controls.back())->on_click();
    CHECK(row()->status != L"the computer looks offline");

    // Or once a later list has another version or source of it: changed outside this page.
    const auto apply = [&](const JsonValue& reply) {
        screen.ApplyAddonsReply(&reply);
        screen.SetActiveSubTab(1);  // the page is built again
        screen.SetActiveSubTab(0);
    };
    for (const char* changed : {R"("version":"1.0.1","link":"github.com/a/b")", R"("version":"1.0.0","link":"github.com/a/c")"}) {
        CAPTURE(changed);
        REQUIRE(update());
        update()->on_click();
        apply(offered);
        CHECK(row()->status == L"the computer looks offline");
        apply(ombra::ParseJson(std::string(R"({"ok":true,"addons":[{"addon":"callout-captions","state":"ready",)") +
                               R"("name":"Blur","newer":"1.1.0","settings":[],)" + changed + "}]}"));
        CHECK(row()->status != L"the computer looks offline");
        apply(offered);
    }

    host.link_reply = ombra::ParseJson(R"({"ok":false,"error":"it needs Ombra 9.0.0 or newer"})");
    host.list_reply = list(R"("blocked":"1.1.0","needs_ombra":"9.0.0")");
    REQUIRE(update());
    update()->on_click();
    CHECK(row()->status == L"1.0.0 installed  \u00b7  1.1.0 needs " OMBRA_PRODUCT_NAME " 9.0.0 or newer");
    CHECK(row()->tone != AddonRow::Tone::Danger);
    CHECK_FALSE(update());
}

TEST_CASE("ui: Add-ons install asks with the access card and uninstall asks in place") {
    struct AddonHost : FakeScreenHost {
        std::vector<JsonValue> sent;  // addon_install, addon_install_drop, addon_uninstall
        int lists = 0;
        bool accept = true;
        void RequestAsync(JsonValue req, uint32_t timeout, std::function<void(std::optional<JsonValue>)> cb) override {
            const JsonValue* t = req.Find("type");
            if (t && (t->str == "addon_install" || t->str == "addon_install_drop" || t->str == "addon_uninstall")) {
                sent.push_back(req);
                JsonValue resp = JsonValue::MakeObject();
                resp.Set("ok", JsonValue::MakeBool(accept));
                if (!accept) resp.Set("error", JsonValue::MakeStr("it is running"));
                if (cb) cb(resp);
                return;
            }
            if (t && t->str == "addon_list") { ++lists; return; }
            FakeScreenHost::RequestAsync(std::move(req), timeout, std::move(cb));
        }
    } host;
    SettingsScreen screen(&host);
    JsonValue config = DefaultConfigJson();
    screen.InitSchema(RealSpecs(), &config);
    const JsonValue reply = ombra::ParseJson(R"({"ok":true,"addons":[
        {"addon":"blur","state":"ready","name":"Blur","settings":[]}]})");
    screen.ApplyAddonsReply(&reply);
    screen.SetActiveRail(kRailAddons);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);

    auto rows = [&] {
        auto card = PageCard(screen, L"Add-ons");
        REQUIRE(card);
        return card->rows;
    };
    auto access = [&]() -> std::shared_ptr<AccessCard> {
        for (const auto& r : rows())
            if (auto a = std::dynamic_pointer_cast<AccessCard>(r)) return a;
        return nullptr;
    };
    CHECK_FALSE(access());

    // A full-access offer: Install waits for the trust tick, then sends the offer's token.
    REQUIRE(screen.SeedAddonOfferForSnapshot("full"));
    auto card = access();
    REQUIRE(card);
    REQUIRE(card->trust);
    CHECK_FALSE(card->install->enabled);
    card->trust->on_change(true);
    card = access();
    REQUIRE(card);
    CHECK(card->install->enabled);
    card->install->on_click();
    REQUIRE(host.sent.size() == 1);
    CHECK(host.sent[0].Find("type")->str == "addon_install");
    CHECK(host.sent[0].Find("token")->str == "sample");
    CHECK_FALSE(screen.AddonOfferOpenForTest());
    CHECK(host.lists >= 1);  // the list is asked for again

    // A refused install keeps the card, saying why; Cancel drops the staged copy.
    host.accept = false;
    REQUIRE(screen.SeedAddonOfferForSnapshot("confined"));
    card = access();
    REQUIRE(card);
    CHECK_FALSE(card->trust);  // confined: no tick to give
    card->install->on_click();
    CHECK(screen.AddonOfferOpenForTest());
    card = access();
    REQUIRE(card);
    CHECK(card->error == L"it is running");
    card->cancel->on_click();
    REQUIRE(host.sent.size() == 3);
    CHECK(host.sent[2].Find("type")->str == "addon_install_drop");
    CHECK_FALSE(access());

    // Uninstall: the row's menu, then a question under the row; a refusal keeps the question.
    auto more = [&]() -> std::shared_ptr<IconButtonControl> {
        for (const auto& r : rows())
            if (auto row = std::dynamic_pointer_cast<AddonRow>(r))
                for (const auto& c : row->controls)
                    if (auto b = std::dynamic_pointer_cast<IconButtonControl>(c)) return b;
        return nullptr;
    };
    auto ask = [&]() -> std::shared_ptr<SettingRow> {
        for (const auto& r : rows())
            if (auto row = std::dynamic_pointer_cast<SettingRow>(r); row && row->title == L"Uninstall Blur?") return row;
        return nullptr;
    };
    REQUIRE(more());
    more()->on_click();
    REQUIRE(host.menu_items.size() == 1);
    CHECK(host.menu_items[0].label == L"Uninstall");
    CHECK_FALSE(ask());
    host.menu_pick(0, -1);
    REQUIRE(ask());
    auto go = std::dynamic_pointer_cast<ButtonControl>(ask()->controls.back());
    REQUIRE(go);
    go->on_click();
    REQUIRE(host.sent.size() == 4);
    CHECK(host.sent[3].Find("type")->str == "addon_uninstall");
    CHECK(host.sent[3].Find("addon")->str == "blur");
    REQUIRE(ask());
    CHECK(ask()->note == L"it is running");
    host.accept = true;
    std::dynamic_pointer_cast<ButtonControl>(ask()->controls.back())->on_click();
    CHECK_FALSE(ask());
}

TEST_CASE("ui: Browse lists before its pictures are downloaded, and asks for them once") {
    struct IconHost : FakeScreenHost {
        // addon_catalog. A deque: an answer can ask again, which must not move the callback that is running.
        std::deque<std::pair<JsonValue, std::function<void(std::optional<JsonValue>)>>> asked;
        void RequestAsync(JsonValue req, uint32_t timeout, std::function<void(std::optional<JsonValue>)> cb) override {
            const JsonValue* t = req.Find("type");
            if (t && t->str == "addon_list") return;
            if (t && t->str == "addon_catalog") { asked.emplace_back(std::move(req), std::move(cb)); return; }
            FakeScreenHost::RequestAsync(std::move(req), timeout, std::move(cb));
        }
    } host;
    SettingsScreen screen(&host);
    JsonValue config = DefaultConfigJson();
    screen.InitSchema(RealSpecs(), &config);
    screen.SetActiveRail(kRailAddons);
    screen.SetActiveSubTab(1);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    REQUIRE(host.asked.size() == 1);
    CHECK(host.asked[0].first.Find("refresh")->b);

    const auto row = [&](const wchar_t* name) -> std::shared_ptr<AddonRow> {
        for (const wchar_t* title : {L"Clips", L"Kairo"})
            if (auto card = PageCard(screen, title))
                for (const auto& r : card->rows)
                    if (auto a = std::dynamic_pointer_cast<AddonRow>(r); a && a->name == name) return a;
        return nullptr;
    };
    host.asked[0].second(ombra::ParseJson(R"({"ok":true,"fetch_error":"offline","icons_missing":true,"addons":[
        {"addon":"up","version":"1.0.0","group":"clips","name":"Uploader"},
        {"addon":"cap","version":"1.0.0","group":"clips","name":"Captions"}]})"));
    REQUIRE(row(L"Uploader"));
    CHECK_FALSE(row(L"Uploader")->icon.picture);
    REQUIRE(host.asked.size() == 2);
    CHECK(host.asked[1].first.Find("icons")->b);
    CHECK_FALSE(host.asked[1].first.Find("refresh"));

    // One came, one didn't: it is shown, and nothing asks again. A row that changed version meanwhile
    // keeps its own.
    host.asked[1].second(ombra::ParseJson(R"({"ok":true,"icons_missing":true,"addons":[
        {"addon":"up","version":"1.0.0","group":"clips","name":"Uploader","icon":"sample:full"},
        {"addon":"cap","version":"2.0.0","group":"clips","name":"Captions","icon":"sample:dark"}]})"));
    REQUIRE(host.file_icon_requests.size() == 1);
    CHECK(host.file_icon_requests[0] == std::vector<std::wstring>{L"sample:full"});
    CHECK(host.asked.size() == 2);
}

TEST_CASE("ui: Browse lists the catalog by group and opens the access card under its row") {
    struct CatalogHost : FakeScreenHost {
        std::vector<JsonValue> sent;  // addon_install_offer, addon_fetch_cancel
        int catalogs = 0;
        void RequestAsync(JsonValue req, uint32_t timeout, std::function<void(std::optional<JsonValue>)> cb) override {
            const JsonValue* t = req.Find("type");
            if (t && t->str == "addon_install_offer") {
                sent.push_back(req);
                if (cb) cb(ombra::ParseJson(R"({"ok":true,"token":"t1","addon":"cap","name":"Captions","version":"0.3.1",
                    "access":"confined","scopes":["clip_read"],"clip_actions":[],"games":[]})"));
                return;
            }
            if (t && t->str == "addon_fetch_cancel") { sent.push_back(req); return; }
            if (t && t->str == "addon_catalog") { ++catalogs; return; }
            if (t && t->str == "addon_list") return;
            FakeScreenHost::RequestAsync(std::move(req), timeout, std::move(cb));
        }
    } host;
    SettingsScreen screen(&host);
    JsonValue config = DefaultConfigJson();
    screen.InitSchema(RealSpecs(), &config);
    // A version with a build suffix still compares (and doesn't hang the comparison).
    const JsonValue installed = ombra::ParseJson(R"({"ok":true,"addons":[
        {"addon":"blur","state":"ready","name":"Blur","version":"1.0.0+build","settings":[]},
        {"addon":"up","state":"ready","name":"Uploader","version":"1.0.0","settings":[]},
        {"addon":"events","state":"ready","name":"Events","version":"1.0.0","bundled":true,"settings":[]}]})");
    screen.ApplyAddonsReply(&installed);
    const JsonValue catalog = ombra::ParseJson(R"({"ok":true,"addons":[
        {"addon":"blur","version":"1.0.0","group":"playing","name":"Blur"},
        {"addon":"up","version":"1.10.0","group":"clips","name":"Uploader"},
        {"addon":"cap","version":"0.3.1","group":"clips","name":"Captions"},
        {"addon":"events","version":"1.1.0","group":"playing","name":"Events"},
        {"addon":"odd","version":"2.0","group":"someday","name":"Odd one"}]})");
    screen.ApplyCatalogReply(&catalog);
    screen.SetActiveRail(kRailAddons);
    screen.SetActiveSubTab(1);
    screen.Layout(Rect{0, 0, 1280, 800}, 1.0f);
    CHECK(host.catalogs == 0);  // a reply already applied: Browse doesn't ask again

    auto row = [&](const wchar_t* card, const wchar_t* name) -> std::shared_ptr<AddonRow> {
        auto c = PageCard(screen, card);
        if (!c) return nullptr;
        for (const auto& r : c->rows)
            if (auto a = std::dynamic_pointer_cast<AddonRow>(r); a && a->name == name) return a;
        return nullptr;
    };
    auto button = [](const std::shared_ptr<AddonRow>& r) {
        return r && !r->controls.empty() ? std::dynamic_pointer_cast<ButtonControl>(r->controls.back()) : nullptr;
    };
    REQUIRE(row(L"While you play", L"Blur"));
    CHECK(row(L"While you play", L"Blur")->controls.empty());  // installed, same version
    REQUIRE(row(L"While you play", L"Events"));
    CHECK(row(L"While you play", L"Events")->controls.empty());  // comes with Ombra: no Update of its own
    CHECK(row(L"More", L"Odd one"));                             // an unknown group lists under More
    REQUIRE(button(row(L"Clips", L"Uploader")));
    CHECK(button(row(L"Clips", L"Uploader"))->label == L"Update");  // 1.10.0 > 1.0.0, number by number
    auto install = button(row(L"Clips", L"Captions"));
    REQUIRE(install);
    CHECK(install->label == L"Install");

    // An installed one too new for this Ombra gives way to the version that runs: Install, not Installed.
    const JsonValue ahead = ombra::ParseJson(R"({"ok":true,"addons":[
        {"addon":"blur","state":"too_new","name":"Blur","version":"2.0.0","needs_ombra":"9.0.0","settings":[]}]})");
    screen.ApplyAddonsReply(&ahead);
    screen.SetActiveSubTab(0);
    screen.SetActiveSubTab(1);
    REQUIRE(button(row(L"While you play", L"Blur")));
    CHECK(button(row(L"While you play", L"Blur"))->label == L"Install");

    // The next version needs a newer Ombra: an installed one that works says both, as on Installed;
    // one that doesn't run says only what it needs.
    auto next_needs = [&](const char* state, const char* needs) {
        const JsonValue has = ombra::ParseJson(std::string(R"({"ok":true,"addons":[{"addon":"blur","name":"Blur","version":"1.0.0",)") +
                                               R"("settings":[],"state":")" + state + R"("}]})");
        const JsonValue next = ombra::ParseJson(std::string(R"({"ok":true,"addons":[{"addon":"blur","version":"1.1.0",)") +
                                                R"("group":"playing","name":"Blur","needs_ombra":")" + needs + R"("}]})");
        screen.ApplyAddonsReply(&has);
        screen.ApplyCatalogReply(&next);
        screen.SetActiveSubTab(0);
        screen.SetActiveSubTab(1);
        const auto r = row(L"While you play", L"Blur");
        REQUIRE(r);
        CHECK(r->controls.empty());
        return std::pair(r->status, r->tone == AddonRow::Tone::Warning);
    };
    CHECK(next_needs("ready", "9.0.0") == std::pair(std::wstring(L"1.0.0 installed  \u00b7  1.1.0 needs " OMBRA_PRODUCT_NAME " 9.0.0 or newer"), false));
    CHECK(next_needs("off", "") == std::pair(std::wstring(L"1.0.0 installed  \u00b7  1.1.0 needs a newer " OMBRA_PRODUCT_NAME), false));
    CHECK(next_needs("outdated", "9.0.0") == std::pair(std::wstring(L"Needs " OMBRA_PRODUCT_NAME " 9.0.0 or newer"), true));
    CHECK(next_needs("broken", "9.0.0") == std::pair(std::wstring(L"Needs " OMBRA_PRODUCT_NAME " 9.0.0 or newer"), true));
    screen.ApplyCatalogReply(&catalog);
    screen.ApplyAddonsReply(&installed);
    screen.SetActiveSubTab(0);
    screen.SetActiveSubTab(1);
    install = button(row(L"Clips", L"Captions"));
    REQUIRE(install);

    install->on_click();
    REQUIRE(host.sent.size() == 1);
    CHECK(host.sent[0].Find("addon")->str == "cap");
    CHECK(host.sent[0].Find("version")->str == "0.3.1");
    auto access_in = [&](const wchar_t* title) {
        auto c = PageCard(screen, title);
        if (!c) return false;
        return std::any_of(c->rows.begin(), c->rows.end(), [](const auto& r) { return std::dynamic_pointer_cast<AccessCard>(r) != nullptr; });
    };
    CHECK(access_in(L"Clips"));
    CHECK(row(L"Clips", L"Captions")->controls.empty());  // its card answers, not a second Install

    // Peeking at the installed list keeps the card; it waits on Browse, not on Add-ons.
    screen.SetActiveSubTab(0);
    CHECK_FALSE(access_in(L"Add-ons"));
    screen.SetActiveSubTab(1);
    CHECK(access_in(L"Clips"));
    // Leaving Add-ons drops it.
    screen.SetActiveRail(kRailCapture);
    CHECK_FALSE(screen.AddonOfferOpenForTest());
}

TEST_CASE("ui: an end-aligned menu ends at its anchor's right edge") {
    HeadlessDraw h;
    REQUIRE(h.ok);
    MenuPopup menu;
    MenuItem item;
    item.label = L"Uninstall";
    menu.items = {item};
    menu.end_aligned = true;
    const auto anchor = Rect{900, 100, 928, 128};
    menu.Place(anchor, Rect{0, 0, 1280, 800}, h.theme, 1.0f);
    CHECK(menu.bounds.right == doctest::Approx(anchor.right));
    CHECK(menu.bounds.right - menu.bounds.left > anchor.right - anchor.left);
    MenuPopup plain;
    plain.items = {item};
    plain.Place(anchor, Rect{0, 0, 1280, 800}, h.theme, 1.0f);
    CHECK(plain.bounds.left == doctest::Approx(anchor.left));
}

TEST_CASE("overlay: the user's switch closes it, an app's steal does not") {
    ForegroundChange c;
    c.shown_ms = 10000;
    c.event_ms = 15000;
    c.system_input_ms = 9990;  // the Alt+Z that opened it, nothing since
    CHECK_FALSE(UserMovedForeground(c));  // a client raising itself with no input

    // The user typed in the overlay; the app took the foreground right after.
    c.has_own_input = true;
    c.own_input_ms = 14900;
    c.system_input_ms = 14900;
    CHECK_FALSE(UserMovedForeground(c));
    c.system_input_ms = 14910;  // the same input, stamped a few ms apart by the two clocks
    CHECK_FALSE(UserMovedForeground(c));
    c.system_input_ms = 14900;

    // Alt pressed in the overlay just before (Alt+Tab, Alt+Esc), or Win released (Start).
    ForegroundChange key = c;
    key.has_switch_key = true;
    key.switch_key_ms = 14700;
    CHECK(UserMovedForeground(key));
    key.switch_key_ms = 12000;  // long ago and released
    CHECK_FALSE(UserMovedForeground(key));
    key.switch_key_held = true;  // still held: Alt down, Tab a while later
    CHECK(UserMovedForeground(key));

    // Input the overlay never got: Tab under Alt+Z's Alt, a click on another monitor.
    ForegroundChange elsewhere = c;
    elsewhere.system_input_ms = 14950;
    CHECK(UserMovedForeground(elsewhere));
    elsewhere.event_ms = 17000;  // that input was seconds before the change
    CHECK_FALSE(UserMovedForeground(elsewhere));

    // No overlay input yet, Tab of an Alt held since Alt+Z.
    ForegroundChange fresh;
    fresh.shown_ms = 10000;
    fresh.event_ms = 10600;
    fresh.system_input_ms = 10500;
    CHECK(UserMovedForeground(fresh));

    // GetTickCount wraps every 49.7 days.
    ForegroundChange wrap;
    wrap.shown_ms = 0xFFFFFF00u;
    wrap.event_ms = 0x00000100u;
    wrap.system_input_ms = 0x00000080u;
    CHECK(UserMovedForeground(wrap));
    wrap.system_input_ms = 0xFFFFFE00u;  // before the show
    CHECK_FALSE(UserMovedForeground(wrap));
}

// ---- Arranging the on-screen panels (hud_screen.h) ----

namespace {
struct HudHost : FakeScreenHost {
    ActiveScreen went = ActiveScreen::Hud;
    void SwitchScreen(ActiveScreen s) override { went = s; }
    int  left = 0;
    void LeaveHud() override {
        ++left;
        ScreenHost::LeaveHud();
    }
    int  opened_settings = 0;
    void OpenNotificationSettings() override { ++opened_settings; }
    JsonValue patch;
    std::function<void(std::optional<JsonValue>)> answer;
    void RequestAsync(JsonValue req, uint32_t, std::function<void(std::optional<JsonValue>)> on_result) override {
        if (const JsonValue* p = req.Find("config")) patch = *p;
        answer = std::move(on_result);
    }
};

struct HudBench {
    HeadlessDraw h{1280, 720};
    HudHost      host;
    HudScreen    screen{&host};
    Rect         area = Rect{0, 0, 1280, 720};
    std::optional<Rect> work;  // without the taskbar; none: `area`
    float        scale = 1;

    static JsonValue Panels(const char* game = "") {
        return ombra::ParseJson(std::string(R"({"panels":[
            {"addon":"a.x","id":"one","name":"Ex","title":"One","folder":"","up":false,"panel":{"panel":"one","layout":{"text":"13 : 9"}}},
            {"addon":"a.x","id":"two","name":"Ex","title":"Two","folder":"","up":false,"panel":{"panel":"two","layout":{"text":"Kills"}}},
            {"addon":"b.y","id":"bare","name":"Why","folder":"","up":false}])") + game + "}");
    }
    static JsonValue Config(const char* layout) {
        return ombra::ParseJson(std::string(R"({"config":{"ui.toast_position":"top_left","capture.target":"monitor","ui.hud_layout":)") + layout + "}}");
    }
    void Draw() {
        h.dc->BeginDraw();
        h.dc->Clear(D2D1::ColorF(0, 0, 0, 0));
        h.theme.SetFontScale(scale);
        Canvas canvas = h.Frame();
        screen.Draw(canvas, h.theme, area, work.value_or(area), scale);
        REQUIRE(SUCCEEDED(h.dc->EndDraw()));
    }
    Point Middle(const char* id) {
        const auto r = screen.PanelRect(id);
        REQUIRE(r);
        return Point{(r->left + r->right) / 2, (r->top + r->bottom) / 2};
    }
    void Click(Point at) {
        screen.OnMouseMove(at);
        screen.OnMouseDown(at);
        screen.OnMouseUp(at);
        Draw();
    }
    void Drag(Point from, Point to) {
        screen.OnMouseMove(from);
        screen.OnMouseDown(from);
        screen.OnMouseMove(to);
        Draw();
    }
};
}  // namespace

namespace {
// The overlay's display and, unless `one`, another to its right at 150%, which the game may be on.
struct HudSidesBench : HudBench {
    bool        one = false;
    size_t      game = 0;
    std::vector<ombra::ActiveDisplay> on{{R"(\\?\DISPLAY#AAA0001#1)", "Desk", "first", false, {}}, {R"(\\?\DISPLAY#BBB0002#2)", "Side", "second", false, {}}};

    void Draw() {
        HudDisplays d;
        d.on   = on;
        d.game = game;
        const Rect own{0, 0, 1280, 720}, other = Rect{1280, 0, 2560, 720};
        d.sides.push_back({"first", own, own, own, 1});
        if (one) d.on.pop_back();
        else d.sides.push_back({"second", other, other, other, 1.5f});
        h.dc->BeginDraw();
        h.dc->Clear(D2D1::ColorF(0, 0, 0, 0));
        h.theme.SetFontScale(1);
        Canvas canvas = h.Frame();
        screen.Draw(canvas, h.theme, d);
        if (!one) screen.DrawSide(canvas, h.theme, 1);
        D2D1::Matrix3x2F left;
        h.dc->GetTransform(&left);
        CHECK(left.IsIdentity());
        REQUIRE(SUCCEEDED(h.dc->EndDraw()));
    }
    void Drop(const char* id, Point to) {
        const Point from = Middle(id);
        screen.OnMouseMove(from);
        screen.OnMouseDown(from);
        screen.OnMouseMove(to);
        Draw();
        screen.OnMouseUp(to);
        Draw();
    }
};
}  // namespace

TEST_CASE("hud screen: only a panel that can be up outside games asks when, and not in one game's layout") {
    HudBench  b;
    JsonValue panels = HudBench::Panels(R"(,"game":{"exe":"cs2.exe","name":"Counter-Strike 2"})");
    JsonValue list   = *panels.Find("panels");
    list.arr[0].Set("desktop", JsonValue::MakeBool(true));
    panels.Set("panels", list);
    REQUIRE(b.screen.Open(panels, HudBench::Config("[]"), nullptr));
    b.Draw();
    b.Click(b.Middle("two"));
    CHECK_FALSE(b.screen.ControlForTest("when"));
    b.Click(b.Middle("one"));
    auto* when = static_cast<SegmentedControl*>(b.screen.ControlForTest("when"));
    REQUIRE(when);
    CHECK(when->selected == 0);
    when->on_change(1);
    b.Draw();
    CHECK(b.screen.Edit().Get(0).always);
    CHECK(b.screen.Dirty());
    static_cast<SegmentedControl*>(b.screen.ControlForTest("game"))->on_change(1);
    b.Draw();
    CHECK_FALSE(b.screen.ControlForTest("when"));
}

TEST_CASE("hud screen: a panel dragged to another display is put there, and back on the game's it names none") {
    HudSidesBench b;
    REQUIRE(b.h.ok);
    REQUIRE(b.screen.Open(HudBench::Panels(), HudBench::Config(R"([{"game":"","panels":[{"addon":"a.x","id":"one","spot":"top_right"}]}])")));
    b.Draw();
    b.Drop("one", Point{1300, 700});
    ombra::HudPanel how = b.screen.Edit().Get(0);
    CHECK(how.spot == "bottom_left");
    CHECK(how.display == R"(\\?\DISPLAY#BBB0002#2)");
    CHECK(how.display_name == "Side");
    CHECK_FALSE(how.display_alike);
    CHECK(b.Middle("one").x > 1280);
    CHECK(b.Middle("one").x < 1500);
    CHECK(b.Middle("one").y > 600);

    b.Drop("one", Point{1270, 20});
    how = b.screen.Edit().Get(0);
    CHECK(how.spot == "top_right");
    CHECK(how.display.empty());
    CHECK(how.display_name.empty());
    CHECK_FALSE(b.screen.Edit().Dirty());

    // Only the display changes: the same spot across.
    b.Drop("one", Point{2550, 20});
    CHECK(b.screen.Edit().Get(0).spot == "top_right");
    CHECK(b.screen.Edit().Get(0).display_name == "Side");
}

TEST_CASE("hud screen: with the game on another display, panels that name none are arranged there") {
    HudSidesBench b;
    b.game = 1;
    REQUIRE(b.h.ok);
    REQUIRE(b.screen.Open(HudBench::Panels(), HudBench::Config(R"([{"game":"","panels":[{"addon":"a.x","id":"one","spot":"top_left"}]}])")));
    b.Draw();
    CHECK(b.Middle("one").x > 1280);
    CHECK(b.screen.ToastRect()->left >= 1280);
    b.Drop("one", Point{10, 10});
    CHECK(b.screen.Edit().Get(0).display_name == "Desk");
    CHECK(b.Middle("one").x < 1280);
}

TEST_CASE("hud screen: a panel whose display is off stands last on the game's and keeps its own") {
    HudSidesBench b;
    b.one = true;
    REQUIRE(b.h.ok);
    REQUIRE(b.screen.Open(HudBench::Panels(), HudBench::Config(R"([{"game":"","panels":[
        {"addon":"a.x","id":"one","spot":"top_right","display":"\\\\?\\DISPLAY#BBB0002#2","display_name":"Side"},
        {"addon":"a.x","id":"two","spot":"top_right"}]}])")));
    b.Draw();
    CHECK(b.Middle("one").x < 1280);
    CHECK(b.Middle("one").y > b.Middle("two").y);

    b.Drop("one", Point{1270, 710});
    CHECK(b.screen.Edit().Get(0).spot == "bottom_right");
    CHECK(b.screen.Edit().Get(0).display_name == "Side");

    // It is back: there at once.
    b.one = false;
    b.Draw();
    CHECK(b.Middle("one").x > 1280);
}

TEST_CASE("hud screen: an open Display menu still means its own displays once one is unplugged") {
    HudSidesBench b;
    b.on.push_back({R"(\\?\DISPLAY#CCC0003#3)", "Third", "third", false, {}});
    REQUIRE(b.h.ok);
    REQUIRE(b.screen.Open(HudBench::Panels(), HudBench::Config("[]")));
    const auto draw = [&](bool all) {
        HudDisplays d;
        const Rect own{0, 0, 1280, 720}, second = Rect{1280, 0, 2560, 720}, third = Rect{2560, 0, 3840, 720};
        d.on = b.on;
        d.sides.push_back({"first", own, own, own, 1});
        if (all) d.sides.push_back({"second", second, second, second, 1});
        else d.on.erase(d.on.begin() + 1);
        if (!all) d.on.back().device = "second";  // Windows hands the names out anew
        d.sides.push_back({d.on.back().device, third, third, third, 1});
        b.h.dc->BeginDraw();
        Canvas canvas = b.h.Frame();
        b.screen.Draw(canvas, b.h.theme, d);
        REQUIRE(SUCCEEDED(b.h.dc->EndDraw()));
    };
    draw(true);
    b.screen.OnMouseDown(b.Middle("one"));
    b.screen.OnMouseUp(b.Middle("one"));
    draw(true);
    auto* menu = dynamic_cast<SelectControl*>(b.screen.ControlForTest("display:menu"));
    REQUIRE(menu);
    REQUIRE(menu->on_open);
    menu->on_open(*menu);
    REQUIRE(b.host.dropdown_options == std::vector<std::wstring>{L"Game's display", L"Side", L"Third"});
    const auto pick = b.host.dropdown_pick;
    draw(false);
    pick(1);  // gone, though another has its device name now
    CHECK(b.screen.Edit().Get(0).display.empty());
    pick(2);
    CHECK(b.screen.Edit().Get(0).display_name == "Third");
}

TEST_CASE("hud screen: another display of the same model as the one a panel is put on is remembered") {
    HudSidesBench b;
    b.on = {{R"(\\?\DISPLAY#AAA0001#1)", "Desk", "first", false, {}}, {R"(\\?\DISPLAY#AAA0001#2)", "Desk", "second", false, {}}};
    REQUIRE(b.h.ok);
    REQUIRE(b.screen.Open(HudBench::Panels(), HudBench::Config("[]")));
    b.Draw();
    b.Drop("one", Point{1300, 700});
    CHECK(b.screen.Edit().Get(0).display_alike);
}

TEST_CASE("hud screen: a dragged panel lands in the spot and place it is let go over") {
    HudBench b;
    REQUIRE(b.h.ok);
    // The one that names no spot goes to the corner the notifications don't use.
    REQUIRE(b.screen.Open(HudBench::Panels(), HudBench::Config(R"([{"game":"","panels":[{"addon":"a.x","id":"two","spot":"bottom_left"}]}])")));
    b.Draw();
    CHECK(b.Middle("one").x > 640);
    CHECK(b.Middle("one").y < 360);
    CHECK(b.Middle("bare").x > 640);  // its add-on's name stands in for it
    CHECK(b.Middle("two").x < 640);
    CHECK_FALSE(b.screen.Edit().Dirty());

    b.Drag(b.Middle("two"), Point{640, 700});
    CHECK(b.screen.Dragging());
    CHECK_FALSE(b.screen.Edit().Dirty());  // not before it is let go
    b.screen.OnMouseUp(Point{640, 700});
    b.Draw();
    CHECK(b.screen.Edit().Get(1).spot == "bottom_center");
    CHECK(b.screen.Selected() == 1);

    // Above another in its spot: before it.
    const auto one = *b.screen.PanelRect("one");
    b.Drag(b.Middle("two"), Point{1200, one.top + 1});
    b.screen.OnMouseUp(Point{1200, one.top + 1});
    b.Draw();
    CHECK(b.Middle("two").y < b.Middle("one").y);

    // Taken away mid-drag, or Esc: it stays where it was.
    b.screen.Escape();
    const auto before = b.screen.Edit().Get(0).spot;
    b.Drag(b.Middle("one"), Point{100, 700});
    b.screen.OnMouseUp(Point{-1, -1});
    CHECK(b.screen.Edit().Get(0).spot == before);
    b.Draw();
    b.Drag(b.Middle("one"), Point{100, 700});
    b.screen.Escape();
    CHECK_FALSE(b.screen.Dragging());
    b.screen.OnMouseUp(Point{100, 700});
    CHECK(b.screen.Edit().Get(0).spot == before);
}

TEST_CASE("hud screen: the arrows take a panel past its neighbour, then to the next spot") {
    HudBench b;
    REQUIRE(b.h.ok);
    const auto spot  = [&](size_t i) { return b.screen.Edit().Get(i).spot; };
    const auto focus = [&](const char* id) {  // and selects it
        for (int n = 0; n < 40; ++n) {
            b.screen.MoveFocus(false);
            b.Draw();
            if (b.screen.FocusedForTest()) continue;
            b.screen.OnKeyDown(VK_RETURN);
            b.Draw();
            const size_t want = std::string(id) == "one" ? 0 : std::string(id) == "two" ? 1 : 2;
            if (b.screen.Selected() == want) return;
        }
        FAIL("never focused: " << id);
    };

    // "one" and "bare" name no spot, so both are in the top right.
    REQUIRE(b.screen.Open(HudBench::Panels(), HudBench::Config(R"([{"game":"","panels":[{"addon":"a.x","id":"one"},{"addon":"a.x","id":"two","hidden":true},{"addon":"b.y","id":"bare"}]}])")));
    b.Draw();
    REQUIRE(b.Middle("one").y < b.Middle("bare").y);
    focus("one");
    CHECK(b.screen.OnKeyDown(VK_UP));  // at the edge already
    CHECK_FALSE(b.screen.Edit().Dirty());
    CHECK(b.screen.OnKeyDown(VK_DOWN));  // the hidden one between them takes no press
    b.Draw();
    CHECK(b.Middle("one").y > b.Middle("bare").y);
    CHECK(spot(0).empty());
    CHECK(b.screen.OnKeyDown(VK_UP));
    b.Draw();
    CHECK(b.Middle("one").y < b.Middle("bare").y);
    CHECK_FALSE(b.screen.Edit().Dirty());

    // Held: no Draw in between.
    CHECK(b.screen.OnKeyDown(VK_DOWN));
    CHECK(b.screen.OnKeyDown(VK_DOWN));
    b.Draw();
    CHECK(spot(0) == "bottom_right");
    CHECK(spot(2).empty());

    // From the bottom the edge is below, and one arriving stands furthest from it.
    REQUIRE(b.screen.Open(HudBench::Panels(), HudBench::Config(R"([{"game":"","panels":[{"addon":"a.x","id":"one","spot":"bottom_left"},{"addon":"a.x","id":"two","spot":"top_left"}]}])")));
    b.Draw();
    focus("two");
    CHECK(b.screen.OnKeyDown(VK_DOWN));
    b.Draw();
    CHECK(spot(1) == "bottom_left");
    CHECK(b.Middle("two").y < b.Middle("one").y);
    CHECK(b.screen.OnKeyDown(VK_DOWN));
    b.Draw();
    CHECK(b.Middle("two").y > b.Middle("one").y);
    CHECK(b.screen.OnKeyDown(VK_DOWN));
    b.Draw();
    CHECK(b.Middle("two").y > b.Middle("one").y);
    CHECK(b.screen.OnKeyDown(VK_UP));
    CHECK(b.screen.OnKeyDown(VK_UP));
    b.Draw();
    CHECK(spot(1) == "top_left");
    CHECK(b.screen.OnKeyDown(VK_RIGHT));
    CHECK(spot(1) == "top_center");

    // Taken into a full spot it isn't on screen, and pushes nothing out from there.
    REQUIRE(b.screen.Open(HudBench::Panels(), HudBench::Config(R"([{"game":"","panels":[{"addon":"a.x","id":"one","spot":"top_left"},{"addon":"a.x","id":"two","spot":"top_center"},{"addon":"b.y","id":"bare","hidden":true}]}])")));
    b.Draw();
    const auto one = *b.screen.PanelRect("one"), two = *b.screen.PanelRect("two");
    b.area.bottom = one.bottom - one.top + two.bottom - two.top - 1;  // a pixel short of both
    b.Draw();
    REQUIRE(b.screen.PanelRect("one"));
    focus("two");
    CHECK(b.screen.OnKeyDown(VK_LEFT));
    b.Draw();
    REQUIRE_FALSE(b.screen.PanelRect("two"));
    CHECK(b.screen.OnKeyDown(VK_UP));
    b.Draw();
    CHECK(b.screen.PanelRect("one"));
    CHECK(b.screen.Edit().Places()[0].panel == 0);
    CHECK(b.screen.OnKeyDown(VK_RIGHT));
    b.Draw();
    CHECK(b.screen.PanelRect("two"));
}

TEST_CASE("hud screen: Save sends the whole layout, and leaving with changes asks first") {
    HudBench b;
    REQUIRE(b.h.ok);
    const char* saved = R"([{"game":"","panels":[{"addon":"off.z","id":"kept","spot":"top_left"}]},{"game":"other.exe","panels":[]}])";
    REQUIRE(b.screen.Open(HudBench::Panels(), HudBench::Config(saved)));
    b.Draw();
    b.screen.Escape();
    CHECK(b.host.went == ActiveScreen::Home);
    CHECK(b.host.modal_count == 0);

    std::optional<JsonValue> now;
    b.screen.on_saved = [&](const std::string&, const JsonValue& v) { now = v; };
    b.screen.MoveFocus(false);
    b.Draw();
    REQUIRE(b.screen.OnKeyDown(VK_DELETE));  // the first panel, hidden by key
    b.Draw();
    CHECK(b.screen.Edit().Dirty());
    b.screen.Escape();
    CHECK(b.host.modal_count == 1);

    const auto save = [&] {
        for (int i = 0; i < 40 && !b.host.answer; ++i) {
            b.screen.MoveFocus(false);
            Control* c = b.screen.FocusedForTest();
            const auto* button = dynamic_cast<ButtonControl*>(c);
            if (button && button->kind == ButtonControl::Kind::Primary) b.screen.OnKeyDown(VK_RETURN);
        }
        REQUIRE(b.host.answer);
    };
    save();
    const JsonValue* sent = b.host.patch.Find("ui.hud_layout");
    REQUIRE(sent);
    std::string err;
    CHECK(ombra::ValidateHudLayout(*sent, err));
    const auto layout = ombra::ParseHudLayout(*sent);
    REQUIRE(layout.size() == 2);  // the other game's is still there
    CHECK(std::any_of(layout[0].panels.begin(), layout[0].panels.end(), [](const auto& p) { return p.addon == "off.z"; }));

    std::exchange(b.host.answer, nullptr)(std::nullopt);  // refused: the edits stay
    CHECK(b.screen.Edit().Dirty());
    CHECK_FALSE(now);
    b.Draw();
    save();
    std::exchange(b.host.answer, nullptr)(ombra::ParseJson(R"({"ok":true})"));
    CHECK_FALSE(b.screen.Edit().Dirty());
    CHECK(now);

    // An answer that comes after the screen was opened again is not that opening's.
    b.Draw();
    b.screen.MoveFocus(false);
    b.screen.OnKeyDown(VK_DELETE);
    b.Draw();
    save();
    REQUIRE(b.screen.Open(HudBench::Panels(), HudBench::Config("[]")));
    std::exchange(b.host.answer, nullptr)(std::nullopt);
    b.Draw();
    CHECK_FALSE(b.screen.Edit().Dirty());
}

TEST_CASE("hud screen: a drop back in place, Discard and a pressed button leave nothing behind") {
    HudBench b;
    REQUIRE(b.h.ok);
    REQUIRE(b.screen.Open(HudBench::Panels(), HudBench::Config(R"([{"game":"","panels":[{"addon":"a.x","id":"one","spot":"top_left"},
        {"addon":"a.x","id":"two","spot":"bottom_right"},{"addon":"b.y","id":"bare","spot":"top_right","hidden":true}]}])")));
    b.Draw();
    const auto one = b.Middle("one");
    b.Drag(one, Point{one.x + 20, one.y});
    REQUIRE(b.screen.Dragging());
    b.screen.OnMouseUp(Point{one.x + 20, one.y});
    b.Draw();
    CHECK_FALSE(b.screen.Edit().Dirty());

    // Hidden by a button that had the keys: they are gone when it shows for the next panel.
    b.Click(b.Middle("one"));
    const auto press = [&](const wchar_t* label) {
        for (int i = 0; i < 40; ++i) {
            b.screen.MoveFocus(false);
            const auto* button = dynamic_cast<ButtonControl*>(b.screen.FocusedForTest());
            if (!button || button->label != label) continue;
            b.screen.OnKeyDown(VK_RETURN);
            b.Draw();
            return true;
        }
        return false;
    };
    REQUIRE(press(L"Hide"));
    CHECK_FALSE(b.screen.PanelRect("one"));
    b.Click(b.Middle("two"));
    CHECK_FALSE(b.screen.FocusedForTest());
    b.screen.OnKeyDown(VK_RETURN);
    b.Draw();
    CHECK(b.screen.PanelRect("two"));

    // Shown, which selects it, then discarded: the hidden list is back.
    REQUIRE(press(L"Discard"));
    b.screen.OnMouseDown(Point{640, 40});
    b.screen.OnMouseUp(Point{640, 40});
    b.Draw();
    REQUIRE(press(L"Show"));
    REQUIRE(b.screen.Selected());
    REQUIRE(press(L"Discard"));
    CHECK_FALSE(b.screen.Edit().Dirty());
    CHECK_FALSE(b.screen.Selected());
    CHECK_FALSE(b.screen.PanelRect("bare"));

    // Esc while a save is on its way waits for the answer.
    b.Click(b.Middle("two"));
    REQUIRE(press(L"Hide"));
    REQUIRE(press(L"Save"));
    REQUIRE(b.host.answer);
    b.screen.Escape();
    CHECK(b.host.modal_count == 0);
    CHECK(b.host.went == ActiveScreen::Hud);
    std::exchange(b.host.answer, nullptr)(ombra::ParseJson(R"({"ok":true})"));
    CHECK(b.host.went == ActiveScreen::Home);
}

TEST_CASE("hud screen: a change undone while it is being saved is asked about, not left stored") {
    HudBench b;
    REQUIRE(b.h.ok);
    REQUIRE(b.screen.Open(HudBench::Panels(), HudBench::Config("[]")));
    b.Draw();
    const auto press = [&](const wchar_t* label) {
        for (int i = 0; i < 40; ++i) {
            b.screen.MoveFocus(false);
            const auto* button = dynamic_cast<ButtonControl*>(b.screen.FocusedForTest());
            if (!button || button->label != label) continue;
            b.screen.OnKeyDown(VK_RETURN);
            b.Draw();
            return true;
        }
        return false;
    };
    b.Click(b.Middle("one"));
    REQUIRE(press(L"Hide"));
    REQUIRE(press(L"Save"));
    REQUIRE(b.host.answer);
    REQUIRE(press(L"Reset layout"));
    CHECK_FALSE(b.screen.Edit().Dirty());
    b.screen.Escape();
    CHECK(b.host.went == ActiveScreen::Hud);
    std::exchange(b.host.answer, nullptr)(ombra::ParseJson(R"({"ok":true})"));
    CHECK(b.screen.Edit().Dirty());
    CHECK(b.host.modal_count == 1);  // the fake host confirms it
}

namespace {
// a.x: general settings of every type, more than fit, and two games' own. b.y: none.
JsonValue HudAddons() {
    return ombra::ParseJson(R"({"addons":[{"addon":"a.x","settings":[
        {"id":"bars","type":"checkbox","title":"Bars","default":true},
        {"id":"units","type":"dropdown","title":"Units","default":"c","options":[{"value":"c","title":"C"},{"value":"f","title":"F"}]},
        {"id":"many","type":"dropdown","title":"Many","default":"1","options":[{"value":"1","title":"One"},{"value":"2","title":"Two"},
            {"value":"3","title":"Three"},{"value":"4","title":"Four"}]},
        {"id":"lines","type":"number","title":"Lines","default":4,"min":1,"max":8,"step":1},
        {"id":"tag","type":"text","title":"Tag","default":"","max_length":5},
        {"id":"note","type":"info","title":"A line of text."},
        {"id":"ace","type":"event","title":"Ace","default":"clip","kind":"kill"},
        {"id":"cs","type":"checkbox","title":"On","default":true},{"id":"bomb","type":"checkbox","title":"Bomb","default":true},
        {"id":"val","type":"checkbox","title":"On","default":true},{"id":"spike","type":"checkbox","title":"Spike","default":true}],
        "game_settings":[{"game":"cs2.exe","title":"CS","switch":"cs","settings":["bomb"]},
                         {"game":"val.exe","title":"VAL","switch":"val","settings":["spike"]}]},
        {"addon":"b.y","settings":[{"id":"note","type":"info","title":"Nothing to set."}]}]})");
}
JsonValue HudAddonConfig() {
    return ombra::ParseJson(R"({"config":{"ui.toast_position":"top_left","capture.target":"monitor","ui.hud_layout":[],
        "addons":{"a.x":{"spike":false,"units":"f","gone":3,"lines":99},"other":{"k":1}}}})");
}
struct HudSetsBench : HudBench {
    HudSetsBench(const char* game = "") {
        REQUIRE(h.ok);
        const JsonValue addons = HudAddons();
        REQUIRE(screen.Open(Panels(game), HudAddonConfig(), &addons));
        Draw();
    }
    static Point Centre(const Control& c) {
        return Point{(c.bounds.left + c.bounds.right) / 2, (c.bounds.top + c.bounds.bottom) / 2};
    }
    Control& At(const std::string& name) {
        Control* c = screen.ControlForTest(name);
        REQUIRE(c);
        return *c;
    }
    void Tab() {
        Click(Middle("one"));
        const auto r = At("tabs").bounds;
        Click(Point{r.right - 10, (r.top + r.bottom) / 2});
        REQUIRE(static_cast<SegmentedControl&>(At("tabs")).selected == 1);
    }
    void Answer(const char* json) { std::exchange(host.answer, nullptr)(ombra::ParseJson(json)); }
};
}  // namespace

TEST_CASE("hud screen: opened for an add-on, its first panel that shows is selected, and leaving goes back") {
    HudBench b;
    REQUIRE(b.screen.Open(HudBench::Panels(), HudBench::Config(R"([{"game":"","panels":[{"addon":"a.x","id":"one","spot":"top_left","hidden":true}]}])")));
    CHECK(b.screen.Has("a.x"));
    CHECK_FALSE(b.screen.Has("c.z"));
    b.screen.SelectAddon("a.x");
    b.Draw();
    CHECK(b.screen.SelectedForTest() == "two");
    b.screen.Escape();
    CHECK(b.host.left == 1);

    // All of its panels hidden: the card lists them instead.
    REQUIRE(b.screen.Open(HudBench::Panels(), HudBench::Config(R"([{"game":"","panels":[{"addon":"b.y","id":"bare","spot":"top_left","hidden":true}]}])")));
    b.screen.SelectAddon("b.y");
    b.Draw();
    CHECK(b.screen.SelectedForTest().empty());
    CHECK(b.screen.ControlForTest("show:b.y/bare"));
}

TEST_CASE("hud screen: the add-on settings tab shows for an add-on with settings, only those that count here") {
    HudSetsBench b;
    b.Click(b.Middle("bare"));
    CHECK_FALSE(b.screen.ControlForTest("tabs"));
    b.Tab();
    CHECK(b.screen.ControlForTest("set:a.x/bars#checkbox"));
    CHECK_FALSE(b.screen.ControlForTest("set:a.x/bomb#checkbox"));
    CHECK_FALSE(b.screen.ControlForTest("set:a.x/spike#checkbox"));
    CHECK(static_cast<SegmentedControl&>(b.At("set:a.x/units#dropdown")).selected == 1);
    CHECK(static_cast<SliderControl&>(b.At("set:a.x/lines#number")).value == 4);  // 99 doesn't fit
    CHECK(b.screen.ControlForTest("set:a.x/many#dropdown:menu"));
    CHECK_FALSE(b.screen.Dirty());
    const auto tabs = b.At("tabs").bounds;
    b.Click(Point{tabs.left + 10, (tabs.top + tabs.bottom) / 2});
    CHECK(b.At("tabs").bounds.top == tabs.top);  // the card keeps its height
    CHECK_FALSE(b.screen.ControlForTest("set:a.x/bars#checkbox"));

    HudSetsBench in_game(R"(,"game":{"exe":"CS2.exe","name":"CS"})");
    in_game.Tab();
    CHECK(in_game.At("set:a.x/bomb#checkbox").enabled);
    CHECK_FALSE(in_game.screen.ControlForTest("set:a.x/spike#checkbox"));

    // No list from the engine: the layout can still be changed.
    HudBench plain;
    REQUIRE(plain.screen.Open(HudBench::Panels(), HudAddonConfig()));
    plain.Draw();
    plain.Click(plain.Middle("one"));
    CHECK_FALSE(plain.screen.ControlForTest("tabs"));
}

TEST_CASE("hud screen: add-on settings are saved whole, on their own key, and undone by hand they are no edit") {
    HudSetsBench b;
    b.Tab();
    const auto bars = [&] { b.Click(HudSetsBench::Centre(b.At("set:a.x/bars#checkbox"))); };
    bars();
    CHECK(b.screen.Dirty());
    bars();
    CHECK_FALSE(b.screen.Dirty());
    bars();
    b.screen.Escape();
    CHECK(b.host.modal_count == 1);
    b.host.went = ActiveScreen::Hud;

    std::vector<std::pair<std::string, JsonValue>> now;
    b.screen.on_saved = [&](const std::string& key, const JsonValue& v) { now.emplace_back(key, v); };
    const auto save = [&] { b.Click(HudSetsBench::Centre(b.At("save"))); REQUIRE(b.host.answer); };
    save();
    CHECK_FALSE(b.host.patch.Find("ui.hud_layout"));
    const JsonValue* sent = b.host.patch.Find("addons");
    REQUIRE(sent);
    CHECK(ombra::JsonEquals(*sent, ombra::ParseJson(R"({"a.x":{"spike":false,"units":"f","bars":false}})")));

    // Undone while it was being saved: still to be saved the other way.
    bars();
    CHECK_FALSE(b.screen.Dirty());
    b.Answer(R"({"ok":true,"rejected":[]})");
    REQUIRE(now.size() == 1);
    CHECK(now[0].first == "addons");
    CHECK(now[0].second.Find("other"));  // the other add-ons' are there
    CHECK(now[0].second.Find("a.x")->Find("bars")->b == false);
    CHECK(b.screen.Dirty());
    b.Draw();
    b.Click(HudSetsBench::Centre(b.At("discard")));
    CHECK_FALSE(b.screen.Dirty());
    CHECK_FALSE(static_cast<SwitchControl&>(b.At("set:a.x/bars#checkbox")).on);

    // One key taken, the other refused, which the engine calls ok.
    bars();
    b.Click(b.Middle("two"));
    b.Click(HudSetsBench::Centre(b.At("hide")));
    REQUIRE(b.screen.Edit().Dirty());
    now.clear();
    save();
    CHECK(b.host.patch.Find("ui.hud_layout"));
    b.Answer(R"({"ok":true,"rejected":[{"key":"addons","reason":"no"}]})");
    CHECK_FALSE(b.screen.Edit().Dirty());
    CHECK(b.screen.Settings().Dirty());
    REQUIRE(now.size() == 1);
    CHECK(now[0].first == "ui.hud_layout");
}

TEST_CASE("hud screen: a panel is drawn anew once its add-on's settings are saved") {
    HudSetsBench b;
    const auto   ask = [&] {
        b.host.answer = nullptr;
        b.screen.OnStatusTick();
        return static_cast<bool>(b.host.answer);
    };
    const auto width = [&] {
        b.Draw();
        const auto r = b.screen.PanelRect("one");
        REQUIRE(r);
        return r->right - r->left;
    };
    const auto one = [](const std::string& text) {
        return R"({"ok":true,"panels":[{"addon":"a.x","id":"one","name":"Ex","folder":"","up":true,"panel":{"panel":"one","layout":{"text":")" + text +
               R"("}}}]})";
    };
    const std::string wide = one("A much longer line than it had before"), narrow = one("i");
    b.Draw();
    // Settings may have been saved just before it opened; then it stops asking.
    int looks = 0;
    for (; looks < 100 && ask(); ++looks) b.Answer(R"({"ok":true,"panels":[]})");
    CHECK(looks > 0);
    CHECK(looks < 100);

    b.Tab();
    b.Click(HudSetsBench::Centre(b.At("set:a.x/bars#checkbox")));
    b.Click(HudSetsBench::Centre(b.At("save")));
    REQUIRE(b.host.answer);
    b.Answer(R"({"ok":true,"rejected":[]})");
    const float before = width();
    REQUIRE(ask());
    const auto first = b.host.answer;
    CHECK_FALSE(ask());  // one question at a time
    first(ombra::ParseJson(wide));
    const float after = width();
    CHECK(after > before + 50);
    CHECK(b.screen.PanelRect("two"));  // one the answer leaves out stays
    CHECK_FALSE(b.screen.Dirty());

    // Unanswered, or answered while a panel is held: asked again, however often.
    for (int i = 0; i < 100; ++i) {
        REQUIRE(ask());
        b.host.answer(std::nullopt);
    }
    REQUIRE(ask());
    const auto held = b.host.answer;
    const auto at   = b.Middle("one");
    b.screen.OnMouseDown(at);
    held(ombra::ParseJson(narrow));
    CHECK(width() == after);
    b.screen.OnMouseUp(at);
    REQUIRE(ask());

    // An answer from before the screen was left and opened again changes nothing.
    const auto late = b.host.answer;
    b.screen.Close();
    REQUIRE(b.screen.Open(HudBench::Panels(), HudBench::Config("[]")));
    const float reopened = width();
    late(ombra::ParseJson(wide));
    CHECK(width() == reopened);
}

TEST_CASE("hud screen: the settings tab scrolls, and what is scrolled out takes no click") {
    HudSetsBench b(R"(,"game":{"exe":"cs2.exe","name":"CS"})");
    b.Tab();
    const Rect        view = b.screen.SettingsViewForTest();
    const Control&    bomb = b.At("set:a.x/bomb#checkbox");
    const Control&    below = b.At("set:a.x/cs#checkbox");
    REQUIRE(below.bounds.top > view.bottom);
    b.Click(HudSetsBench::Centre(below));  // on the footer
    CHECK_FALSE(b.screen.Dirty());

    b.screen.OnMouseMove(Point{view.left + 40, view.top + 40});
    REQUIRE(b.screen.OnMouseWheel(-20));
    b.Draw();
    CHECK(bomb.bounds.bottom <= view.bottom);
    b.Click(HudSetsBench::Centre(bomb));
    CHECK(b.screen.Dirty());
    b.Click(HudSetsBench::Centre(b.At("discard")));

    // Tab brings a row back into view.
    const Control& bars = b.At("set:a.x/bars#checkbox");
    REQUIRE(bars.bounds.bottom < view.top);
    for (int i = 0; i < 40 && !bars.focused; ++i) b.screen.MoveFocus(false);
    REQUIRE(bars.focused);
    b.Draw();
    CHECK(bars.bounds.top >= view.top);

    // Hover follows the rows under a still mouse.
    const Point over = HudSetsBench::Centre(bars);
    b.screen.OnMouseMove(over);
    CHECK(bars.hovered);
    b.screen.OnMouseWheel(-20);
    CHECK_FALSE(bars.hovered);
}

TEST_CASE("hud screen: a text setting is typed into, up to its bytes, and Esc ends only that") {
    HudSetsBench b;
    b.Tab();
    CHECK_FALSE(b.screen.OnChar(L'x'));
    auto& tag = static_cast<TextFieldControl&>(b.At("set:a.x/tag#text"));
    b.Click(HudSetsBench::Centre(tag));
    REQUIRE(tag.focused);
    const auto type = [&](wchar_t ch) {
        CHECK(b.screen.OnChar(ch));
        b.Draw();
    };
    type(L'a');
    type(L'\u00e9');
    type(L'\u00e9');
    CHECK(tag.text == L"a\u00e9\u00e9");
    type(L'z');  // the sixth byte
    CHECK(tag.text == L"a\u00e9\u00e9");
    CHECK(tag.Caret() == 3);
    REQUIRE(b.screen.OnKeyDown(VK_BACK));
    b.Draw();
    CHECK(b.screen.OnPaste(L"bcd"));
    b.Draw();
    CHECK(tag.text == L"a\u00e9" L"bc");
    // An emoji comes in two halves. The first of one that doesn't fit is refused at once, and so is the rest.
    b.screen.OnKeyDown(VK_BACK);
    b.Draw();
    b.screen.OnKeyDown(VK_BACK);
    b.Draw();
    REQUIRE(tag.text == L"a\u00e9");
    type(L'\xD83D');
    type(L'\xDE00');
    CHECK(tag.text == L"a\u00e9");
    b.screen.OnKeyDown(VK_BACK);
    b.Draw();
    type(L'\xD83D');
    type(L'\xDE00');
    CHECK(tag.text == L"a\xD83D\xDE00");
    b.screen.Escape();
    CHECK_FALSE(tag.focused);
    CHECK(b.host.modal_count == 0);
    CHECK(b.screen.Dirty());
    b.screen.Escape();
    CHECK(b.host.modal_count == 1);
}

TEST_CASE("hud screen: an add-on's template is typed in its card, and saved") {
    HudBench b;
    REQUIRE(b.h.ok);
    const JsonValue addons = ombra::ParseJson(R"({"addons":[{"addon":"a.x","settings":[
        {"id":"line","type":"template","title":"Text","default":"{fps} fps","max_length":16,"variables":[
            {"id":"fps","title":"FPS","sample":"144"},{"id":"temp","title":"GPU temperature","sample":"62"},
            {"id":"clock","title":"GPU memory clock","sample":"2000"},{"id":"lost","title":"Frames lost","sample":"0"}]},
        {"id":"bars","type":"checkbox","title":"Bars","default":true}]}]})");
    REQUIRE(b.screen.Open(HudBench::Panels(), ombra::ParseJson(R"({"config":{"ui.hud_layout":[],"addons":{}}})"), &addons));
    b.Draw();
    b.Click(b.Middle("one"));
    const auto tabs = b.screen.ControlForTest("tabs")->bounds;
    b.Click(Point{tabs.right - 10, (tabs.top + tabs.bottom) / 2});
    auto* line = dynamic_cast<TemplateFieldControl*>(b.screen.ControlForTest("set:a.x/line#template"));
    REQUIRE(line);
    CHECK(line->text == L"{fps} fps");
    const Control* bars = b.screen.ControlForTest("set:a.x/bars#checkbox");
    REQUIRE(bars);
    CHECK(bars->bounds.top > line->bounds.bottom);  // the wrapped chips have their room

    const auto top = Point{line->bounds.right - 20, line->bounds.top + 10};
    b.Click(top);
    REQUIRE(line->focused);
    CHECK(b.screen.OnChar(L'!'));
    b.Draw();
    CHECK(line->Caret() == 10);
    CHECK(b.screen.OnPaste(L" {temp}"));  // doesn't fit whole
    b.Draw();
    CHECK(line->text == L"{fps} fps! ");
    CHECK(b.screen.Dirty());
    b.screen.Escape();
    b.Draw();
    CHECK(line->text == L"{fps} fps");
    CHECK_FALSE(line->focused);
    CHECK_FALSE(b.screen.Dirty());

    b.Click(top);
    b.screen.OnKeyDown(VK_BACK);
    b.Draw();
    CHECK(b.screen.OnKeyDown(VK_RETURN));
    b.Draw();
    CHECK_FALSE(line->focused);
    CHECK(line->text == L"{fps} fp");
    b.Click(top);
    REQUIRE(line->on_reset);
    line->on_reset();
    b.Draw();
    CHECK(line->text == L"{fps} fps");
    b.screen.Escape();
    b.Draw();
    CHECK(line->text == L"{fps} fp");
    const auto unsaved = b.screen.Unsaved();
    HudBench again;
    REQUIRE(again.screen.Open(HudBench::Panels(), ombra::ParseJson(R"({"config":{"ui.hud_layout":[],"addons":{}}})"), &addons));
    again.screen.Resume(unsaved);
    CHECK(again.screen.Dirty());
    b.screen.Escape();
    CHECK(b.host.modal_count == 1);
}

TEST_CASE("hud screen: it opens only on answers it can use") {
    HudBench b;
    CHECK_FALSE(b.screen.Open(ombra::ParseJson(R"({"ok":false})"), HudBench::Config("[]")));
    CHECK_FALSE(b.screen.Open(HudBench::Panels(), ombra::ParseJson(R"({"ok":false})")));
    CHECK(b.screen.Open(HudBench::Panels(), ombra::ParseJson(R"({"config":{}})")));  // nothing saved yet
    CHECK_FALSE(b.screen.Open(HudBench::Panels(), HudBench::Config(R"([{"game":3}])")));
    CHECK(b.screen.Open(HudBench::Panels(), HudBench::Config("[]")));
    CHECK_FALSE(b.screen.InGame());
    CHECK(b.screen.Open(HudBench::Panels(R"(,"game":{"exe":"cs2.exe","name":""})"), HudBench::Config("[]")));
    CHECK(b.screen.InGame());
}

TEST_CASE("hud screen: panels with no room are offered another spot") {
    HudBench b;
    REQUIRE(b.h.ok);
    b.area = Rect{0, 0, 1280, 110};  // one panel to a spot
    REQUIRE(b.screen.Open(HudBench::Panels(), HudBench::Config("[]")));
    b.Draw();
    REQUIRE(b.screen.PanelRect("one"));
    const bool two = b.screen.PanelRect("two").has_value(), bare = b.screen.PanelRect("bare").has_value();
    REQUIRE_FALSE((two && bare));
    const int hidden = two ? 2 : 1;
    b.area.bottom = 720;
    b.Draw();
    CHECK(b.screen.PanelRect("bare"));  // with room they're all back
    b.area.bottom = 110;
    b.Draw();
    for (int i = 0; i < 20 && !b.screen.Selected(); ++i) {
        b.screen.MoveFocus(false);
        if (dynamic_cast<ButtonControl*>(b.screen.FocusedForTest())) b.screen.OnKeyDown(VK_RETURN);
        b.Draw();
    }
    REQUIRE(b.screen.Selected());
    CHECK((*b.screen.Selected() == static_cast<size_t>(hidden) || *b.screen.Selected() == 2));
    CHECK_FALSE(b.screen.Edit().Get(*b.screen.Selected()).spot.empty());
}

namespace {
Point MiddleOf(const Rect& r) { return Point{(r.left + r.right) / 2, (r.top + r.bottom) / 2}; }
struct HudToastBench : HudBench {
    Rect Toast() {
        const auto r = screen.ToastRect();
        REQUIRE(r);
        return *r;
    }
    void Press(const char* control) {
        Control* c = screen.ControlForTest(control);
        REQUIRE(c);
        Click(MiddleOf(c->bounds));
    }
    // `keys`: more of the config, each followed by a comma.
    static JsonValue With(const std::string& keys, const char* layout = "[]") {
        return ombra::ParseJson("{\"config\":{" + keys + "\"capture.target\":\"monitor\",\"ui.hud_layout\":" + layout + "}}");
    }
    static JsonValue NoPanels() { return ombra::ParseJson(R"({"panels":[]})"); }
};
constexpr const char* kOneTopRight = R"([{"game":"","panels":[{"addon":"a.x","id":"one","spot":"top_right"},
    {"addon":"a.x","id":"two","spot":"bottom_left"},{"addon":"b.y","id":"bare","hidden":true}]}])";
}  // namespace

TEST_CASE("hud screen: the notification is dragged to a spot, past the panels there, and styled in the card") {
    HudToastBench b;
    REQUIRE(b.h.ok);
    REQUIRE(b.screen.Open(HudBench::Panels(), HudToastBench::With(R"("ui.toast_position":"top_left","ui.toast_attach":"attached",)", kOneTopRight)));
    b.Draw();
    CHECK(b.Toast().left == 0);  // attached, nothing at its edge
    CHECK(b.Toast().top == 0);

    b.Drag(MiddleOf(b.Toast()), Point{1270, 10});
    CHECK(b.screen.Dragging());
    CHECK_FALSE(b.screen.Dirty());
    b.screen.OnMouseUp(Point{1270, 10});
    b.Draw();
    CHECK(b.screen.Selected() == HudScreen::kToast);
    CHECK(b.screen.Toast().Find("ui.toast_position")->str == "top_right");
    CHECK_FALSE(b.screen.Edit().Dirty());
    const auto one = *b.screen.PanelRect("one");
    CHECK(b.Toast().top >= one.bottom);  // under the panel
    CHECK(b.Toast().right < 1280);       // floats there, though set to attached
    CHECK(b.screen.Toast().Find("ui.toast_attach")->str == "attached");

    REQUIRE(b.screen.ControlForTest("ui.toast_time_bar"));
    CHECK(b.screen.ControlForTest("ui.toast_time_bar")->enabled);
    const auto wide = b.Toast();
    const auto style = b.screen.ControlForTest("ui.toast_style")->bounds;
    b.Click(Point{style.right - 10, (style.top + style.bottom) / 2});
    CHECK(b.screen.Toast().Find("ui.toast_style")->str == "compact");
    CHECK_FALSE(b.screen.ControlForTest("ui.toast_time_bar")->enabled);  // a pill has none
    const auto pill = b.Toast();
    CHECK(pill.right - pill.left < wide.right - wide.left);

    b.Press("settings");
    CHECK(b.host.opened_settings == 1);

    // Delete turns nothing off, the arrows take it along the spots.
    b.Click(Point{640, 20});
    REQUIRE_FALSE(b.screen.Selected());
    for (int i = 0; i < 40 && b.screen.Selected() != HudScreen::kToast; ++i) {
        b.screen.MoveFocus(false);
        b.Draw();
        if (b.screen.FocusedForTest()) continue;  // a button of the card
        b.screen.OnKeyDown(VK_RETURN);
        b.Draw();
    }
    REQUIRE(b.screen.Selected() == HudScreen::kToast);
    b.screen.OnKeyDown(VK_DELETE);
    b.Draw();
    CHECK(b.screen.ToastRect());
    b.screen.OnKeyDown(VK_LEFT);
    b.Draw();
    CHECK(b.screen.Toast().Find("ui.toast_position")->str == "top_center");
}

TEST_CASE("hud screen: the notification floats clear of the taskbar and covers a panel only with no room") {
    HudToastBench b;
    REQUIRE(b.h.ok);
    b.work = Rect{0, 0, 1280, 672};
    REQUIRE(b.screen.Open(HudBench::Panels(), HudToastBench::With(R"("ui.toast_position":"bottom_right","ui.toast_attach":"floating",)", kOneTopRight)));
    b.Draw();
    CHECK(b.Toast().bottom <= 672);
    REQUIRE(b.screen.Open(HudBench::Panels(), HudToastBench::With(R"("ui.toast_position":"bottom_right","ui.toast_attach":"attached",)", kOneTopRight)));
    b.Draw();
    CHECK(b.Toast().bottom == 720);

    REQUIRE(b.screen.Open(HudBench::Panels(), HudToastBench::With(R"("ui.toast_position":"top_right",)", kOneTopRight)));
    b.area.bottom = 110;
    b.work.reset();
    b.Draw();
    REQUIRE(b.screen.PanelRect("one"));
    CHECK(b.Toast().top < b.screen.PanelRect("one")->bottom);
}

TEST_CASE("hud screen: with a panel in its spot the card asks which gives way, and both still show") {
    HudToastBench b;
    REQUIRE(b.h.ok);
    REQUIRE(b.screen.Open(HudBench::Panels(), HudToastBench::With(R"("ui.toast_position":"top_right","ui.toast_attach":"attached",)", kOneTopRight)));
    b.Draw();
    b.Click(MiddleOf(b.Toast()));
    b.Draw();
    REQUIRE(b.screen.Selected() == HudScreen::kToast);
    REQUIRE(b.screen.ControlForTest("ui.toast_with_panel"));
    const auto before = b.Toast();
    CHECK(before.top >= b.screen.PanelRect("one")->bottom);
    const auto pick = b.screen.ControlForTest("ui.toast_with_panel")->bounds;
    b.Click(Point{pick.right - 10, (pick.top + pick.bottom) / 2});
    b.Draw();
    CHECK(b.screen.Toast().Find("ui.toast_with_panel")->str == "replace");
    CHECK(b.screen.Dirty());
    CHECK(b.Toast().top == before.top);
    CHECK(b.screen.PanelRect("one"));

    // No panel where it goes: nothing to ask.
    b.Drag(MiddleOf(b.Toast()), Point{10, 10});
    b.screen.OnMouseUp(Point{10, 10});
    b.Draw();
    b.Draw();
    REQUIRE(b.screen.Selected() == HudScreen::kToast);
    CHECK_FALSE(b.screen.ControlForTest("ui.toast_with_panel"));
}

TEST_CASE("hud screen: a panel that names no spot keeps out of the corner the notification is moved to") {
    HudToastBench b;
    REQUIRE(b.h.ok);
    REQUIRE(b.screen.Open(HudBench::Panels(), HudBench::Config("[]")));
    b.Draw();
    CHECK(b.Middle("one").x > 640);
    b.Drag(MiddleOf(b.Toast()), Point{1270, 10});
    b.screen.OnMouseUp(Point{1270, 10});
    b.Draw();
    CHECK(b.Middle("one").x < 640);
    b.Drag(MiddleOf(b.Toast()), Point{10, 10});
    CHECK(b.Middle("one").x > 640);  // while it is dragged, too
    b.screen.OnMouseUp(Point{10, 10});
    b.Draw();
    CHECK(b.Middle("one").x > 640);
}

TEST_CASE("hud screen: notifications can be arranged without add-ons, and turned off they are only listed") {
    HudToastBench b;
    REQUIRE(b.h.ok);
    REQUIRE(b.screen.Open(HudToastBench::NoPanels(), HudToastBench::With("")));
    b.Draw();
    b.Click(MiddleOf(b.Toast()));
    CHECK(b.screen.Selected() == HudScreen::kToast);
    b.Drag(MiddleOf(b.Toast()), Point{640, 700});
    b.screen.OnMouseUp(Point{640, 700});
    b.Draw();
    CHECK(b.screen.Dirty());
    b.Press("reset");
    CHECK_FALSE(b.screen.Dirty());

    REQUIRE(b.screen.Open(HudToastBench::NoPanels(), HudToastBench::With(R"("ui.toast_enabled":false,)")));
    b.Draw();
    CHECK_FALSE(b.screen.ToastRect());
    b.Press("settings");
    CHECK(b.host.opened_settings == 1);
    CHECK_FALSE(b.screen.ControlForTest("reset")->enabled);
}

TEST_CASE("hud screen: only the notification keys that changed are saved, and a refused one stays an edit") {
    HudToastBench b;
    REQUIRE(b.h.ok);
    std::vector<std::string> told;
    b.screen.on_saved = [&](const std::string& key, const JsonValue&) { told.push_back(key); };
    REQUIRE(b.screen.Open(HudBench::Panels(), HudToastBench::With(R"("ui.toast_position":"top_left",)", kOneTopRight)));
    b.Draw();
    b.Drag(MiddleOf(b.Toast()), Point{640, 700});
    b.screen.OnMouseUp(Point{640, 700});
    b.Draw();
    b.Press("ui.toast_details");
    b.Press("save");
    REQUIRE(b.host.answer);
    b.Draw();
    b.Press("settings");  // not before the answer, which would find this screen gone
    CHECK(b.host.opened_settings == 0);
    CHECK(b.host.patch.obj.size() == 2);
    REQUIRE(b.host.patch.Find("ui.toast_position"));
    CHECK(b.host.patch.Find("ui.toast_position")->str == "bottom_center");
    REQUIRE(b.host.patch.Find("ui.toast_details"));
    std::exchange(b.host.answer, nullptr)(ombra::ParseJson(R"({"ok":true,"rejected":[{"key":"ui.toast_details","reason":"no"}]})"));
    b.Draw();
    CHECK(told == std::vector<std::string>{"ui.toast_position"});
    CHECK(b.screen.Dirty());
    CHECK(b.host.went == ActiveScreen::Hud);  // stays, and says so
    b.Press("save");
    REQUIRE(b.host.answer);
    CHECK(b.host.patch.obj.size() == 1);
    CHECK(b.host.patch.Find("ui.toast_details"));
}

TEST_CASE("hud screen: edits left for Settings come back over what was saved there") {
    HudSetsBench b;
    b.Tab();
    b.Click(HudSetsBench::Centre(b.At("set:a.x/bars#checkbox")));
    b.Drag(b.Middle("two"), Point{640, 700});
    b.screen.OnMouseUp(Point{640, 700});
    b.Draw();
    b.Drag(MiddleOf(*b.screen.ToastRect()), Point{1270, 700});
    b.screen.OnMouseUp(Point{1270, 700});
    b.Draw();
    const HudScreen::Edits left = b.screen.Unsaved();
    CHECK(left.dirty);
    CHECK(left.notifications);
    b.screen.Close();

    // Meanwhile Settings saved a place, which was edited here too, and a style, which was not.
    JsonValue config = HudAddonConfig();
    for (auto& [key, value] : config.obj)
        if (key == "config") {
            value.Set("ui.toast_position", JsonValue::MakeStr("bottom_left"));
            value.Set("ui.toast_style", JsonValue::MakeStr("compact"));
        }
    const JsonValue addons = HudAddons();
    REQUIRE(b.screen.Open(HudBench::Panels(), config, &addons));
    b.screen.Resume(left);
    b.Draw();
    CHECK(b.screen.Selected() == HudScreen::kToast);
    CHECK(b.screen.Edit().Get(1).spot == "bottom_center");
    CHECK(b.screen.Toast().Find("ui.toast_position")->str == "bottom_right");
    CHECK(b.screen.Toast().Find("ui.toast_style")->str == "compact");
    b.Click(HudSetsBench::Centre(b.At("save")));
    REQUIRE(b.host.answer);
    CHECK(b.host.patch.obj.size() == 3);
    CHECK(b.host.patch.Find("addons"));
    CHECK(b.host.patch.Find("ui.hud_layout"));
    CHECK(b.host.patch.Find("ui.toast_position"));
}

TEST_CASE("overlay: the notification settings lead back to the arranging as it was left") {
    OverlayHost host;
    REQUIRE(host.StartHeadless(1280, 720, 1.0f, nullptr));
    host.ApplyStatusForTest(ombra::ParseJson(R"({"panels":null})"));
    const auto open = [&] { return host.OpenHud(HudToastBench::NoPanels(), HudToastBench::With("")); };
    REQUIRE(open());
    host.RenderForDriver();
    HudScreen* hud = host.GetHudScreen();
    REQUIRE(hud->ToastRect());
    ClickAt(host, *hud->ToastRect());
    host.RenderForDriver();
    hud->OnKeyDown(VK_TAB);
    REQUIRE(hud->ControlForTest("ui.toast_details"));
    ClickAt(host, hud->ControlForTest("ui.toast_details")->bounds);
    CHECK(hud->Dirty());
    host.RenderForDriver();
    ClickAt(host, hud->ControlForTest("settings")->bounds);
    CHECK(host.ActiveScreenForTest() == ActiveScreen::Settings);
    host.RenderForDriver();

    // Closing would lose them, so it asks.
    ClickAt(host, host.HeaderButtonBounds(true));
    CHECK(host.ModalOpen());
    PressKey(host, VK_ESCAPE);
    REQUIRE_FALSE(host.ModalOpen());
    CHECK(host.HeadlessOpen());

    PressKey(host, VK_ESCAPE);  // back, but there is no engine to ask: it says so and keeps them
    CHECK(host.HeadlessOpen());
    CHECK(host.ActiveScreenForTest() == ActiveScreen::Settings);
    CHECK(host.ModalOpen());
    PressKey(host, VK_ESCAPE);
    REQUIRE(open());
    host.RenderForDriver();
    CHECK(hud->Dirty());
    CHECK(hud->Selected() == HudScreen::kToast);

    // Gone once they are back.
    hud->Close();
    REQUIRE(open());
    CHECK_FALSE(hud->Dirty());
}

TEST_CASE("overlay: letting go of what is dragged shows at once where it landed") {
    OverlayHost host;
    REQUIRE(host.StartHeadless(1280, 720, 1.0f, nullptr));
    REQUIRE(host.OpenHud(HudToastBench::NoPanels(), HudToastBench::With("")));
    host.RenderForDriver();
    host.RenderForDriver();
    REQUIRE(host.WindowForTest().FrameResultForTest() == S_OK);
    HudScreen* hud = host.GetHudScreen();
    REQUIRE(hud->ToastRect());
    const Rect was = *hud->ToastRect();
    const int  x = static_cast<int>((was.left + was.right) / 2), y = static_cast<int>((was.top + was.bottom) / 2);
    // Another spot (the other side), then its own again.
    for (const int to : {1280 - x, x}) {
        const Rect at = *hud->ToastRect();
        const int from = static_cast<int>((at.left + at.right) / 2);
        host.WindowForTest().Dispatch(WM_MOUSEMOVE, 0, MAKELPARAM(from, y));
        host.WindowForTest().Dispatch(WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(from, y));
        host.WindowForTest().Dispatch(WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(640, y + 40));
        host.WindowForTest().Dispatch(WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(to, y));
        REQUIRE(host.WindowForTest().FrameResultForTest() == S_OK);
        host.WindowForTest().Dispatch(WM_LBUTTONUP, 0, MAKELPARAM(to, y));
        CHECK(host.WindowForTest().FrameResultForTest() == S_OK);
        REQUIRE(hud->ToastRect());
        CHECK((hud->ToastRect()->left > 640) == (to > 640));
    }
}

TEST_CASE("overlay: the button by the eye opens the arranging, and Esc goes back to it") {
    OverlayHost host;
    REQUIRE(host.StartHeadless(1280, 720, 1.0f, nullptr));
    host.ApplyStatusForTest(ombra::ParseJson(R"({"panels":{"on":false}})"));
    host.RenderForDriver();
    ClickAt(host, host.HudEditBounds());
    CHECK(host.ModalOpen());  // no engine to ask: it says so
    CHECK(host.ActiveScreenForTest() == ActiveScreen::Home);
    PressKey(host, VK_ESCAPE);
    REQUIRE_FALSE(host.ModalOpen());

    REQUIRE(host.OpenHud(HudBench::Panels(), HudBench::Config("[]")));
    host.RenderForDriver();
    CHECK(host.HeaderStopsForTest().empty());
    CHECK(host.HudEditBounds().right == 0);
    PressKey(host, VK_ESCAPE);
    CHECK(host.HeadlessOpen());
    CHECK(host.ActiveScreenForTest() == ActiveScreen::Home);
    host.RenderForDriver();
    CHECK(host.HudEditBounds().right > 0);
}

}  // namespace ombra_ui::test
