// Add-ons (addon_manifest.h): manifest parsing and the installed-add-ons scan. No GPU, no engine.

#include <doctest/doctest.h>

#include "support/cs2_fixture.h"
#include "support/h264_fixture.h"
#include "support/media_probe.h"
#include "support/test_env.h"

#include "ombra/addon_catalog.h"
#include "ombra/addon_host.h"
#include "ombra/addon_launch.h"
#include "ombra/addon_manifest.h"
#include "ombra/addon_path.h"
#include "ombra/clip_file.h"
#include "ombra/clip_ops.h"
#include "ombra/derived_clip.h"
#include "ombra/frame_pass.h"
#include "ombra/json.h"
#include "ombra/mux.h"
#include "ombra/paths.h"
#include "ombra/panel_layout.h"
#include "ombra/pipe.h"
#include "ombra/util.h"
#include "ombra/sha256.h"
#include "ombra/update.h"
#include "ombra/zip_writer.h"

#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <tlhelp32.h>
#include <userenv.h>
#include <winsock2.h>

#include <cmath>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

namespace ombra::test {

namespace {

namespace fs = std::filesystem;

// A valid clip-action manifest, with `rest` (",\"key\":value...") added before the closing brace.
std::string ManifestWith(const std::string& id = "motion-blur", const std::string& version = "1.2.3",
                         const std::string& rest = "") {
    return R"({"id":")" + id + R"(","name":"Motion blur","version":")" + version +
           R"(","author":"Ombra","api":1,"entry":"bin/blur.exe","scopes":["clip_read","clip_write","progress"],)"
           R"("triggers":["clip_action"],"clip_actions":[{"id":"blur","title":"Motion blur..."}])" +
           rest + "}";
}

std::optional<AddonManifest> Parse(const std::string& text, std::string* error_out = nullptr) {
    std::string error;
    std::optional<AddonManifest> m = ParseAddonManifest(text, error);
    if (error_out) *error_out = error;
    return m;
}

void WriteText(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
}

}  // namespace

TEST_CASE("addons: a full manifest parses") {
    std::string error;
    const std::optional<AddonManifest> m = Parse(ManifestWith(), &error);
    REQUIRE_MESSAGE(m, error);
    CHECK(m->id == "motion-blur");
    CHECK(m->name == "Motion blur");
    CHECK(m->version == AddonVersion{1, 2, 3});
    CHECK(m->author == "Ombra");
    CHECK(m->api == 1);
    CHECK(m->entry == "bin\\blur.exe");
    CHECK(HasScope(m->scopes, AddonScope::kClipRead));
    CHECK(HasScope(m->scopes, AddonScope::kClipWrite));
    CHECK(HasScope(m->scopes, AddonScope::kProgress));
    CHECK_FALSE(HasScope(m->scopes, AddonScope::kClips));
    CHECK(m->access == AddonAccess::kConfined);
    CHECK(m->triggers == static_cast<uint32_t>(AddonTrigger::kClipAction));
    REQUIRE(m->clip_actions.size() == 1);
    CHECK(m->clip_actions[0].id == "blur");
    CHECK(m->clip_actions[0].title == "Motion blur...");
}

TEST_CASE("addons: unknown fields are ignored, unknown values that decide access are refused") {
    CHECK(Parse(ManifestWith("a", "1.0.0", R"(,"future_field":{"x":1})")));
    CHECK(Parse(ManifestWith("a", "1.0.0", R"(,"access":"full")"))->access == AddonAccess::kFull);
    CHECK_FALSE(Parse(ManifestWith("a", "1.0.0", R"(,"access":"admin")")));
    CHECK_FALSE(Parse(R"({"id":"a","name":"A","version":"1.0.0","author":"x","api":1,"entry":"a.exe",)"
                      R"("scopes":["delete_clips"],"triggers":["clip_saved"]})"));
    CHECK_FALSE(Parse(R"({"id":"a","name":"A","version":"1.0.0","author":"x","api":1,"entry":"a.exe",)"
                      R"("triggers":["on_boot"]})"));
    CHECK(Parse(R"({"id":"a","name":"A","version":"1.0.0","author":"x","api":1,"entry":"a.exe",)"
                R"("triggers":["clip_saved"]})"));
}

TEST_CASE("addons: ids") {
    for (const char* good : {"a", "motion-blur", "ombra.league", "x1.y-2", "abcdefghijabcdefghijabcdefghijabcdefghij"})
        CHECK_MESSAGE(ValidAddonId(good), good);
    for (const char* bad : {"", "Motion", "a..b", ".a", "a.", "a-", "-a", "a_b", "a b", "a/b", "\xc3\xa9",
                            "abcdefghijabcdefghijabcdefghijabcdefghijk"})
        CHECK_FALSE_MESSAGE(ValidAddonId(bad), bad);
}

TEST_CASE("addons: versions") {
    CHECK(ParseAddonVersion("0.0.0") == AddonVersion{0, 0, 0});
    CHECK(ParseAddonVersion("10.20.30") == AddonVersion{10, 20, 30});
    for (const char* bad : {"", "1", "1.2", "1.2.3.4", "01.2.3", "1.2.3-beta", "v1.2.3", "1..3", "4294967296.0.0", " 1.2.3"})
        CHECK_FALSE_MESSAGE(ParseAddonVersion(bad), bad);
    CHECK(AddonVersion{1, 10, 0} > AddonVersion{1, 9, 9});
    CHECK(AddonVersionText({2, 0, 11}) == "2.0.11");
}

TEST_CASE("addons: the entry stays inside the add-on's folder") {
    auto with_entry = [](const std::string& entry) {
        return Parse(R"({"id":"a","name":"A","version":"1.0.0","author":"x","api":1,"entry":")" + entry +
                     R"(","triggers":["clip_saved"]})");
    };
    CHECK(with_entry("a.exe"));
    CHECK(with_entry("bin/A.EXE")->entry == "bin\\A.EXE");
    for (const char* bad : {"", "a.dll", "../a.exe", "bin/../../a.exe", "./a.exe", "C:/a.exe", "C:a.exe",
                            "/a.exe", "\\\\\\\\server\\\\a.exe", "bin//a.exe", "a.exe.", "bin./a.exe", "a .exe ",
                            "a?.exe", "a\\u0001.exe"})
        CHECK_FALSE_MESSAGE(with_entry(bad), bad);
}

TEST_CASE("addons: a picture that doesn't fit costs the add-on only its picture") {
    // A PNG's first bytes, as large as asked, padded to `bytes`.
    const auto png = [](uint32_t w, uint32_t h, size_t bytes = 100) {
        std::string s("\x89PNG\r\n\x1a\n\0\0\0\x0dIHDR", 16);
        for (const uint32_t n : {w, h})
            for (int shift = 24; shift >= 0; shift -= 8) s += static_cast<char>(n >> shift & 0xff);
        s.resize(bytes, '\0');
        return s;
    };
    const fs::path dir = fs::path(TestOutputPath(L"addons-icon"));
    fs::remove_all(dir);
    const auto read = [&](const std::string& icon) {
        WriteText(dir / "addon.json", ManifestWith("a", "1.0.0", ",\"icon\":" + icon));
        std::string                  error;
        std::optional<AddonManifest> m = ReadAddonManifest(dir.wstring(), error);
        REQUIRE_MESSAGE(m, error);
        return *m;
    };
    WriteText(dir / "art" / "icon.PNG", png(256, 256));
    const AddonManifest good = read(R"("art/icon.PNG")");
    CHECK(good.icon == "art\\icon.PNG");
    CHECK(good.warnings.empty());
    CHECK(AddonIconPath(dir.wstring(), good) == dir.wstring() + L"\\art\\icon.PNG");

    WriteText(dir / "limit.png", png(kAddonIconMaxPx, kAddonIconMaxPx, kAddonIconMaxBytes));
    CHECK(read(R"("limit.png")").icon == "limit.png");
    WriteText(dir / "heavy.png", png(256, 256, kAddonIconMaxBytes + 1));
    WriteText(dir / "large.png", png(kAddonIconMaxPx + 1, kAddonIconMaxPx + 1));
    WriteText(dir / "wide.png", png(256, 128));
    WriteText(dir / "zero.png", png(0, 0));
    WriteText(dir / "short.png", png(256, 256, 20));
    WriteText(dir / "photo.png", "\xff\xd8\xff\xe0 a JPEG under another name");
    WriteText(dir / "icon.jpg", png(256, 256));
    fs::create_directories(dir / "folder.png");
    for (const char* bad : {R"("heavy.png")", R"("large.png")", R"("wide.png")", R"("zero.png")", R"("short.png")",
                            R"("photo.png")", R"("icon.jpg")", R"("folder.png")", R"("missing.png")", R"("../icon.png")",
                            R"("C:/icon.png")", R"("")", "7"}) {
        const AddonManifest m = read(bad);
        CHECK_MESSAGE(m.icon.empty(), bad);
        CHECK_MESSAGE(m.warnings.size() == 1, bad);
        CHECK_MESSAGE(AddonIconPath(dir.wstring(), m).empty(), bad);
    }

    // One too new to run is still listed with its picture.
    const fs::path root = fs::path(TestOutputPath(L"addons-icon-scan"));
    fs::remove_all(root);
    std::string newer = ManifestWith("future", "1.0.0", R"(,"icon":"icon.png")");
    newer.replace(newer.find("\"api\":1"), 7, "\"api\":9");
    WriteText(root / "future" / "1.0.0" / "addon.json", newer);
    WriteText(root / "future" / "1.0.0" / "icon.png", png(64, 64));
    const std::vector<InstalledAddon> found = ScanAddons(root.wstring(), {1, {0, 4, 0}});
    REQUIRE(found.size() == 1);
    CHECK(found[0].entry_path.empty());
    CHECK(found[0].manifest.icon == "icon.png");
}

TEST_CASE("addons: triggers and what they start must agree") {
    const std::string head = R"({"id":"a","name":"A","version":"1.0.0","author":"x","api":1,"entry":"a.exe",)";
    CHECK_FALSE(Parse(head + R"("triggers":["clip_action"]})"));                       // no actions
    CHECK_FALSE(Parse(head + R"("triggers":["clip_saved"],"clip_actions":[{"id":"b","title":"B"}]})"));
    CHECK_FALSE(Parse(head + R"("triggers":["game"]})"));                              // no games
    CHECK(Parse(head + R"("triggers":["game"],"games":["League of Legends.exe"]})"));
    CHECK(Parse(head + R"("triggers":["game"],"games":["*"]})"));
    CHECK_FALSE(Parse(head + R"("triggers":["game"],"games":["C:\\Games\\a.exe"]})"));  // a path
    CHECK_FALSE(Parse(head + R"("triggers":["clip_action"],"clip_actions":[{"id":"b","title":"B"},{"id":"b","title":"C"}]})"));
    CHECK(Parse(head + R"("triggers":["clip_saved"]})"));
    CHECK(Parse(head + R"("triggers":["clip_action","clip_saved"],"clip_actions":[{"id":"b","title":"B"}]})"));
    CHECK_FALSE(Parse(head + R"("triggers":["clip_saved","game"],"games":["*"]})"));  // one run can't be both
    CHECK_FALSE(Parse(head + R"("triggers":[]})"));
    CHECK_FALSE(Parse(head.substr(0, head.size() - 1) + "}"));                          // no triggers
}

TEST_CASE("addons: required fields and their shapes") {
    std::string error;
    CHECK_FALSE(Parse("not json", &error));
    CHECK(error.find("JSON") != std::string::npos);
    CHECK_FALSE(Parse("[]"));
    CHECK_FALSE(Parse(R"({"api":1,"type":"skin"})", &error));
    CHECK(error.find("skin") != std::string::npos);
    for (const char* field : {"id", "name", "version", "author", "api", "entry"}) {
        // Drop one field from an otherwise valid manifest by renaming its key.
        std::string text = ManifestWith();
        const std::string key = std::string("\"") + field + "\":";
        const size_t at = text.find(key);
        REQUIRE(at != std::string::npos);
        text.replace(at, key.size(), std::string("\"x_") + field + "\":");
        CHECK_FALSE_MESSAGE(Parse(text), field);
    }
    CHECK_FALSE(Parse(ManifestWith("a", "1.0.0").replace(ManifestWith("a", "1.0.0").find("\"api\":1"), 7, "\"api\":0")));
    CHECK_FALSE(Parse(ManifestWith("a", "1.0.0").replace(ManifestWith("a", "1.0.0").find("\"api\":1"), 7, "\"api\":1.5")));
}

// Motion blur's settings as a manifest declares them, with an info line and a text.
constexpr char kBlurSettings[] =
    R"(,"settings":[)"
    R"({"id":"amount","type":"number","title":"Amount","min":0,"max":1,"step":0.05,"default":1},)"
    R"({"id":"weighting","type":"dropdown","title":"Weighting","default":"equal","options":[)"
    R"({"value":"equal","title":"Equal"},{"value":"pyramid","title":"Pyramid"},{"value":"gaussian_sym","title":"Gaussian"}]},)"
    R"({"id":"gamma","type":"number","title":"Gamma","min":0.5,"max":3,"default":1},)"
    R"({"id":"note","type":"info","title":"Needs a clip of 120 fps or more."},)"
    R"({"id":"tag","type":"text","title":"Tag","max_length":8},)"
    R"({"id":"flash","type":"checkbox","title":"Flash","default":false}])";

TEST_CASE("addons settings: a manifest declares them, strictly") {
    std::string error;
    const std::optional<AddonManifest> m = Parse(ManifestWith("a", "1.0.0", kBlurSettings), &error);
    REQUIRE_MESSAGE(m, error);
    REQUIRE(m->settings.size() == 6);
    CHECK(m->settings[0].kind == AddonSettingKind::kNumber);
    CHECK(m->settings[0].step == 0.05);
    CHECK(m->settings[1].options.size() == 3);
    CHECK(m->settings[3].kind == AddonSettingKind::kInfo);
    CHECK(m->settings[4].max_length == 8);
    CHECK(m->settings[4].def.str.empty());  // a text may start empty
    CHECK(m->warnings.empty());

    const auto refused = [](const std::string& setting) {
        std::string err;
        return !Parse(ManifestWith("a", "1.0.0", R"(,"settings":[)" + setting + "]"), &err) && !err.empty();
    };
    for (const char* type : {"password", "file", "folder"}) {
        std::string err;
        CHECK_FALSE(Parse(ManifestWith("a", "1.0.0", std::string(R"(,"settings":[{"id":"x","type":")") + type +
                                                         R"(","title":"X"}])"),
                          &err));
        CHECK(err.find("supported yet") != std::string::npos);
    }
    CHECK(refused(R"({"id":"x","type":"slider","title":"X","default":1})"));
    CHECK(refused(R"({"id":"X","type":"checkbox","title":"X","default":true})"));      // id
    CHECK(refused(R"({"id":"x","type":"checkbox","default":true})"));                  // no title
    CHECK(refused(R"({"id":"x","type":"checkbox","title":"X"})"));                     // no default
    CHECK(refused(R"({"id":"x","type":"checkbox","title":"X","default":1})"));         // wrong default
    CHECK(refused(R"({"id":"x","type":"number","title":"X","min":1,"max":1,"default":1})"));
    CHECK(refused(R"({"id":"x","type":"number","title":"X","min":0,"max":1,"default":2})"));
    CHECK(refused(R"({"id":"x","type":"number","title":"X","min":0,"max":1,"step":0.5,"default":0.3})"));
    CHECK(refused(R"({"id":"x","type":"dropdown","title":"X","options":[],"default":"a"})"));
    CHECK(refused(R"({"id":"x","type":"dropdown","title":"X","options":[{"value":"a","title":"A"},{"value":"a","title":"B"}],"default":"a"})"));
    CHECK(refused(R"({"id":"x","type":"dropdown","title":"X","options":[{"value":"a","title":"A"}],"default":"b"})"));
    CHECK(refused(R"({"id":"x","type":"text","title":"X","max_length":2000})"));
    CHECK(refused(R"({"id":"x","type":"text","title":"X","max_length":4,"default":"toolong"})"));
    CHECK(refused(R"({"id":"x","type":"event","title":"X","default":"off","kind":"clip_saved"})"));  // Ombra's own
    CHECK(refused(R"({"id":"x","type":"event","title":"X","default":"off","important":1})"));
    CHECK(refused(R"({"id":"x","type":"checkbox","title":"X","default":true},{"id":"x","type":"checkbox","title":"Y","default":true})"));
}

TEST_CASE("addons settings: a template names its variables") {
    const std::string line =
        R"({"id":"line","type":"template","title":"Text","max_length":20,"default":"{fps} fps","variables":[)"
        R"({"id":"fps","title":"FPS","sample":"144"},{"id":"gpu_temp","title":"GPU temperature","sample":"62 \u00b0C"}]})";
    std::string error;
    const auto  m = Parse(ManifestWith("a", "1.0.0", R"(,"settings":[)" + line +
        R"(],"l10n":{"de":{"settings":{"line":{"title":"Zeile","variables":{"gpu_temp":"GPU-Temperatur"}}}}})"), &error);
    REQUIRE_MESSAGE(m, error);
    CHECK(m->warnings.empty());
    REQUIRE(m->settings.size() == 1);
    const AddonSetting& s = m->settings[0];
    CHECK(s.kind == AddonSettingKind::kTemplate);
    CHECK(s.def.str == "{fps} fps");
    REQUIRE(s.options.size() == 2);
    CHECK(s.options[1].value == "gpu_temp");
    CHECK(s.options[1].sample == "62 \xc2\xb0" "C");
    const AddonManifest de = LocalizedAddonManifest(*m, "de");
    CHECK(de.settings[0].title == "Zeile");
    CHECK(de.settings[0].options[0].title == "FPS");
    CHECK(de.settings[0].options[1].title == "GPU-Temperatur");
    CHECK(de.settings[0].options[1].sample == s.options[1].sample);

    CHECK(CheckAddonSettingValues(*m, ParseJson(R"({"line":"{gpu_temp} {what}"})"), error));  // no variable: text
    CHECK(CheckAddonSettingValues(*m, ParseJson(R"({"line":""})"), error));
    CHECK_FALSE(CheckAddonSettingValues(*m, ParseJson(R"({"line":"0123456789 0123456789"})"), error));  // 21 bytes
    CHECK_FALSE(CheckAddonSettingValues(*m, ParseJson(R"({"line":"a\nb"})"), error));
    CHECK_FALSE(CheckAddonSettingValues(*m, ParseJson(R"({"line":1})"), error));

    const auto refused = [](const std::string& variables) {
        std::string err;
        return !Parse(ManifestWith("a", "1.0.0", R"(,"settings":[{"id":"x","type":"template","title":"X")" + variables + "}]"), &err) &&
               !err.empty();
    };
    CHECK(refused(""));
    CHECK(refused(R"(,"variables":[])"));
    CHECK(refused(R"(,"variables":[{"id":"Fps","title":"FPS","sample":"1"}])"));
    CHECK(refused(R"(,"variables":[{"id":"fps","title":"FPS"}])"));
    CHECK(refused(R"(,"variables":[{"id":"fps","title":"FPS","sample":"1"},{"id":"fps","title":"F","sample":"1"}])"));
    CHECK_FALSE(refused(R"(,"variables":[{"id":"fps","title":"FPS","sample":"1"}])"));  // may start empty
}

namespace {

// A manifest for two games, the first with settings of its own (`own`: its "game_settings" entries).
std::string GameManifest(const std::string& own, const std::string& rest = "") {
    return R"({"id":"events","name":"Events","version":"1.0.0","author":"Ombra","api":1,"entry":"e.exe",)"
           R"("triggers":["game"],"games":["Shooter.exe","other.exe"],"settings":[)"
           R"({"id":"shooter","type":"checkbox","title":"Shooter","default":true},)"
           R"({"id":"kill","type":"event","title":"Kill","default":"marker","kind":"kill","important":true},)"
           R"({"id":"win","type":"event","title":"Win","default":"off"},)"
           R"({"id":"other","type":"checkbox","title":"Other","default":false}],"game_settings":[)" + own + "]" + rest + "}";
}
constexpr char kShooter[] = R"({"game":"shooter.exe","title":"Shooter","description":"Help","switch":"shooter","settings":["kill","win"]})";

}  // namespace

TEST_CASE("addons settings: a game has its own, with a switch") {
    std::string error;
    const std::optional<AddonManifest> m = Parse(GameManifest(kShooter,
        R"(,"l10n":{"de":{"game_settings":{"Shooter.exe":{"title":"Schuss","description":"Hilfe"},"gone.exe":{"title":"X"}}}})"), &error);
    REQUIRE_MESSAGE(m, error);
    REQUIRE(m->game_settings.size() == 1);
    CHECK(m->game_settings[0].switch_id == "shooter");
    CHECK(m->game_settings[0].settings == std::vector<std::string>{"kill", "win"});
    CHECK(m->warnings.size() == 1);  // gone.exe
    CHECK(m->settings[1].marker == MarkerType::kKill);
    CHECK(m->settings[1].important);
    CHECK(m->settings[2].marker == MarkerType::kGeneric);
    CHECK_FALSE(m->settings[2].important);
    const AddonManifest de = LocalizedAddonManifest(*m, "de");
    CHECK(de.game_settings[0].title == "Schuss");
    CHECK(de.game_settings[0].name == "Shooter");
    CHECK(de.game_settings[0].description == "Hilfe");

    // An event takes its three values only, a dropdown's stored one among them.
    CHECK(CheckAddonSettingValues(*m, ParseJson(R"({"kill":"clip","win":"marker"})"), error));
    CHECK_FALSE(CheckAddonSettingValues(*m, ParseJson(R"({"kill":"save"})"), error));
    CHECK_FALSE(CheckAddonSettingValues(*m, ParseJson(R"({"kill":true})"), error));

    const JsonValue off = ParseJson(R"({"shooter":false})"), odd = ParseJson(R"({"shooter":"no"})");
    CHECK_FALSE(AddonGameSwitchedOff(*m, "SHOOTER.exe", nullptr));
    CHECK(AddonGameSwitchedOff(*m, "SHOOTER.exe", &off));
    CHECK_FALSE(AddonGameSwitchedOff(*m, "shooter.exe", &odd));
    CHECK_FALSE(AddonGameSwitchedOff(*m, "other.exe", &off));
    CHECK(SameIgnoringCase("\xc3\x89" "den.exe", "\xc3\xa9" "den.EXE"));

    // A required setting of one game would hold the add-on back from the others.
    const std::string required =
        R"({"id":"events","name":"Events","version":"1.0.0","author":"Ombra","api":1,"entry":"e.exe","triggers":["game"],)"
        R"("games":["shooter.exe"],"settings":[{"id":"shooter","type":"checkbox","title":"Shooter","default":true},)"
        R"({"id":"key","type":"text","title":"Key","required":true}],)"
        R"("game_settings":[{"game":"shooter.exe","title":"X","switch":"shooter","settings":["key"]}]})";
    CHECK_FALSE(Parse(required, &error));
    CHECK(error.find("required") != std::string::npos);

    for (const char* bad : {
             R"({"game":"*","title":"X","switch":"shooter"})",
             R"({"game":"third.exe","title":"X","switch":"shooter"})",
             R"({"game":"shooter.exe","switch":"shooter"})",                                          // no title
             R"({"game":"shooter.exe","title":"X"})",                                                 // no switch
             R"({"game":"shooter.exe","title":"X","switch":"kill"})",                                 // no checkbox
             R"({"game":"shooter.exe","title":"X","switch":"shooter","settings":["nope"]})",
             R"({"game":"shooter.exe","title":"X","switch":"shooter","settings":["shooter"]})",
             R"({"game":"shooter.exe","title":"X","switch":"shooter","settings":"kill"})",
             R"({"game":"shooter.exe","title":"X","switch":"shooter"},{"game":"SHOOTER.EXE","title":"X","switch":"other"})",
             R"({"game":"shooter.exe","title":"X","switch":"shooter","settings":["kill"]},{"game":"other.exe","title":"X","switch":"other","settings":["kill"]})",
             "7"}) {
        error.clear();
        CHECK_FALSE_MESSAGE(Parse(GameManifest(bad), &error), bad);
        CHECK_FALSE(error.empty());
    }
}

TEST_CASE("addons settings: values are the stored ones that still fit, else the defaults") {
    const std::optional<AddonManifest> m = Parse(ManifestWith("a", "1.0.0", kBlurSettings));
    REQUIRE(m);
    CHECK(WriteJsonCompact(AddonSettingValues(*m, nullptr)) ==
          R"({"amount":1,"weighting":"equal","gamma":1,"tag":"","flash":false})");
    const JsonValue stored = ParseJson(R"({"amount":0.5,"weighting":"triangle","gamma":2.2,"gone":1})");
    CHECK(WriteJsonCompact(AddonSettingValues(*m, &stored)) ==
          R"({"amount":0.5,"weighting":"equal","gamma":2.2,"tag":"","flash":false})");

    std::string error;
    CHECK(CheckAddonSettingValues(*m, ParseJson(R"({"amount":0.25,"weighting":"pyramid","flash":true})"), error));
    CHECK(error.empty());
    for (const char* bad : {R"({"amount":0.33})", R"({"amount":"1"})", R"({"weighting":"triangle"})",
                            R"({"note":"x"})", R"({"gone":1})", R"({"tag":"123456789"})", R"({"tag":"a\nb"})", "[]"}) {
        error.clear();
        CHECK_FALSE_MESSAGE(CheckAddonSettingValues(*m, ParseJson(bad), error), bad);
        CHECK_FALSE(error.empty());
    }

    const std::optional<AddonManifest> req =
        Parse(ManifestWith("a", "1.0.0", R"(,"settings":[{"id":"key","type":"text","title":"Key","required":true}])"));
    REQUIRE(req);
    CHECK(MissingRequiredSetting(*req, AddonSettingValues(*req, nullptr)) == &req->settings[0]);
    const JsonValue set = ParseJson(R"({"key":"abc"})");
    CHECK(MissingRequiredSetting(*req, AddonSettingValues(*req, &set)) == nullptr);
}

TEST_CASE("addons settings: l10n translates what it can and warns about the rest") {
    const std::string l10n =
        std::string(kBlurSettings) +
        R"(,"l10n":{"pt":{"name":"Desfoque","clip_actions":{"blur":"Desfocar...","sharpen":"Nitidez"},)"
        R"("settings":{"weighting":{"title":"Peso","options":{"pyramid":"Pir)" "\xc3\xa2" R"(mide"}},"nope":{"title":"N"}}},)"
        R"("pt-BR":{"description":"Desfoque de movimento"},"bad code!":{"name":"X"},"de":{"name":"\u0001"}})";
    std::string error;
    const std::optional<AddonManifest> m = Parse(ManifestWith("a", "1.0.0", l10n), &error);
    REQUIRE_MESSAGE(m, error);  // a bad translation never refuses the add-on
    CHECK(m->warnings.size() == 4);  // undeclared action, undeclared setting, bad code, bad text

    const AddonManifest pt = LocalizedAddonManifest(*m, "pt-PT");  // no pt-PT: its base, pt
    CHECK(pt.name == "Desfoque");
    CHECK(pt.clip_actions[0].title == "Desfocar...");
    CHECK(pt.settings[1].title == "Peso");
    CHECK(pt.settings[1].options[0].title == "Equal");
    CHECK(pt.settings[1].options[1].title == "Pir\xc3\xa2mide");
    const AddonManifest br = LocalizedAddonManifest(*m, "pt-BR");  // exact code first, not merged
    CHECK(br.description == "Desfoque de movimento");
    CHECK(br.name == "Motion blur");
    CHECK(LocalizedAddonManifest(*m, "de").name == "Motion blur");
    CHECK(LocalizedAddonManifest(*m, "en").settings[1].title == "Weighting");
}

TEST_CASE("addons: one made for a newer Ombra says which, before anything else in it is judged") {
    const AddonPlatform now{1, {0, 4, 1}};
    std::string         error;
    const auto          why = [&](const std::string& text) {
        CHECK_FALSE(ParseAddonManifest(text, error, now));
        return error;
    };
    const auto fits = ParseAddonManifest(ManifestWith("a", "1.0.0", R"(,"min_ombra":"0.4.1")"), error, now);
    REQUIRE_MESSAGE(fits, error);
    CHECK(fits->min_ombra == AddonVersion{0, 4, 1});
    CHECK(why(ManifestWith("a", "1.0.0", R"(,"min_ombra":"0.4.2")")) == "it needs Ombra 0.4.2 or newer");
    // A type, an id and a scope this Ombra would refuse.
    CHECK(why(R"({"api":1,"min_ombra":"0.10.0","type":"theme","id":"A B","scopes":["overlay"]})") ==
          "it needs Ombra 0.10.0 or newer");
    CHECK(why(R"({"api":2,"scopes":["overlay"]})") == "it needs a newer Ombra");
    CHECK(why(R"({"api":2,"min_ombra":"0.5.0"})") == "it needs Ombra 0.5.0 or newer");
    for (const char* bad : {R"("0.4")", R"("v0.4.2")", "4", "null", R"("")"})
        CHECK(why(ManifestWith("a", "1.0.0", std::string(R"(,"min_ombra":)") + bad)).find("min_ombra") != std::string::npos);

    // Read from a folder, only a mistake is put down to addon.json.
    const fs::path dir = fs::path(TestOutputPath(L"addons-too-new"));
    WriteText(dir / "addon.json", R"({"api":2})");
    CHECK_FALSE(ReadAddonManifest(dir.wstring(), error, now));
    CHECK(error == "it needs a newer Ombra");
    WriteText(dir / "addon.json", R"({"api":1})");
    CHECK_FALSE(ReadAddonManifest(dir.wstring(), error, now));
    CHECK(error == "addon.json: \"id\" is missing");
    CHECK(ThisAddonPlatform().ombra > AddonVersion{0, 0, 0});
}

TEST_CASE("addons: the scan keeps the highest valid version of each id") {
    const fs::path root = fs::path(TestOutputPath(L"addons-scan"));
    fs::remove_all(root);
    WriteText(root / "motion-blur" / "1.0.0" / "addon.json", ManifestWith("motion-blur", "1.0.0"));
    WriteText(root / "motion-blur" / "1.10.0" / "addon.json", ManifestWith("motion-blur", "1.10.0"));
    WriteText(root / "motion-blur" / "1.9.0" / "addon.json", ManifestWith("motion-blur", "1.9.0"));
    // Invalid, folder lies about its version, folder lies about its id: all skipped.
    WriteText(root / "motion-blur" / "2.0.0" / "addon.json", "{");
    WriteText(root / "motion-blur" / "3.0.0" / "addon.json", ManifestWith("motion-blur", "1.0.0"));
    WriteText(root / "other" / "1.0.0" / "addon.json", ManifestWith("motion-blur", "1.0.0"));
    std::string needs_api_9 = ManifestWith("future", "1.0.0");
    needs_api_9.replace(needs_api_9.find("\"api\":1"), 7, "\"api\":9");
    WriteText(root / "future" / "1.0.0" / "addon.json", needs_api_9);
    // Too large to read.
    WriteText(root / "big" / "1.0.0" / "addon.json", ManifestWith("big", "1.0.0", ",\"pad\":\"" +
                                                    std::string(kAddonManifestMaxBytes, 'x') + "\""));
    WriteText(root / "watermark" / "0.1.0" / "addon.json", ManifestWith("watermark", "0.1.0"));
    fs::create_directories(root / "empty" / "1.0.0");

    const std::vector<InstalledAddon> found = ScanAddons(root.wstring(), {1, {0, 4, 0}});
    REQUIRE(found.size() == 3);
    // Too new an API: listed, with nothing that could start it.
    CHECK(found[0].manifest.id == "future");
    CHECK(found[0].manifest.api == 9);
    CHECK_FALSE(found[0].manifest.name.empty());
    CHECK(found[0].manifest.triggers == AddonTriggers{});
    CHECK(found[0].manifest.scopes == AddonScopes{});
    CHECK(found[0].manifest.clip_actions.empty());
    CHECK(found[0].entry_path.empty());
    CHECK(found[1].manifest.id == "motion-blur");
    CHECK(found[1].manifest.version == AddonVersion{1, 10, 0});
    CHECK(found[1].dir == (root / "motion-blur" / "1.10.0").wstring());
    CHECK(found[1].entry_path == (root / "motion-blur" / "1.10.0").wstring() + L"\\bin\\blur.exe");
    CHECK(found[2].manifest.id == "watermark");

    // A lower version that runs is kept over one too new, which is kept over an outdated one.
    std::string newer = ManifestWith("future", "0.9.0");
    WriteText(root / "future" / "0.9.0" / "addon.json", newer);
    CHECK(ScanAddons(root.wstring(), {1, {0, 4, 0}})[0].manifest.version == AddonVersion{0, 9, 0});
    WriteText(root / "future" / "1.1.0" / "addon.json", ManifestWith("future", "1.1.0"));
    AddonPlatform between{5, {0, 4, 0}};
    between.api_min = 5;
    CHECK(ScanAddons(root.wstring(), between)[0].manifest.version == AddonVersion{1, 0, 0});
    AddonPlatform later{9, {0, 4, 0}};
    later.api_min = 5;
    const std::vector<InstalledAddon> fits = ScanAddons(root.wstring(), later);  // "future" 1.0.0 runs there
    REQUIRE(fits.size() == 3);
    CHECK(fits[0].manifest.version == AddonVersion{1, 0, 0});
    CHECK_FALSE(fits[0].entry_path.empty());
    CHECK(ScanAddons((root / "missing").wstring()).empty());
    CHECK(ScanAddons(L"").empty());
}

TEST_CASE("addons: an isolated instance keeps its add-ons in its own folder") {
    CHECK(AddonsRoot() == Instance().data_dir + L"\\addons");
    CHECK(Instance().isolated);
}

namespace {

// Installs ombra-addon-stub.exe as add-on `id` under this run's add-ons root, doing `instructions`
// (addon_stub.cpp's stub.txt).
InstalledAddon InstallStub(const std::string& id, const std::string& instructions, bool full_access = false,
                           const std::string& triggers = R"("triggers":["clip_saved"])") {
    wchar_t self[MAX_PATH]{};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const fs::path stub = fs::path(self).parent_path() / L"ombra-addon-stub.exe";
    const fs::path dir  = fs::path(AddonsRoot()) / id / "1.0.0";
    // The run a subcase before this one ended may still be exiting, which keeps its exe in use.
    std::error_code ec;
    for (int i = 0; i < 500; ++i) {
        fs::remove_all(dir, ec);
        if (!ec) break;
        Sleep(10);
    }
    REQUIRE_MESSAGE(!ec, ec.message());
    fs::create_directories(dir);
    fs::copy_file(stub, dir / L"stub.exe");
    WriteText(dir / "stub.txt", instructions);
    WriteText(dir / "addon.json", R"({"id":")" + id + R"(","name":"Stub","version":"1.0.0","author":"Tests","api":1,)"
                                  R"("entry":"stub.exe",)" + triggers +
                                  (full_access ? R"(,"access":"full")" : "") + "}");
    for (InstalledAddon& a : ScanAddons(AddonsRoot()))
        if (a.manifest.id == id) return a;
    FAIL("the stub add-on didn't scan");
    return {};
}

}  // namespace

// sdk/ombra.h's JSON, checked inside the stub that is built on it (addon_stub.cpp JsonSelfTest).
TEST_CASE("addons: the SDK's JSON parses and writes what Ombra's messages need") {
    wchar_t self[MAX_PATH]{};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const std::wstring exe = (fs::path(self).parent_path() / L"ombra-addon-stub.exe").wstring();
    std::wstring       cmd = L"\"" + exe + L"\" --json-selftest";
    STARTUPINFOW        si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    REQUIRE(CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi));
    WaitForSingleObject(pi.hProcess, 10000);
    DWORD code = STILL_ACTIVE;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CHECK(code == 0);  // else the number of the check that failed
}

namespace {

// One line from an overlapped pipe handle, or "" after `timeout_ms` or a closed pipe.
std::string ReadLineFrom(HANDLE pipe, DWORD timeout_ms) {
    std::string    text;
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;
    OVERLAPPED     ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    while (text.find('\n') == std::string::npos) {
        char  buf[1024];
        DWORD got = 0;
        ResetEvent(ov.hEvent);
        if (!ReadFile(pipe, buf, sizeof(buf), nullptr, &ov)) {
            if (GetLastError() != ERROR_IO_PENDING) break;
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline || WaitForSingleObject(ov.hEvent, static_cast<DWORD>(deadline - now)) != WAIT_OBJECT_0) {
                CancelIoEx(pipe, &ov);
                GetOverlappedResult(pipe, &ov, &got, TRUE);
                break;
            }
        }
        if (!GetOverlappedResult(pipe, &ov, &got, FALSE) || got == 0) break;
        text.append(buf, got);
    }
    CloseHandle(ov.hEvent);
    const size_t nl = text.find('\n');
    return nl == std::string::npos ? std::string() : text.substr(0, nl);
}

// A stand-in for Ombra's pipe: one listening instance with the same owner-only DACL.
struct OwnerOnlyPipe {
    std::wstring name;
    HANDLE       h = INVALID_HANDLE_VALUE;
    OwnerOnlyPipe() {
        name = L"\\\\.\\pipe\\OmbraAddonTest-" + std::to_wstring(GetCurrentProcessId());
        PSECURITY_DESCRIPTOR sd = nullptr;
        ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(A;;GA;;;OW)(A;;GA;;;SY)", SDDL_REVISION_1, &sd, nullptr);
        SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
        h = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_REJECT_REMOTE_CLIENTS, 4, 4096,
                             4096, 0, &sa);
        LocalFree(sd);
    }
    ~OwnerOnlyPipe() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
};

struct ContainerCleanup {
    std::string id;
    ~ContainerCleanup() { DeleteAddonContainer(id); }
};

}  // namespace

TEST_CASE("addons: an isolated instance's containers never share the installed Ombra's") {
    const std::wstring name = AddonContainerName("abcdefghijabcdefghijabcdefghijabcdefghij");
    CHECK(name.rfind(L"Ombra.Addon.abcdefghij", 0) == 0);
    CHECK(name != L"Ombra.Addon.abcdefghijabcdefghijabcdefghijabcdefghij");
    CHECK(name.size() <= 64);
}

TEST_CASE("addons: a confined add-on talks only over the connection it was handed") {
    const OwnerOnlyPipe ombra_pipe;
    REQUIRE(ombra_pipe.h != INVALID_HANDLE_VALUE);
    const std::wstring user_file = TestOutputPath(L"addons-user-file.txt");
    WriteText(user_file, "private");

    // Ombra's own environment may hold the user's secrets: a confined add-on isn't given it.
    SetEnvironmentVariableW(L"OMBRA_TEST_SECRET", L"secret");
    struct Unset {
        ~Unset() { SetEnvironmentVariableW(L"OMBRA_TEST_SECRET", nullptr); }
    } unset;

    struct Case {
        const char* id;
        const char* scopes;
        bool        full_access;
        const char* line;
    };
    // 5: ERROR_ACCESS_DENIED
    for (const Case& c : {
             Case{"stub-confined", "", false,
                  R"({"type":"probe","pipe_by_name":5,"user_file":5,"screen":false,"secret":false,"system_root":true,"internet":false,"media":false})"},
             Case{"stub-internet", R"("internet")", false,
                  R"({"type":"probe","pipe_by_name":5,"user_file":5,"screen":false,"secret":false,"system_root":true,"internet":true,"media":false})"},
             Case{"stub-media", R"("media")", false,
                  R"({"type":"probe","pipe_by_name":5,"user_file":5,"screen":false,"secret":false,"system_root":true,"internet":false,"media":true})"},
             Case{"stub-media-internet", R"("media","internet")", false,
                  R"({"type":"probe","pipe_by_name":5,"user_file":5,"screen":false,"secret":false,"system_root":true,"internet":true,"media":true})"},
             Case{"stub-window", R"("window")", false,
                  R"({"type":"probe","pipe_by_name":5,"user_file":5,"screen":true,"secret":false,"system_root":true,"internet":false,"media":false})"},
             Case{"stub-full", "", true,
                  R"({"type":"probe","pipe_by_name":0,"user_file":0,"screen":true,"secret":true,"system_root":true,"internet":false,"media":false})"},
         }) {
        CAPTURE(c.id);
        const ContainerCleanup cleanup{c.id};
        const InstalledAddon   addon = InstallStub(
            c.id, "probe\n" + NarrowUtf8(ombra_pipe.name) + "\n" + NarrowUtf8(user_file) + "\n", c.full_access,
            std::string(R"("triggers":["clip_saved"],"scopes":[)") + c.scopes + "]");
        std::string                 error;
        std::optional<AddonProcess> process = LaunchAddon(addon, "", error);
        REQUIRE_MESSAGE(process, error);
        const HANDLE pipe = process->TakePipe();
        REQUIRE(pipe);
        const std::string line = ReadLineFrom(pipe, 10000);
        CHECK(line == c.line);
        CloseHandle(pipe);
    }
}

TEST_CASE("addons: confined add-ons can't reach each other's windows, nor one on the screen their desktop") {
    const ContainerCleanup cleanup[] = {{"stub-window-a"}, {"stub-reach"}, {"stub-inside"}, {"stub-outside"}};
    const auto start = [](const InstalledAddon& addon, HANDLE& pipe) {
        std::string                 error;
        std::optional<AddonProcess> process = LaunchAddon(addon, "", error);
        REQUIRE_MESSAGE(process, error);
        pipe = process->TakePipe();
        return process;
    };
    HANDLE     window_pipe = nullptr, reach_pipe = nullptr, inside_pipe = nullptr, outside_pipe = nullptr;
    const auto window = start(InstallStub("stub-window-a", "window\n"), window_pipe);
    const std::string opened = ReadLineFrom(window_pipe, 10000);
    CAPTURE(opened);
    REQUIRE_FALSE(opened.empty());
    const JsonValue at = ParseJson(opened);
    CHECK(at.Find("self")->str == "dsact");  // each kind arrives when it may

    const auto number = [&](const char* key) { return std::to_string(static_cast<unsigned long>(at.Find(key)->num)); };
    const auto reach  = start(InstallStub("stub-reach", "reach\n" + number("hwnd") + "\n" + number("thread") + "\n"),
                              reach_pipe);
    // It tried, and sees the window: they do share the desktop.
    CHECK(ReadLineFrom(reach_pipe, 15000).rfind(R"({"exists":true,"found":true,)", 0) == 0);
    DWORD      wrote = 0;
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!WriteFile(window_pipe, "\n", 1, nullptr, &ov)) GetOverlappedResult(window_pipe, &ov, &wrote, TRUE);
    CloseHandle(ov.hEvent);
    CHECK(ReadLineFrom(window_pipe, 10000) == R"({"others":""})");

    const std::string hidden = "desktop\n" + at.Find("station")->str + "\\" + at.Find("desktop")->str + "\n";
    {
        const auto inside = start(InstallStub("stub-inside", hidden), inside_pipe);
        CHECK(ReadLineFrom(inside_pipe, 15000).rfind(R"({"started":true,"there":true,)", 0) == 0);
        CloseHandle(inside_pipe);
        REQUIRE(WaitForSingleObject(inside->process(), 5000) == WAIT_OBJECT_0);  // its folder is replaced next
    }
    // Scope "window" keeps an add-on on the user's desktop: an outsider to the hidden one, also when
    // it was let onto that before (an update that adds the scope).
    for (const char* id : {"stub-outside", "stub-inside"}) {
        CAPTURE(id);
        const auto outside =
            start(InstallStub(id, hidden, false, R"("triggers":["clip_saved"],"scopes":["window"])"), outside_pipe);
        CHECK(ReadLineFrom(outside_pipe, 15000).rfind(R"({"started":true,"there":false,)", 0) == 0);
        CloseHandle(outside_pipe);
    }
    for (HANDLE pipe : {window_pipe, reach_pipe}) CloseHandle(pipe);
}

TEST_CASE("addons: closing an add-on ends its process, and an exit reaches its connection") {
    const ContainerCleanup cleanup{"stub-wait"};
    const InstalledAddon   addon = InstallStub("stub-wait", "wait\n");
    std::string                 error;
    std::optional<AddonProcess> process = LaunchAddon(addon, "", error);
    REQUIRE_MESSAGE(process, error);
    HANDLE watch = nullptr;
    REQUIRE(DuplicateHandle(GetCurrentProcess(), process->process(), GetCurrentProcess(), &watch, SYNCHRONIZE, FALSE, 0));
    CHECK(WaitForSingleObject(watch, 200) == WAIT_TIMEOUT);  // it waits on its connection
    process->Close();
    CHECK(WaitForSingleObject(watch, 5000) == WAIT_OBJECT_0);
    CloseHandle(watch);

    const ContainerCleanup crash_cleanup{"stub-crash"};
    const InstalledAddon   crashing = InstallStub("stub-crash", "crash\n");
    process = LaunchAddon(crashing, "", error);
    REQUIRE_MESSAGE(process, error);
    const HANDLE pipe = process->TakePipe();
    REQUIRE(WaitForSingleObject(process->process(), 10000) == WAIT_OBJECT_0);
    DWORD code = 0;
    CHECK(GetExitCodeProcess(process->process(), &code));
    CHECK(code == 0xC0000005);
    // A broken pipe at once, not the read's timeout: a server thread on this connection must end.
    const ULONGLONG before = GetTickCount64();
    CHECK(ReadLineFrom(pipe, 5000).empty());
    CHECK(GetTickCount64() - before < 1000);
    CloseHandle(pipe);
}

TEST_CASE("addons: a missing entry fails to start and leaves nothing behind") {
    const ContainerCleanup cleanup{"stub-missing"};
    InstalledAddon addon = InstallStub("stub-missing", "exit\n");
    fs::remove(fs::path(addon.entry_path));
    std::string error;
    CHECK_FALSE(LaunchAddon(addon, "", error));
    CHECK(error == "couldn't start the add-on");
}

namespace {

constexpr char kClipActionTriggers[] =
    R"("triggers":["clip_action"],"clip_actions":[{"id":"blur","title":"Blur"}],"scopes":["observe"])";
// The same, granted every clip scope.
constexpr char kClipTools[] =
    R"("triggers":["clip_action"],"clip_actions":[{"id":"blur","title":"Blur"}],"scopes":["clip_read","clip_write","progress"])";

// A real pipe server serving the host's add-ons, and every run's end.
struct HostRig {
    std::wstring root = TestRoot();  // the clips folder
    EventHub     events;
    std::optional<JsonValue> cs2_reply;  // answers cs2_data instead of the host; set before a run
    // An add-on's requests go to the host as engine_pipe.cpp sends them; the rest answer {}.
    PipeServer server{[](const JsonValue&, const PipeCaller&) { return JsonValue::MakeObject(); },
                      [this](const JsonValue& req, const PipeCaller& caller) {
                          const JsonValue*   type = req.Find("type");
                          const std::string  t    = type ? type->str : std::string();
                          if (t == "clip_read") return host.ClipRead(caller.addon_run_id, req);
                          if (t == "clip_write") return host.ClipWrite(caller.addon_run_id, req);
                          if (t == "clip_write_finish") return host.ClipWriteFinish(caller.addon_run_id, req);
                          if (t == "progress") return host.Progress(caller.addon_run_id, req);
                          if (t == "frame_pass") return host.FramePass(caller.addon_run_id, req);
                          if (t == "log") return host.LogText(caller.addon_run_id, req);
                          if (t == "fail") return host.FailText(caller.addon_run_id, req);
                          if (t == "numbers") return host.Numbers(caller.addon_run_id, req);
                          if (t == "panel") return host.Panel(caller.addon_run_id, req);
                          if (t == "picture") return host.Picture(caller.addon_run_id, req);
                          if (t == "cs2_data") return cs2_reply ? *cs2_reply : host.Cs2Socket(caller.addon_run_id);
                          return JsonValue::MakeObject();
                      },
                      nullptr, &events};
    std::mutex               mutex;
    std::vector<std::string> ended_ids;
    std::vector<AddonRunEnd> ends;
    std::atomic<bool>        served_bundled{false};  // the last run's PipeCaller::addon_bundled
    AddonHost                host{[this](HANDLE pipe, PipeCaller caller) {
                       served_bundled = caller.addon_bundled;
                       return server.ServeAddon(pipe, std::move(caller));
                   },
                   [this] { return root; },
                   [this](const std::string& id, const AddonRunEnd& end) {
                       std::lock_guard<std::mutex> lock(mutex);
                       ended_ids.push_back(id);
                       ends.push_back(end);
                   }};
    HostRig() {
        host.SetEvents(&events);
        host.SetLanguage([] { return std::string("pt-BR"); });
        server.SetAddonHello([this](const PipeCaller& caller, JsonValue& resp) { host.AddHelloFields(caller, resp); });
        REQUIRE(server.Start());
        fs::remove(AddonApprovalsPath());
    }
    ~HostRig() {
        host.Stop();
        fs::remove(AddonApprovalsPath());
    }
    // The n-th run's end, once it came (10 s at most).
    std::optional<AddonRunEnd> End(size_t n) {
        for (int i = 0; i < 1000; ++i) {
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (ends.size() > n) return ends[n];
            }
            Sleep(10);
        }
        return std::nullopt;
    }
};

// A real clip in the clips folder (the test root): the fixture's video, no audio.
std::wstring AClip(const std::wstring& name = L"addons-clip.mp4") {
    const std::wstring clip = TestOutputPath(name);
    const H264Fixture& fx   = StandardFixture();
    std::vector<MuxAu> aus;
    for (size_t i = 0; i < fx.aus.size(); ++i) aus.push_back({fx.aus[i].annexb, fx.aus[i].idr, i});
    REQUIRE(MuxWriteMp4(clip, fx.sps_pps, fx.width, fx.height, fx.fps, aus));
    return clip;
}

std::string RewriteManifest(const InstalledAddon& addon, const std::string& from, const std::string& to) {
    const fs::path path = fs::path(addon.dir) / "addon.json";
    std::ifstream  in(path, std::ios::binary);
    std::string    text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    const size_t at = text.find(from);
    REQUIRE(at != std::string::npos);
    text.replace(at, from.size(), to);
    WriteText(path, text);
    return text;
}

size_t ThreadsOfThisProcess() {
    size_t       n    = 0;
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te{sizeof(te)};
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
        if (te.th32OwnerProcessID == GetCurrentProcessId()) ++n;
    CloseHandle(snap);
    return n;
}

}  // namespace

TEST_CASE("addons host: an allowed clip action starts confined and hears its clip in the hello") {
    const ContainerCleanup cleanup{"stub-hello"};
    const std::wstring     clip  = AClip();
    const InstalledAddon   addon = InstallStub("stub-hello", "hello\nblur\n" + NarrowUtf8(clip) + "\n", false,
                                               kClipTools);
    HostRig rig;
    rig.host.Scan();
    std::string error;
    CHECK_FALSE(rig.host.RunClipAction("stub-hello", "blur", clip, error));
    CHECK(error == "this add-on hasn't been allowed yet");

    REQUIRE(ApproveAddon(addon, error));
    REQUIRE_MESSAGE(rig.host.RunClipAction("stub-hello", "blur", clip, error), error);
    const std::optional<AddonRunEnd> end = rig.End(0);
    REQUIRE(end);
    CHECK(end->exit_code == 0);  // 3: another run, 4: no good hello reply
    CHECK_FALSE(end->crashed);
    CHECK(rig.host.Running() == 0);

    CHECK_FALSE(rig.host.RunClipAction("stub-hello", "sharpen", clip, error));
    CHECK(error == "that add-on has no such clip action");
    CHECK_FALSE(rig.host.RunClipAction("stub-hello", "blur", clip + L".missing", error));
    CHECK(error == "that clip can't be found");
    CHECK_FALSE(rig.host.RunClipAction("not-installed", "blur", clip, error));
    CHECK(error == "that add-on isn't installed");
}

namespace {

constexpr char kGameTriggers[] = R"("triggers":["game"],"games":["ombra-test-game.exe"],"scopes":["clips","clip_write"])";

// A process standing in for a game: the stub under another exe's name, sleeping.
struct FakeGame {
    std::wstring        exe;
    PROCESS_INFORMATION pi{};
    explicit FakeGame(const wchar_t* name = L"Ombra-Test-Game.exe") {
        wchar_t self[MAX_PATH]{};
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        const fs::path dir = fs::path(TestRoot()) / L"game";
        fs::create_directories(dir);
        exe = (dir / name).wstring();
        std::error_code ec;  // still running from the case before: the same file
        fs::copy_file(fs::path(self).parent_path() / L"ombra-addon-stub.exe", exe, fs::copy_options::overwrite_existing, ec);
        std::wstring cmd = L"\"" + exe + L"\" --play";
        STARTUPINFOW si{sizeof(si)};
        REQUIRE(CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi));
    }
    void Quit() {
        TerminateProcess(pi.hProcess, 0);
        WaitForSingleObject(pi.hProcess, 5000);
    }
    ~FakeGame() {
        Quit();
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
};

bool RunningSoon(AddonHost& host, size_t want) {
    for (int i = 0; i < 1000 && host.Running() != want; ++i) Sleep(10);
    return host.Running() == want;
}

}  // namespace

TEST_CASE("addons host: a game add-on runs from its game's focus to its exit") {
    const ContainerCleanup cleanup{"stub-game"}, other_cleanup{"stub-other"};
    const InstalledAddon   addon = InstallStub("stub-game", "game\nOmbra-Test-Game.exe\n", false, kGameTriggers);
    const InstalledAddon   other = InstallStub("stub-other", "game\nother.exe\n", false,
                                               R"("triggers":["game"],"games":["other.exe"])");
    HostRig     rig;
    std::string error;
    rig.host.Scan();
    REQUIRE(ApproveAddon(other, error));
    FakeGame game;

    rig.host.SetGame(game.exe, "Test Game", game.pi.dwProcessId);
    Sleep(200);
    CHECK(rig.host.Running() == 0);  // not allowed yet
    REQUIRE(ApproveAddon(addon, error));
    REQUIRE(rig.host.SetEnabled("stub-game", false, error));
    REQUIRE(rig.host.SetEnabled("stub-game", true, error));
    REQUIRE(RunningSoon(rig.host, 1));
    CHECK(rig.host.Runs().empty());  // no clip shows it as working on it

    rig.host.SetGame(L"", "", 0);  // Alt+Tab
    rig.host.SetGame(game.exe, "Test Game", game.pi.dwProcessId);
    Sleep(200);
    CHECK(rig.host.Running() == 1);
    CHECK_FALSE(rig.host.Uninstall("stub-game", error));
    CHECK(error == "it's running with your game: turn it off first, or close the game");

    game.Quit();
    const std::optional<AddonRunEnd> end = rig.End(0);
    REQUIRE(end);
    CHECK(end->exit_code == 0);  // else the stub's failed step
    CHECK(end->game);
    CHECK(end->cancelled);
    Sleep(100);
    CHECK(rig.host.Running() == 0);
    std::lock_guard<std::mutex> lock(rig.mutex);
    CHECK(rig.ended_ids == std::vector<std::string>{"stub-game"});
}

TEST_CASE("addons host: turning a game add-on off ends it, and on starts it again") {
    const ContainerCleanup cleanup{"stub-switch"};
    const InstalledAddon   addon = InstallStub("stub-switch", "game\nOmbra-Test-Game.exe\n", false,
                                               R"("triggers":["game"],"games":["*"],"scopes":["clips"])");
    HostRig     rig;
    std::string error;
    rig.host.Scan();
    REQUIRE(ApproveAddon(addon, error));
    FakeGame game;
    rig.host.SetGame(game.exe, "Test Game", game.pi.dwProcessId);
    REQUIRE(RunningSoon(rig.host, 1));
    // It says hello and places its marker first, or it would end before it listens.
    Sleep(500);
    REQUIRE(rig.host.SetEnabled("stub-switch", false, error));
    std::optional<AddonRunEnd> end = rig.End(0);
    REQUIRE(end);
    CHECK(end->cancelled);
    REQUIRE(rig.host.SetEnabled("stub-switch", true, error));
    CHECK(RunningSoon(rig.host, 1));
    // Another game takes over: its run ends and one for that game starts.
    FakeGame next(L"ombra-next-game.exe");
    rig.host.SetGame(next.exe, "Test Game", next.pi.dwProcessId);
    REQUIRE(rig.End(1));
    REQUIRE(rig.End(2));  // the stub expects the first game's name: 3
    CHECK(rig.End(2)->exit_code == 3);
    Sleep(200);
    CHECK(rig.host.Running() == 0);  // not again for this game
}

namespace {
bool FileSoon(const std::wstring& path, bool there);
}

TEST_CASE("addons host: a game switched off in an add-on's settings doesn't start it") {
    const ContainerCleanup cleanup{"stub-own"};
    const FakeSteam        steam(L"host-own");
    const InstalledAddon   addon = InstallStub("stub-own", "game\nOmbra-Test-Game.exe\n", false,
        R"("triggers":["game"],"games":["ombra-test-game.exe"],"scopes":["clips","cs2_data"],)"
        R"("settings":[{"id":"on","type":"checkbox","title":"On","default":true}],)"
        R"("game_settings":[{"game":"ombra-test-game.exe","title":"Test","switch":"on"}])");
    HostRig     rig;
    std::string error;
    rig.host.SetStoredSettings(ParseJson(R"({"stub-own":{"on":false}})"));
    REQUIRE(ApproveAddon(addon, error));
    rig.host.Scan();
    REQUIRE(FileSoon(steam.Config("stub-own"), true));
    FakeGame game;
    rig.host.SetGame(game.exe, "Test Game", game.pi.dwProcessId);
    Sleep(300);
    CHECK(rig.host.Running() == 0);
    // Saved while the game runs: on starts it, off ends it, on starts it again.
    rig.host.SettingsSaved("stub-own", JsonValue{});
    REQUIRE(RunningSoon(rig.host, 1));
    Sleep(500);  // it says hello first, or it would end before it listens
    rig.host.SettingsSaved("stub-own", ParseJson(R"({"on":false})"));
    const std::optional<AddonRunEnd> end = rig.End(0);
    REQUIRE(end);
    CHECK(end->cancelled);
    Sleep(200);
    CHECK(rig.host.Running() == 0);
    CHECK(fs::exists(steam.Config("stub-own")));  // only Counter-Strike 2's own switch removes it
    rig.host.SettingsSaved("stub-own", JsonValue{});
    CHECK(RunningSoon(rig.host, 1));
    game.Quit();
    CHECK(rig.End(1));
    REQUIRE_MESSAGE(rig.host.Uninstall("stub-own", error), error);
}

TEST_CASE("addons manifest: preview_settings needs panels and settings") {
    std::string error;
    const std::string panels = R"(,"scopes":["panels"],"panels":[{"id":"p","title":"P"}])", settings = R"(,"settings":[{"id":"on","type":"checkbox","title":"On","default":true}])";
    const auto with = [&](const std::string& extra) {
        return Parse(std::string(R"({"id":"a","name":"A","version":"1.0.0","author":"T","api":1,"entry":"a.exe","triggers":["game"],"games":["x.exe"])") + extra + "}", &error);
    };
    const auto on = with(panels + settings + R"(,"preview_settings":true)");
    REQUIRE_MESSAGE(on, error);
    CHECK(on->preview_settings);
    CHECK_FALSE(with(panels + settings)->preview_settings);
    CHECK_FALSE(with(panels + R"(,"preview_settings":true)"));
    CHECK_FALSE(with(panels + settings + R"(,"preview_settings":1)"));
}

TEST_CASE("addons host: unsaved settings reach an add-on that previews them while its panels are arranged") {
    const ContainerCleanup cleanup{"stub-preview"};
    bool                   declared = true;
    SUBCASE("declared") {}
    SUBCASE("not declared") { declared = false; }
    const InstalledAddon addon = InstallStub("stub-preview", "game\nOmbra-Test-Game.exe\n", false,
        std::string(R"("triggers":["game"],"games":["ombra-test-game.exe"],"scopes":["clips","panels"],"panels":[{"id":"p","title":"P"}],)") +
        (declared ? R"("preview_settings":true,)" : "") +
        R"("settings":[{"id":"on","type":"checkbox","title":"On","default":true},{"id":"big","type":"checkbox","title":"Big","default":false}],)"
        R"("game_settings":[{"game":"ombra-test-game.exe","title":"Test","switch":"on"}])");
    HostRig     rig;
    std::string error;
    REQUIRE(ApproveAddon(addon, error));
    rig.host.Scan();
    FakeGame game;
    rig.host.SetGame(game.exe, "Test Game", game.pi.dwProcessId);
    REQUIRE(RunningSoon(rig.host, 1));
    Sleep(500);
    Subscription heard(rig.events, false, "stub-preview");
    // What it heard last: "on big", or nothing.
    const auto last = [&] {
        std::vector<std::string> lines;
        heard.Take(lines);
        heard.Sent(lines.size());
        std::string out;
        for (const std::string& line : lines) {
            const JsonValue event = ParseJson(line);
            if (event.Find("event")->str != "settings") continue;
            const JsonValue* v = event.Find("settings");
            out = std::string(v->Find("on")->b ? "1" : "0") + (v->Find("big")->b ? "1" : "0");
        }
        return out;
    };
    const auto preview = [](const char* values) { return ParseJson(std::string(R"({"stub-preview":)") + values + "}"); };
    if (!declared) {
        rig.host.HoldPanels(7, true, preview(R"({"big":true})"));
        CHECK(last().empty());
        rig.host.SettingsSaved("stub-preview", ParseJson(R"({"big":true})"));
        CHECK(last() == "11");
        rig.host.HoldPanels(7, false);
        CHECK(last().empty());
    } else {
        rig.host.HoldPanels(7, true);
        CHECK(last().empty());
        rig.host.HoldPanels(7, true, preview(R"({"big":true})"));
        CHECK(last() == "11");
        rig.host.HoldPanels(7, true, preview(R"({"big":true})"));
        CHECK(last().empty());  // nothing new
        rig.host.HoldPanels(7, true, preview(R"({"big":"yes"})"));
        CHECK(last() == "10");  // not a value it takes
        rig.host.HoldPanels(7, true, preview(R"({"big":true})"));
        CHECK(last() == "11");
        // Opened again before the first one's end is noticed.
        rig.host.HoldPanels(8, true, preview(R"({"big":true})"));
        rig.host.HoldPanels(7, false);
        CHECK(last().empty());
        rig.host.HoldPanels(8, false);
        CHECK(last() == "10");
        // Saved: the end of the preview changes nothing more.
        rig.host.HoldPanels(9, true, preview(R"({"big":true})"));
        rig.host.SettingsSaved("stub-preview", ParseJson(R"({"big":true})"));
        CHECK(last() == "11");
        rig.host.HoldPanels(9, true);
        rig.host.HoldPanels(9, false);
        CHECK(last().empty());
        // Its switch for this game, tried off, doesn't end it.
        rig.host.HoldPanels(9, true, preview(R"({"on":false})"));
        CHECK(last() == "00");
        Sleep(200);
        CHECK(rig.host.Running() == 1);
        rig.host.HoldPanels(9, false);
        CHECK(last() == "11");
    }
    game.Quit();
    CHECK(rig.End(0));
    REQUIRE_MESSAGE(rig.host.Uninstall("stub-preview", error), error);
}

TEST_CASE("addons host: Counter-Strike 2 switched off in an add-on's settings has no file in its folder") {
    const ContainerCleanup cleanup{"stub-cs2-switch"};
    const FakeSteam        steam(L"host-switch");
    const InstalledAddon   addon = InstallStub("stub-cs2-switch", "cs2-off\n", false,
        R"("triggers":["game"],"games":["cs2.exe","ombra-test-game.exe"],"scopes":["cs2_data"],)"
        R"("settings":[{"id":"cs2","type":"checkbox","title":"CS2","default":true},)"
        R"({"id":"racer","type":"checkbox","title":"Racer","default":true}],)"
        R"("game_settings":[{"game":"cs2.exe","title":"CS2","switch":"cs2"},{"game":"ombra-test-game.exe","title":"Racer","switch":"racer"}])");
    HostRig            rig;
    std::string        error;
    const std::wstring file = steam.Config("stub-cs2-switch");
    rig.host.SetStoredSettings(ParseJson(R"({"stub-cs2-switch":{"cs2":false}})"));
    REQUIRE(ApproveAddon(addon, error));
    rig.host.Scan();
    Sleep(300);
    CHECK_FALSE(fs::exists(file));
    rig.host.SettingsSaved("stub-cs2-switch", ParseJson(R"({"racer":false})"));
    REQUIRE(FileSoon(file, true));
    const std::string text = steam.ConfigText("stub-cs2-switch");
    rig.host.SettingsSaved("stub-cs2-switch", ParseJson(R"({"cs2":false})"));
    REQUIRE(FileSoon(file, false));
    rig.host.SettingsSaved("stub-cs2-switch", JsonValue{});
    REQUIRE(FileSoon(file, true));
    CHECK(steam.ConfigText("stub-cs2-switch") == text);  // a CS2 that ran all along still posts to it
    // Run for its other game while CS2 is off, it is told why it gets no data.
    rig.host.SettingsSaved("stub-cs2-switch", ParseJson(R"({"cs2":false})"));
    REQUIRE(FileSoon(file, false));
    FakeGame game;
    rig.host.SetGame(game.exe, "Racer", game.pi.dwProcessId);
    const std::optional<AddonRunEnd> end = rig.End(0);
    REQUIRE(end);
    CHECK(end->exit_code == 0);
    game.Quit();
    REQUIRE_MESSAGE(rig.host.Uninstall("stub-cs2-switch", error), error);
}

namespace {

// Counters of a game that renders all the time; `reads` counts what was asked of it.
struct BusyGameSource final : PerfSource {
    struct Counted final : Game {
        explicit Counted(std::atomic<int>& r) : reads(r) {}
        bool Read(std::vector<NodeCounters>& out) override {
            const uint32_t n = static_cast<uint32_t>(++reads);
            out              = {{{LUID{1, 0}, 0}, n * 60, n * 1000ull}};
            return true;
        }
        std::atomic<int>& reads;
    };
    explicit BusyGameSource(std::atomic<int>& r) : reads(r) {}
    std::unique_ptr<Game> Open(uint32_t, const std::wstring&) override { return std::make_unique<Counted>(reads); }
    std::optional<uint64_t> NodeBusy(const GpuNode&) override { return std::nullopt; }
    GpuSensors Sensors(const AdapterId&) override { return {61.0, std::nullopt, std::nullopt}; }
    int64_t Now() override { return static_cast<int64_t>(GetTickCount64()) * 10000 + ++at; }
    std::atomic<int>& reads;
    int64_t           at = 0;
};

}  // namespace

TEST_CASE("addons host: a game add-on gets the numbers it asks for until its game ends") {
    const ContainerCleanup cleanup{"stub-numbers"};
    const InstalledAddon   addon = InstallStub("stub-numbers", "numbers\n", false,
                                               R"("triggers":["game"],"games":["ombra-test-game.exe"],"scopes":["performance"])");
    std::atomic<int> reads{0}, made{0};
    HostRig          rig;
    rig.host.SetPerfSource([&] { ++made; return std::make_unique<BusyGameSource>(reads); }, 20);
    rig.host.SetDroppedFrames([] { return std::optional<double>(3); });
    std::string error;
    rig.host.Scan();
    REQUIRE(ApproveAddon(addon, error));
    CHECK(made == 0);  // nothing is set up before an add-on asks
    FakeGame game;
    rig.host.SetGame(game.exe, "Test Game", game.pi.dwProcessId);
    for (int i = 0; i < 1000 && reads < 10; ++i) Sleep(10);
    REQUIRE(reads >= 10);
    CHECK(made == 1);
    game.Quit();
    const std::optional<AddonRunEnd> end = rig.End(0);
    REQUIRE(end);
    CHECK(end->exit_code == 0);
    Sleep(50);  // a read under way ends
    const int after = reads;
    Sleep(100);
    CHECK(reads == after);
}

TEST_CASE("addons host: only a game's run gets performance numbers") {
    const ContainerCleanup cleanup{"stub-clip-numbers"};
    const InstalledAddon   addon = InstallStub(
        "stub-clip-numbers", "numbers-refused\n", false,
        R"("triggers":["clip_action"],"clip_actions":[{"id":"blur","title":"Blur"}],"scopes":["performance"])");
    std::atomic<int> made{0}, reads{0};
    HostRig          rig;
    rig.host.SetPerfSource([&] { ++made; return std::make_unique<BusyGameSource>(reads); }, 20);
    std::string error;
    rig.host.Scan();
    REQUIRE(ApproveAddon(addon, error));
    REQUIRE_MESSAGE(rig.host.RunClipAction("stub-clip-numbers", "blur", AClip(L"numbers-clip.mp4"), error), error);
    const std::optional<AddonRunEnd> end = rig.End(0);
    REQUIRE(end);
    CHECK(end->exit_code == 0);
    CHECK(made == 0);
}

TEST_CASE("addons host: a game add-on without the scope is refused performance numbers") {
    const ContainerCleanup cleanup{"stub-no-numbers"};
    const InstalledAddon   addon = InstallStub("stub-no-numbers", "numbers-refused\n", false, kGameTriggers);
    HostRig                rig;
    std::string            error;
    rig.host.Scan();
    REQUIRE(ApproveAddon(addon, error));
    FakeGame game;
    rig.host.SetGame(game.exe, "Test Game", game.pi.dwProcessId);
    const std::optional<AddonRunEnd> end = rig.End(0);
    REQUIRE(end);
    CHECK(end->exit_code == 0);
}

TEST_CASE("addons host: a game add-on's panels stay up until its game ends, and it is told when they show") {
    const ContainerCleanup cleanup{"stub-panels"};
    const InstalledAddon   addon = InstallStub("stub-panels", "panels\n", false,
                                               R"("triggers":["game"],"games":["ombra-test-game.exe"],"scopes":["panels"])");
    std::atomic<PanelsShown> screen{PanelsShown::kShown};
    std::atomic<int>         looks{0};
    std::atomic<uint32_t>    looked_for{0};
    // The stub in the drawing process's place, and what it would be sent.
    std::mutex             fed_mutex;
    std::vector<PanelFeed> fed;
    HANDLE                 drawing = nullptr;  // the last one
    std::atomic<int>       launches{0};
    HostRig                rig;
    std::atomic<bool>        second_display{true};
    rig.host.SetPanelLook([&](uint32_t pid) {
        looked_for = pid;
        ++looks;
        PanelScreen now = screen.load();
        now.game_device = "one";
        now.displays    = {ActiveDisplay{"#A#1", "", "one", false, {}}};
        if (second_display) now.displays.push_back(ActiveDisplay{"#B#1", "", "two", false, {}});
        return now;
    }, 20);
    PanelProcess::Times times;
    times.linger_ms = 50;
    rig.host.SetPanelProcess(
        [&](HANDLE feed) -> HANDLE {
            wchar_t self[MAX_PATH]{};
            GetModuleFileNameW(nullptr, self, MAX_PATH);
            const std::wstring  exe = (fs::path(self).parent_path() / L"ombra-addon-stub.exe").wstring();
            std::wstring        cmd = L"\"" + exe + L"\" --panels " + std::to_wstring(reinterpret_cast<uintptr_t>(feed)) + L" " +
                               TestOutputPath(L"addon-panels-told.txt");
            STARTUPINFOW        si{sizeof(si)};
            PROCESS_INFORMATION pi{};
            if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
                return nullptr;
            CloseHandle(pi.hThread);
            std::lock_guard<std::mutex> lock(fed_mutex);
            if (drawing) CloseHandle(drawing);
            DuplicateHandle(GetCurrentProcess(), pi.hProcess, GetCurrentProcess(), &drawing, 0, FALSE, DUPLICATE_SAME_ACCESS);
            ++launches;
            return pi.hProcess;
        },
        [&](PanelFeed& feed) {
            std::lock_guard<std::mutex> lock(fed_mutex);
            fed.push_back(feed);
        },
        times);
    const auto wait_text = [&](const std::string& text) {
        for (int i = 0; i < 1000; ++i) {
            const auto up = rig.host.Panels();
            if (up.size() == 1 && up[0].addon == "stub-panels" && up[0].id == "stats" &&
                up[0].panel.Find("layout")->Find("text")->str == text)
                return true;
            Sleep(10);
        }
        return false;
    };
    std::string error;
    rig.host.Scan();
    REQUIRE(ApproveAddon(addon, error));
    FakeGame game;
    CHECK(looks == 0);
    rig.host.SetGame(game.exe, "Test Game", game.pi.dwProcessId);
    REQUIRE(wait_text("seen"));
    CHECK(looked_for == game.pi.dwProcessId);
    const auto fed_text = [&](const std::string& text) {
        for (int i = 0; i < 1000; ++i, Sleep(10)) {
            std::lock_guard<std::mutex> lock(fed_mutex);
            if (!fed.empty() && fed.back().panels.size() == 1 &&
                fed.back().panels[0].panel.Find("layout")->Find("text")->str == text)
                return true;
        }
        return false;
    };
    REQUIRE(fed_text("seen"));
    {
        std::lock_guard<std::mutex> lock(fed_mutex);
        CHECK(fed.back().game_pid == game.pi.dwProcessId);
        CHECK(fed.back().panels[0].addon == "stub-panels");
        CHECK(fed.back().panels[0].dir == addon.dir);
    }
    CHECK(launches == 1);
    const auto ended_by_itself = [&] {
        DWORD code = STILL_ACTIVE;
        WaitForSingleObject(drawing, 5000);
        GetExitCodeProcess(drawing, &code);
        return code == 0;
    };
    CHECK(WaitForSingleObject(drawing, 200) == WAIT_TIMEOUT);
    screen = PanelsShown::kFullscreen;
    REQUIRE(wait_text("unseen"));
    CHECK(ended_by_itself());
    screen = PanelsShown::kShown;
    REQUIRE(wait_text("seen"));
    for (int i = 0; i < 1000 && launches < 2; ++i) Sleep(10);
    REQUIRE(launches == 2);
    CHECK(WaitForSingleObject(drawing, 200) == WAIT_TIMEOUT);
    // As the user arranged it, at once.
    const auto arrange = [&](const std::string& json) { rig.host.SetHudLayout(ParseHudLayout(ParseJson(json))); };
    const std::string everywhere =
        R"({"game":"","panels":[{"addon":"stub-panels","id":"stats","spot":"bottom_left","attached":false,"in_clips":false,"size":"large","opacity":0.5,"content_opacity":0.8}]})";
    arrange("[" + everywhere + "]");
    const auto fed_at = [&](const std::string& spot) {
        for (int i = 0; i < 1000; ++i, Sleep(10)) {
            std::lock_guard<std::mutex> lock(fed_mutex);
            if (!fed.empty() && fed.back().panels.size() == 1 && fed.back().panels[0].spot == spot) return true;
        }
        return false;
    };
    REQUIRE(fed_at("bottom_left"));
    {
        std::lock_guard<std::mutex> lock(fed_mutex);
        const PanelFeed::Item&      item = fed.back().panels[0];
        CHECK_FALSE(item.attached);
        CHECK_FALSE(item.in_clips);
        CHECK(item.scale == HudScale(HudSize::kLarge));
        CHECK(item.opacity == 0.5);
        CHECK(item.content_opacity == 0.8);
    }
    // On another display it stays while the game is behind something, and stands in over the game once that one is off.
    const auto fed_on = [&](const std::string& device) {
        for (int i = 0; i < 1000; ++i, Sleep(10)) {
            std::lock_guard<std::mutex> lock(fed_mutex);
            if (!fed.empty() && fed.back().panels.size() == 1 && fed.back().panels[0].device == device) return true;
        }
        return false;
    };
    arrange(R"([{"game":"","panels":[{"addon":"stub-panels","id":"stats","display":"#B#1"}]}])");
    REQUIRE(fed_on("two"));
    screen = PanelsShown::kBehind;
    Sleep(200);
    CHECK(WaitForSingleObject(drawing, 0) == WAIT_TIMEOUT);
    CHECK(wait_text("seen"));
    second_display = false;
    REQUIRE(wait_text("unseen"));
    CHECK(ended_by_itself());
    screen = PanelsShown::kShown;
    REQUIRE(wait_text("seen"));
    REQUIRE(fed_on(""));
    for (int i = 0; i < 1000 && launches < 3; ++i) Sleep(10);
    REQUIRE(launches == 3);
    // Hidden in this game alone: nothing is drawn, nor the screen looked at.
    arrange("[" + everywhere + R"(,{"game":"OMBRA-test-game.exe","panels":[{"addon":"stub-panels","id":"stats","hidden":true}]}])");
    REQUIRE(wait_text("unseen"));
    CHECK(ended_by_itself());
    Sleep(50);  // a look under way ends
    const int hidden_looks = looks;
    Sleep(100);
    CHECK(looks == hidden_looks);
    arrange("[]");
    REQUIRE(wait_text("seen"));
    REQUIRE(fed_at(""));
    for (int i = 0; i < 1000 && launches < 4; ++i) Sleep(10);
    REQUIRE(launches == 4);
    // Held by the overlay: nothing is drawn until the last one lets go, and the add-on hears nothing of it.
    rig.host.HoldPanels(7, true);
    rig.host.HoldPanels(8, true);
    CHECK(ended_by_itself());
    rig.host.HoldPanels(7, false);
    rig.host.HoldPanels(7, false);
    Sleep(100);
    CHECK(launches == 4);
    CHECK(wait_text("seen"));
    rig.host.HoldPanels(8, false);
    for (int i = 0; i < 1000 && launches < 5; ++i) Sleep(10);
    REQUIRE(launches == 5);
    game.Quit();
    CHECK(ended_by_itself());
    const std::optional<AddonRunEnd> end = rig.End(0);
    REQUIRE(end);
    CHECK(end->exit_code == 0);
    CHECK(rig.host.Panels().empty());
    Sleep(50);  // a look under way ends
    const int after = looks;
    Sleep(100);
    CHECK(looks == after);
}

TEST_CASE("addon manifest: the desktop trigger is for a game add-on's panels") {
    const auto parse = [](const std::string& triggers, const std::string& scopes, bool panels, std::string& error) {
        return ParseAddonManifest(R"({"id":"a","name":"A","version":"1.0.0","author":"A","api":1,"entry":"a.exe",)"
                                  R"("games":["*"],"triggers":[)" + triggers + R"(],"scopes":[)" + scopes + "]" +
                                  (panels ? R"(,"panels":[{"id":"p","title":"P"}])" : "") + "}", error);
    };
    std::string error;
    const auto  m = parse(R"("game","desktop")", R"("panels")", true, error);
    INFO(error);
    REQUIRE(m);
    CHECK(HasTrigger(m->triggers, AddonTrigger::kDesktop));
    for (const auto& no : {parse(R"("desktop")", R"("panels")", true, error), parse(R"("game","desktop")", R"("panels")", false, error),
                           parse(R"("game","desktop")", R"("panels","performance")", true, error)}) {
        CHECK_FALSE(no);
        CHECK_FALSE(error.empty());
    }
}

TEST_CASE("addons host: a panel that is always up has one run, on the desktop and with every game") {
    const ContainerCleanup cleanup{"stub-desktop"};
    const char* const      manifest =
        R"("triggers":["game","desktop"],"games":["ombra-test-game.exe"],"scopes":["panels"],"panels":[{"id":"stats","title":"Stats"}])";
    const InstalledAddon  addon = InstallStub("stub-desktop", "panels\n", false, manifest);
    std::mutex            screen_mutex;
    PanelScreen           screen = PanelsShown::kNoGame;
    std::atomic<int>      looks{0};
    HostRig               rig;
    const auto            show = [&](PanelsShown game, const char* game_device, std::vector<std::string> covered) {
        std::lock_guard<std::mutex> lock(screen_mutex);
        screen.game        = game;
        screen.game_device = game_device;
        screen.covered     = std::move(covered);
        screen.displays    = {ActiveDisplay{"#A#1", "", "one", false, {0, 0, 1920, 1080}}};
    };
    show(PanelsShown::kNoGame, "", {});
    rig.host.SetPanelLook([&](uint32_t) {
        ++looks;
        std::lock_guard<std::mutex> lock(screen_mutex);
        return screen;
    }, 20);
    const auto says = [&](const std::string& text) {
        for (int i = 0; i < 1000; ++i, Sleep(10)) {
            const auto up = rig.host.Panels();
            if (up.size() == 1 && up[0].panel.Find("layout")->Find("text")->str == text) return true;
        }
        return false;
    };
    const auto arrange = [&](const std::string& how) {
        rig.host.SetHudLayout(ParseHudLayout(
            ParseJson(R"([{"game":"","panels":[{"addon":"stub-desktop","id":"stats")" + how + "}]}]")));
    };
    std::string error;
    rig.host.Scan();
    REQUIRE(ApproveAddon(addon, error));
    arrange("");
    Sleep(100);
    CHECK(rig.host.Running() == 0);
    CHECK(looks == 0);
    arrange(R"(,"always":true)");
    REQUIRE(says("desktop seen"));
    const uint64_t run = rig.host.Panels()[0].run_id;
    CHECK_FALSE(rig.host.Busy("stub-desktop"));  // it makes way for an update
    show(PanelsShown::kNoGame, "", {"one"});
    REQUIRE(says("desktop unseen"));
    show(PanelsShown::kNoGame, "", {});
    REQUIRE(says("desktop seen"));
    {
        // Its game: the same run goes on, and on after it.
        FakeGame game;
        show(PanelsShown::kShown, "one", {});
        rig.host.SetGame(game.exe, "Test Game", game.pi.dwProcessId);
        Sleep(200);
        REQUIRE(says("desktop seen"));
        CHECK(rig.host.Running() == 1);
        // Hidden in this game alone.
        rig.host.SetHudLayout(ParseHudLayout(ParseJson(
            R"([{"game":"","panels":[{"addon":"stub-desktop","id":"stats","always":true}]},)"
            R"({"game":"ombra-test-game.exe","panels":[{"addon":"stub-desktop","id":"stats","hidden":true}]}])")));
        REQUIRE(says("desktop unseen"));
        game.Quit();
        show(PanelsShown::kNoGame, "", {});
        REQUIRE(says("desktop seen"));
    }
    {
        // A game it isn't for hides it, and one that ends lets it back though no add-on is for it.
        FakeGame other(L"Ombra-Next-Game.exe");
        show(PanelsShown::kShown, "one", {});
        rig.host.SetGame(other.exe, "Next", other.pi.dwProcessId);
        REQUIRE(says("desktop unseen"));
        other.Quit();
        show(PanelsShown::kNoGame, "", {});
        REQUIRE(says("desktop seen"));
    }
    CHECK(rig.host.Panels()[0].run_id == run);
    CHECK(rig.ends.empty());
    // Only in games again: it ends, and a game starts a run of its own.
    arrange("");
    REQUIRE(rig.End(0));
    CHECK(rig.ends[0].cancelled);
    REQUIRE(RunningSoon(rig.host, 0));
    {
        FakeGame game;
        show(PanelsShown::kShown, "one", {});
        rig.host.SetGame(game.exe, "Test Game", game.pi.dwProcessId);
        REQUIRE(says("seen"));
        // Set to always be up meanwhile: the game's run ends and the other takes over.
        arrange(R"(,"always":true)");
        REQUIRE(says("desktop seen"));
        CHECK(rig.host.Running() == 1);
        rig.host.SetPanelsOn(false);
        REQUIRE(RunningSoon(rig.host, 0));
        rig.host.SetPanelsOn(true);
        REQUIRE(says("desktop seen"));
    }
    show(PanelsShown::kNoGame, "", {});
    REQUIRE(says("desktop seen"));
    // Removed while it runs.
    CHECK_MESSAGE(rig.host.Uninstall("stub-desktop", error), error);
    CHECK(rig.host.Running() == 0);
    CHECK(rig.host.Panels().empty());
    Sleep(50);  // a look under way ends
    const int after = looks;
    Sleep(100);
    CHECK(looks == after);
}

TEST_CASE("addons host: past the places for desktop runs, an add-on still runs with its game") {
    std::vector<std::unique_ptr<ContainerCleanup>> cleanups;
    std::vector<InstalledAddon>                    addons;
    std::string                                    panels, error;
    for (size_t i = 0; i <= kMaxRunningAddons; ++i) {
        const std::string id = "stub-desktop-" + std::to_string(i);
        cleanups.push_back(std::make_unique<ContainerCleanup>(id.c_str()));
        addons.push_back(InstallStub(
            id, "panels\n", false,
            R"("triggers":["game","desktop"],"games":["*"],"scopes":["panels"],"panels":[{"id":"stats","title":"Stats"}])"));
        panels += (i ? "," : "") + std::string(R"({"addon":")") + id + R"(","id":"stats","always":true})";
    }
    HostRig rig;
    rig.host.SetPanelLook([](uint32_t) { return PanelScreen(PanelsShown::kNoGame); }, 20);
    rig.host.Scan();
    for (const InstalledAddon& a : addons) REQUIRE_MESSAGE(ApproveAddon(a, error), error);
    rig.host.SetHudLayout(ParseHudLayout(ParseJson(R"([{"game":"","panels":[)" + panels + "]}]")));
    const AddonPanelList listed = rig.host.ListPanels();
    // Other cases' add-ons may still be installed.
    const auto own = [](const std::string& id) { return id.starts_with("stub-desktop-"); };
    CHECK(std::count_if(listed.panels.begin(), listed.panels.end(), [&](const auto& p) { return own(p.addon) && p.desktop; }) == kMaxRunningAddons + 1);
    for (const AddonListing& a : rig.host.List()) CHECK(a.always == own(a.manifest.id));
    REQUIRE(RunningSoon(rig.host, kMaxRunningAddons));
    FakeGame game;
    rig.host.SetGame(game.exe, "Test Game", game.pi.dwProcessId);
    REQUIRE(RunningSoon(rig.host, kMaxRunningAddons + 1));
    game.Quit();
    CHECK(RunningSoon(rig.host, kMaxRunningAddons));
}

TEST_CASE("addons host: a desktop run that ends by itself stays ended until its panel is put back, and crashes turn it off") {
    const ContainerCleanup cleanup{"stub-desktop-end"};
    const char* const      manifest =
        R"("triggers":["game","desktop"],"games":["*"],"scopes":["panels"],"panels":[{"id":"stats","title":"Stats"}])";
    const auto layout = [](bool always) {
        return ParseHudLayout(ParseJson(std::string(R"([{"game":"","panels":[{"addon":"stub-desktop-end","id":"stats","always":)") +
                                        (always ? "true" : "false") + "}]}]"));
    };
    std::string error;
    SUBCASE("ends") {
        const InstalledAddon addon = InstallStub("stub-desktop-end", "ok\n", false, manifest);
        HostRig              rig;
        rig.host.Scan();
        REQUIRE(ApproveAddon(addon, error));
        rig.host.SetHudLayout(layout(true));
        REQUIRE(rig.End(0));
        CHECK(rig.ends[0].game);
        Sleep(200);
        CHECK(rig.ends.size() == 1);
        rig.host.SetHudLayout(layout(false));
        rig.host.SetHudLayout(layout(true));
        CHECK(rig.End(1));
    }
    SUBCASE("crashes") {
        const InstalledAddon addon = InstallStub("stub-desktop-end", "game-crash\n", false, manifest);
        HostRig              rig;
        rig.host.Scan();
        REQUIRE(ApproveAddon(addon, error));
        rig.host.SetHudLayout(layout(true));
        const std::optional<AddonRunEnd> end = rig.End(0);
        REQUIRE(end);
        CHECK(end->crashed);
        CHECK(end->disabled);
        Sleep(200);
        CHECK(rig.host.Running() == 0);
    }
}

TEST_CASE("addon manifest: the panels it lists, with a sample of each") {
    const auto parse = [](const std::string& scope, const std::string& more, std::string& error) {
        return ParseAddonManifest(R"({"id":"a","name":"A","version":"1.0.0","author":"A","api":1,"entry":"a.exe",)"
                                  R"("triggers":["game"],"games":["a.exe"],"scopes":[")" + scope + R"("],)" + more + "}", error);
    };
    std::string error;
    auto        m = parse("panels",
                          R"("panels":[{"id":"stats","title":"Performance","sample":{"background":"#102030","layout":{"text":"143"}}},)"
                          R"({"id":"timer","title":"Round timer"}],)"
                          R"("l10n":{"pt":{"panels":{"stats":{"title":"Desempenho"},"gone":{"title":"X"}}}})", error);
    INFO(error);
    REQUIRE(m);
    REQUIRE(m->panels.size() == 2);
    CHECK(m->panels[0].id == "stats");
    CHECK(m->panels[0].title == "Performance");
    const auto layout = ParsePanelLayout(m->panels[0].sample, error);
    REQUIRE(layout);
    CHECK(layout->id == "stats");
    CHECK(layout->root.text == "143");
    CHECK(layout->background);
    CHECK((m->panels[1].sample.type == JsonValue::Type::Null));
    CHECK(m->warnings.size() == 1);  // "gone"
    const AddonManifest pt = LocalizedAddonManifest(*m, "pt-BR");
    CHECK(pt.panels[0].title == "Desempenho");
    CHECK(pt.panels[1].title == "Round timer");

    // A whole request pasted in is the sample of the panel it is under.
    m = parse("panels", R"("panels":[{"id":"stats","title":"P","sample":{"type":"panel","id":5,"panel":"x","layout":{"text":"a"}}}])", error);
    REQUIRE(m);
    CHECK(m->panels[0].sample.Find("panel")->str == "stats");
    CHECK_FALSE(m->panels[0].sample.Find("type"));
    CHECK_FALSE(m->panels[0].sample.Find("id"));
    CHECK(m->warnings.empty());
    for (const char* text : {R"([{"id":"stats"}])", R"({"stats":"Desempenho"})"}) {
        INFO(text);
        m = parse("panels", std::string(R"("panels":[{"id":"stats","title":"P"}],"l10n":{"pt":{"panels":)") + text + "}}", error);
        REQUIRE(m);
        REQUIRE(m->warnings.size() == 1);
        CHECK(m->warnings[0].find("object") != std::string::npos);
    }

    // A sample it can't draw is left out, and said; the panel stays.
    for (const char* sample : {"1", "{}", R"({"layout":{"text":1}})", R"({"layout":{"text":"a"},"colour":"#fff"})"}) {
        INFO(sample);
        m = parse("panels", std::string(R"("panels":[{"id":"stats","title":"P","sample":)") + sample + "}]", error);
        REQUIRE(m);
        REQUIRE(m->panels.size() == 1);
        CHECK((m->panels[0].sample.type == JsonValue::Type::Null));
        REQUIRE(m->warnings.size() == 1);
        CHECK(m->warnings[0].find("stats") != std::string::npos);
    }
    for (const char* wrong : {"{}", "[1]", R"([{"id":"stats"}])", R"([{"id":"Stats","title":"P"}])",
                              R"([{"id":"a","title":"P"},{"id":"a","title":"Q"}])"}) {
        INFO(wrong);
        CHECK_FALSE(parse("panels", std::string(R"("panels":)") + wrong, error));
        CHECK(error.find("panel") != std::string::npos);
    }
    CHECK_FALSE(parse("clips", R"("panels":[{"id":"a","title":"P"}])", error));
    CHECK(error == "\"panels\" needs the \"panels\" scope");
}

TEST_CASE("addons host: the panels to arrange are listed with what they hold, or their samples") {
    const ContainerCleanup cleanup{"stub-list-panels"};
    const InstalledAddon   addon = InstallStub(
        "stub-list-panels", "panels\n", false,
        R"("triggers":["game"],"games":["ombra-test-game.exe"],"scopes":["panels"],)"
        R"("panels":[{"id":"stats","title":"Performance","sample":{"layout":{"text":"143"}}},{"id":"alone","title":"Alone"}],)"
        R"("l10n":{"pt":{"panels":{"stats":{"title":"Desempenho"}}}})");
    const InstalledAddon other = InstallStub(
        "stub-list-other", "panels\n", false,
        R"("triggers":["game"],"games":["ombra-next-game.exe"],"scopes":["panels"],"panels":[{"id":"x","title":"X"}])");
    HostRig rig;
    rig.host.SetLanguage([] { return std::string("pt-BR"); });
    rig.host.SetPanelLook([](uint32_t) { return PanelsShown::kShown; }, 20);
    rig.host.Scan();
    CHECK(rig.host.ListPanels().panels.empty());  // neither is allowed yet
    std::string error;
    REQUIRE(ApproveAddon(addon, error));
    REQUIRE(ApproveAddon(other, error));
    const auto names = [](const AddonPanelList& l) {
        std::vector<std::string> out;
        for (const auto& p : l.panels) out.push_back(p.addon + ":" + p.id + (p.up ? ":up" : ""));
        return out;
    };
    using Names = std::vector<std::string>;

    AddonPanelList list = rig.host.ListPanels();
    CHECK(list.game.empty());
    REQUIRE(names(list) == Names{"stub-list-other:x", "stub-list-panels:alone", "stub-list-panels:stats"});
    CHECK((list.panels[1].panel.type == JsonValue::Type::Null));
    CHECK(list.panels[2].title == "Desempenho");
    CHECK(list.panels[2].name == "Stub");
    CHECK(list.panels[2].dir == addon.dir);
    CHECK(list.panels[2].panel.Find("layout")->Find("text")->str == "143");
    CHECK(rig.host.Running() == 0);

    // One only the user's layout names, of an add-on that can run.
    rig.host.SetHudLayout(ParseHudLayout(ParseJson(
        R"([{"game":"","panels":[{"addon":"stub-list-panels","id":"old","hidden":true},{"addon":"gone","id":"x"}]}])")));
    list = rig.host.ListPanels();
    REQUIRE(names(list) == Names{"stub-list-other:x", "stub-list-panels:alone", "stub-list-panels:old", "stub-list-panels:stats"});
    CHECK(list.panels[2].title.empty());
    rig.host.SetHudLayout({});

    {
        FakeGame game;
        rig.host.SetGame(game.exe, "Test Game", game.pi.dwProcessId);
        const auto text = [&] {
            list = rig.host.ListPanels();
            for (const auto& p : list.panels)
                if (p.id == "stats" && p.up) return p.panel.Find("layout")->Find("text")->str;
            return std::string();
        };
        for (int i = 0; i < 1000 && text() != "seen"; ++i) Sleep(10);
        CHECK(text() == "seen");
        CHECK(list.game == "Ombra-Test-Game.exe");
        CHECK(list.game_name == "Test Game");
        CHECK(names(list) == Names{"stub-list-panels:alone", "stub-list-panels:stats:up"});
        CHECK(list.panels[1].title == "Desempenho");
        // Of the layouts, this game's counts and another's doesn't.
        rig.host.SetHudLayout(ParseHudLayout(ParseJson(
            R"([{"game":"OMBRA-test-game.exe","panels":[{"addon":"stub-list-panels","id":"here"}]},)"
            R"({"game":"ombra-next-game.exe","panels":[{"addon":"stub-list-panels","id":"there"}]}])")));
        CHECK(names(rig.host.ListPanels()) ==
              Names{"stub-list-panels:alone", "stub-list-panels:here", "stub-list-panels:stats:up"});
        rig.host.SetHudLayout({});
        // Turned off, it goes from the list.
        REQUIRE(rig.host.SetEnabled("stub-list-panels", false, error));
        REQUIRE(RunningSoon(rig.host, 0));
        CHECK(names(rig.host.ListPanels()).empty());
        REQUIRE(rig.host.SetEnabled("stub-list-panels", true, error));
    }

    // A game no add-on starts with isn't waited on, but its end is seen.
    FakeGame unknown(L"ombra-unknown-game.exe");
    rig.host.SetGame(unknown.exe, "Unknown", unknown.pi.dwProcessId);
    list = rig.host.ListPanels();
    CHECK(list.game == "ombra-unknown-game.exe");
    CHECK(list.panels.empty());
    unknown.Quit();
    list = rig.host.ListPanels();
    CHECK(list.game.empty());
    CHECK(list.panels.size() == 3);
}

TEST_CASE("addon manifest: only shows panels") {
    AddonManifest m;
    const auto    with = [&](std::initializer_list<AddonScope> scopes) {
        m.scopes = 0;
        for (AddonScope s : scopes) m.scopes |= static_cast<AddonScopes>(s);
        return AddonOnlyShowsPanels(m);
    };
    CHECK(with({AddonScope::kPanels}));
    CHECK(with({AddonScope::kPanels, AddonScope::kPerformance, AddonScope::kObserve, AddonScope::kCs2Data}));
    CHECK_FALSE(with({AddonScope::kPerformance}));
    for (AddonScope other : {AddonScope::kClips, AddonScope::kRecording, AddonScope::kControl, AddonScope::kInternet, AddonScope::kWindow, AddonScope::kMedia})
        CHECK_FALSE(with({AddonScope::kPanels, other}));
    m.access = AddonAccess::kFull;
    CHECK_FALSE(with({AddonScope::kPanels}));
}

TEST_CASE("addons host: with all panels off an add-on that only has them doesn't run, and others hear theirs aren't shown") {
    const ContainerCleanup cleanup{"stub-only-panels"}, cleanup2{"stub-more-panels"};
    const InstalledAddon   only = InstallStub("stub-only-panels", "panels\n", false,
                                              R"("triggers":["game"],"games":["ombra-test-game.exe"],"scopes":["panels"])");
    const InstalledAddon   more = InstallStub("stub-more-panels", "panels\n", false,
                                              R"("triggers":["game"],"games":["ombra-test-game.exe"],"scopes":["panels","clips"])");
    std::atomic<int> looks{0};
    HostRig          rig;
    rig.host.SetPanelLook([&](uint32_t) { ++looks; return PanelsShown::kShown; }, 20);
    CHECK_FALSE(rig.host.HasPanels());
    std::string error;
    rig.host.SetPanelsOn(false);
    rig.host.Scan();
    CHECK(rig.host.HasPanels());
    REQUIRE(ApproveAddon(only, error));
    REQUIRE(ApproveAddon(more, error));
    // The panels up, as "add-on:text", waited for.
    const auto wait_up = [&](std::vector<std::string> want) {
        std::vector<std::string> up;
        for (int i = 0; i < 1000; ++i, Sleep(10)) {
            up.clear();
            for (const auto& p : rig.host.Panels()) up.push_back(p.addon + ":" + p.panel.Find("layout")->Find("text")->str);
            std::sort(up.begin(), up.end());
            if (up == want) return true;
        }
        return false;
    };
    FakeGame game;
    rig.host.SetGame(game.exe, "Test Game", game.pi.dwProcessId);
    REQUIRE(wait_up({"stub-more-panels:unseen"}));
    Sleep(200);
    CHECK(rig.host.Running() == 1);
    CHECK(looks == 0);

    rig.host.SetPanelsOn(true);
    REQUIRE(wait_up({"stub-more-panels:seen", "stub-only-panels:seen"}));
    CHECK(looks > 0);

    rig.host.SetPanelsOn(false);
    REQUIRE(wait_up({"stub-more-panels:unseen"}));
    const std::optional<AddonRunEnd> end = rig.End(0);
    REQUIRE(end);
    CHECK(end->exit_code == 0);
    CHECK(end->cancelled);  // no toast about it
    Sleep(50);  // a look under way ends
    const int after = looks;
    Sleep(100);
    CHECK(looks == after);

    rig.host.SetPanelsOn(true);  // the same game: it starts again
    REQUIRE(wait_up({"stub-more-panels:seen", "stub-only-panels:seen"}));
    // Off and on before it has ended.
    rig.host.SetPanelsOn(false);
    rig.host.SetPanelsOn(true);
    REQUIRE(wait_up({"stub-more-panels:seen", "stub-only-panels:seen"}));
}

TEST_CASE("addons host: an add-on that quit when its panels were switched off starts again in the same game") {
    const ContainerCleanup cleanup{"stub-quit-panels"};
    const InstalledAddon   addon = InstallStub("stub-quit-panels", "panels-quit\n", false,
                                               R"("triggers":["game"],"games":["ombra-test-game.exe"],"scopes":["panels","clips"])");
    HostRig rig;
    rig.host.SetPanelLook([](uint32_t) { return PanelsShown::kShown; }, 20);
    rig.host.Scan();
    std::string error;
    REQUIRE(ApproveAddon(addon, error));
    const auto wait_seen = [&] {
        for (int i = 0; i < 1000; ++i, Sleep(10))
            for (const auto& p : rig.host.Panels())
                if (p.panel.Find("layout")->Find("text")->str == "seen") return true;
        return false;
    };
    FakeGame game;
    rig.host.SetGame(game.exe, "Test Game", game.pi.dwProcessId);
    REQUIRE(wait_seen());
    rig.host.SetPanelsOn(false);
    const std::optional<AddonRunEnd> end = rig.End(0);
    REQUIRE(end);
    CHECK_FALSE(end->cancelled);
    CHECK(end->exit_code == 0);
    rig.host.SetPanelsOn(true);
    CHECK(wait_seen());
    // On again before its end is seen.
    rig.host.SetPanelsOn(false);
    rig.host.SetPanelsOn(true);
    REQUIRE(rig.End(1));
    REQUIRE(wait_seen());
    // Over its only panel being hidden just the same, whatever else is arranged meanwhile.
    const HudLayout hidden =
        ParseHudLayout(ParseJson(R"([{"game":"","panels":[{"addon":"stub-quit-panels","id":"stats","hidden":true}]}])"));
    REQUIRE(hidden.size() == 1);
    rig.host.SetHudLayout(hidden);
    REQUIRE(rig.End(2));
    Sleep(100);  // its end is dealt with
    HudLayout other = hidden;
    other[0].panels.push_back({"another-addon", "x", "top_left"});
    rig.host.SetHudLayout(other);  // still hidden: it stays away
    Sleep(500);
    CHECK(rig.host.Running() == 0);
    rig.host.SetHudLayout({});
    CHECK(wait_seen());
}

TEST_CASE("addons host: a pressed button is told to its add-on, one it has and can be pressed") {
    const ContainerCleanup cleanup{"stub-buttons"};
    const InstalledAddon   addon = InstallStub("stub-buttons", "panel-buttons\n", false,
                                               R"("triggers":["game"],"games":["ombra-test-game.exe"],"scopes":["panels"])");
    HostRig     rig;
    std::string error;
    rig.host.Scan();
    REQUIRE(ApproveAddon(addon, error));
    FakeGame game;
    rig.host.SetGame(game.exe, "Test Game", game.pi.dwProcessId);
    const auto shows = [&](const std::string& text) {
        for (int i = 0; i < 1000; ++i, Sleep(10)) {
            const auto up = rig.host.Panels();
            if (up.size() == 1 && up[0].panel.Find("layout")->Find("row")->arr[0].Find("text")->str == text) return true;
        }
        return false;
    };
    REQUIRE(shows(""));
    CHECK_FALSE(rig.host.PressPanelButton("stub-buttons", "player", "last"));
    CHECK_FALSE(rig.host.PressPanelButton("stub-buttons", "player", "stop"));
    CHECK_FALSE(rig.host.PressPanelButton("stub-buttons", "stats", "next"));
    CHECK_FALSE(rig.host.PressPanelButton("other", "player", "next"));
    CHECK(rig.host.PressPanelButton("stub-buttons", "player", "next"));
    CHECK(rig.host.PressPanelButton("stub-buttons", "player", "next"));
    CHECK(rig.host.PressPanelButton("stub-buttons", "player", "previous"));
    CHECK(shows("player:next player:next player:previous "));
    game.Quit();
    REQUIRE(rig.End(0));
    CHECK_FALSE(rig.host.PressPanelButton("stub-buttons", "player", "next"));
}

TEST_CASE("addons host: a panel shows a picture its run handed over, which goes with the run") {
    const ContainerCleanup cleanup{"stub-picture"};
    const InstalledAddon   addon = InstallStub("stub-picture", "panel-picture\n", false,
                                               R"("triggers":["game"],"games":["ombra-test-game.exe"],"scopes":["panels"])");
    HostRig     rig;
    std::string error;
    rig.host.Scan();
    REQUIRE(ApproveAddon(addon, error));
    FakeGame game;
    rig.host.SetGame(game.exe, "Test Game", game.pi.dwProcessId);
    std::string name;
    for (int i = 0; i < 1000 && name.empty(); ++i, Sleep(10))
        if (const auto up = rig.host.Panels(); up.size() == 1) name = up[0].panel.Find("layout")->Find("picture")->str;
    REQUIRE(!name.empty());
    const std::wstring file = PanelPicturePath(addon.dir, name);
    CHECK(file.starts_with(AddonPicturesDir()));
    CHECK(GetFileAttributesW(file.c_str()) != INVALID_FILE_ATTRIBUTES);
    game.Quit();
    REQUIRE(rig.End(0));
    CHECK(GetFileAttributesW(file.c_str()) == INVALID_FILE_ATTRIBUTES);
}

TEST_CASE("addons host: only a game's run with the scope shows panels") {
    const ContainerCleanup cleanup{"stub-clip-panels"}, cleanup2{"stub-no-panels"};
    const InstalledAddon   on_clip = InstallStub(
        "stub-clip-panels", "panels-refused\n", false,
        R"("triggers":["clip_action"],"clip_actions":[{"id":"blur","title":"Blur"}],"scopes":["panels"])");
    const InstalledAddon no_scope = InstallStub("stub-no-panels", "panels-refused\n", false, kGameTriggers);
    HostRig              rig;
    std::string          error;
    rig.host.Scan();
    REQUIRE(ApproveAddon(on_clip, error));
    REQUIRE(ApproveAddon(no_scope, error));
    REQUIRE_MESSAGE(rig.host.RunClipAction("stub-clip-panels", "blur", AClip(L"panels-clip.mp4"), error), error);
    const std::optional<AddonRunEnd> first = rig.End(0);
    REQUIRE(first);
    CHECK(first->exit_code == 0);
    FakeGame game;
    rig.host.SetGame(game.exe, "Test Game", game.pi.dwProcessId);
    const std::optional<AddonRunEnd> second = rig.End(1);
    REQUIRE(second);
    CHECK(second->exit_code == 0);
    CHECK(rig.host.Panels().empty());
}

TEST_CASE("addons host: a game add-on that ignores its game's end is ended") {
    const ContainerCleanup cleanup{"stub-deaf"};
    const InstalledAddon   addon = InstallStub("stub-deaf", "game-deaf\n", false, kGameTriggers);
    HostRig     rig;
    std::string error;
    rig.host.Scan();
    REQUIRE(ApproveAddon(addon, error));
    FakeGame game;
    rig.host.SetGame(game.exe, "Test Game", game.pi.dwProcessId);
    REQUIRE(RunningSoon(rig.host, 1));
    game.Quit();
    const ULONGLONG                  quit = GetTickCount64();
    const std::optional<AddonRunEnd> end  = rig.End(0);
    REQUIRE(end);
    CHECK(end->cancelled);
    CHECK(end->exit_code == kAddonCancelledExit);
    CHECK(GetTickCount64() - quit >= kAddonStopGraceMs - 100);
}

TEST_CASE("addons host: ending game add-ons keep their own time and leave their places to the next game's") {
    std::vector<std::unique_ptr<ContainerCleanup>> cleanups;
    std::vector<InstalledAddon>                    addons;
    for (int i = 0; i < 4; ++i) {
        const std::string id = "stub-deaf" + std::to_string(i);
        cleanups.push_back(std::make_unique<ContainerCleanup>(id));
        addons.push_back(InstallStub(id, "game-deaf\n", false, kGameTriggers));
    }
    cleanups.push_back(std::make_unique<ContainerCleanup>("stub-next"));
    addons.push_back(InstallStub("stub-next", "game-deaf\n", false, R"("triggers":["game"],"games":["ombra-next-game.exe"])"));
    HostRig     rig;
    std::string error;
    rig.host.Scan();
    for (const InstalledAddon& a : addons) REQUIRE(ApproveAddon(a, error));
    FakeGame game, next(L"ombra-next-game.exe");
    rig.host.SetGame(game.exe, "Test Game", game.pi.dwProcessId);
    REQUIRE(RunningSoon(rig.host, 4));
    const ULONGLONG asked = GetTickCount64();
    REQUIRE(rig.host.SetEnabled("stub-deaf0", false, error));
    Sleep(1500);
    rig.host.SetGame(next.exe, "Next Game", next.pi.dwProcessId);
    CHECK(RunningSoon(rig.host, 5));  // beside the four still ending
    const ULONGLONG started = GetTickCount64() - asked;
    CHECK(started < kAddonStopGraceMs);
    REQUIRE(rig.End(0));
    const ULONGLONG first = GetTickCount64() - asked;
    CHECK(first >= kAddonStopGraceMs - 100);
    CHECK(first < kAddonStopGraceMs + 1000);  // not put off by the three asked 1.5 s later
    REQUIRE(rig.End(3));
    CHECK(rig.host.Running() == 1);
}

namespace {

constexpr char kOnSave[] = R"("triggers":["clip_saved"],"scopes":["clip_read","clip_write","progress"])";

bool SavedWaitingSoon(AddonHost& host, size_t want) {
    for (int i = 0; i < 1000 && host.SavedClipsWaiting() != want; ++i) Sleep(10);
    return host.SavedClipsWaiting() == want;
}

}  // namespace

TEST_CASE("addons host: a saved clip starts every allowed add-on that asks for saved clips") {
    const ContainerCleanup a{"stub-save-a"}, b{"stub-save-b"}, c{"stub-save-c"}, d{"stub-save-d"};
    const std::wstring     clip = AClip(L"addons-saved.mp4");
    const std::string      told = "saved\n" + NarrowUtf8(clip) + "\n";
    const InstalledAddon   first = InstallStub("stub-save-a", told, false, kOnSave);
    const InstalledAddon   second = InstallStub("stub-save-b", told, false, kOnSave);
    InstallStub("stub-save-c", told, false, kOnSave);  // never allowed
    const InstalledAddon   action = InstallStub("stub-save-d", "exit\n", false, kClipTools);
    HostRig rig;
    SUBCASE("in the clips folder") {}
    SUBCASE("in another folder, as when the clips folder can't be written") { rig.root = TestOutputPath(L"elsewhere"); }
    std::string error;
    rig.host.Scan();
    REQUIRE(ApproveAddon(first, error));
    REQUIRE(ApproveAddon(second, error));
    REQUIRE(ApproveAddon(action, error));
    rig.host.ClipSaved({clip});
    REQUIRE(rig.End(1));
    REQUIRE(RunningSoon(rig.host, 0));
    CHECK(rig.host.SavedClipsWaiting() == 0);
    std::lock_guard<std::mutex> lock(rig.mutex);
    REQUIRE(rig.ends.size() == 2);
    CHECK(rig.ended_ids[0] != rig.ended_ids[1]);
    for (size_t i = 0; i < 2; ++i) {
        CHECK((rig.ended_ids[i] == "stub-save-a" || rig.ended_ids[i] == "stub-save-b"));
        CHECK(rig.ends[i].on_save);
        CHECK(rig.ends[i].exit_code == 0);
    }
}

TEST_CASE("addons host: saved clips run one at a time, in order, and past the limit are left out") {
    const ContainerCleanup cleanup{"stub-save-many"};
    HostRig     rig;
    std::string error;
    SUBCASE("each clip has its run") {
        const InstalledAddon addon = InstallStub("stub-save-many", "write\nCopy\n", false, kOnSave);
        std::vector<std::wstring> clips;
        for (int i = 0; i < 3; ++i) clips.push_back(AClip(L"addons-many-" + std::to_wstring(i) + L".mp4"));
        rig.host.Scan();
        REQUIRE(ApproveAddon(addon, error));
        rig.host.ClipSaved(clips);
        for (size_t i = 0; i < clips.size(); ++i) {
            const std::optional<AddonRunEnd> end = rig.End(i);
            REQUIRE(end);
            CHECK(end->exit_code == 0);
            CHECK(end->written.find(fs::path(clips[i]).stem().wstring()) != std::wstring::npos);
        }
        Sleep(200);  // what the runs wrote starts nothing
        CHECK(rig.host.Running() == 0);
        CHECK(rig.host.SavedClipsWaiting() == 0);
    }
    SUBCASE("a burst") {
        const InstalledAddon addon = InstallStub("stub-save-many", "wait\n", false, kOnSave);
        const std::wstring   clip  = AClip(L"addons-burst.mp4");
        rig.host.Scan();
        REQUIRE(ApproveAddon(addon, error));
        rig.host.ClipSaved({clip});
        REQUIRE(RunningSoon(rig.host, 1));
        REQUIRE(SavedWaitingSoon(rig.host, 0));
        rig.host.ClipSaved(std::vector<std::wstring>(kAddonSavedClipsMax + 5, clip));
        CHECK(SavedWaitingSoon(rig.host, kAddonSavedClipsMax));
        CHECK(rig.host.Running() == 1);

        // Turned off, the clips that wait go with it.
        REQUIRE_MESSAGE(rig.host.SetEnabled("stub-save-many", false, error), error);
        rig.host.Cancel("stub-save-many");
        REQUIRE(rig.End(0));
        CHECK(SavedWaitingSoon(rig.host, 0));
        CHECK(RunningSoon(rig.host, 0));
        rig.host.ClipSaved({clip});
        Sleep(200);
        CHECK(rig.host.Running() == 0);
        CHECK(rig.host.SavedClipsWaiting() == 0);
    }
    SUBCASE("cancelled, the clips that wait go with the run") {
        const InstalledAddon addon = InstallStub("stub-save-many", "wait\n", false, kOnSave);
        const std::wstring   clip  = AClip(L"addons-cancel.mp4");
        rig.host.Scan();
        REQUIRE(ApproveAddon(addon, error));
        rig.host.ClipSaved({clip, clip, clip});
        REQUIRE(RunningSoon(rig.host, 1));
        REQUIRE(SavedWaitingSoon(rig.host, 2));
        const std::vector<AddonRunInfo> runs = rig.host.Runs();
        REQUIRE(runs.size() == 1);
        CHECK(runs[0].waiting == 2);
        CHECK(rig.host.Cancel("stub-save-many"));
        CHECK(rig.host.SavedClipsWaiting() == 0);
        REQUIRE(rig.End(0));
        Sleep(200);
        CHECK(rig.host.Running() == 0);
        rig.host.ClipSaved({clip});  // still on: the next save starts it
        CHECK(RunningSoon(rig.host, 1));
        rig.host.Cancel("stub-save-many");
        CHECK(rig.End(1));
    }
    SUBCASE("cancelled keeping the clips that wait, the next one runs") {
        const InstalledAddon addon = InstallStub("stub-save-many", "wait\n", false, kOnSave);
        const std::wstring   clip  = AClip(L"addons-cancel-keep.mp4");
        const std::wstring   next  = AClip(L"addons-cancel-next.mp4");
        rig.host.Scan();
        REQUIRE(ApproveAddon(addon, error));
        rig.host.ClipSaved({clip, next});
        REQUIRE(RunningSoon(rig.host, 1));
        REQUIRE(SavedWaitingSoon(rig.host, 1));
        const std::vector<AddonRunInfo> runs = rig.host.Runs();
        REQUIRE(runs.size() == 1);
        CHECK(rig.host.Cancel("stub-save-many", runs[0].clip));
        REQUIRE(rig.End(0));
        CHECK(SavedWaitingSoon(rig.host, 0));
        REQUIRE(RunningSoon(rig.host, 1));
        CHECK_FALSE(rig.host.Cancel("stub-save-many", runs[0].clip));  // it's on the next clip now: left alone
        CHECK(rig.host.Running() == 1);
        rig.host.Cancel("stub-save-many");
        CHECK(rig.End(1));
    }
    SUBCASE("cancelled in a clip action, the saved clips behind it go too") {
        const InstalledAddon addon = InstallStub(
            "stub-save-many", "wait\n", false,
            R"("clip_actions":[{"id":"blur","title":"Blur"}],"triggers":["clip_action","clip_saved"],"scopes":["clip_read","clip_write","progress"])");
        const std::wstring clip = AClip(L"addons-cancel-action.mp4");
        rig.host.Scan();
        REQUIRE(ApproveAddon(addon, error));
        REQUIRE_MESSAGE(rig.host.RunClipAction("stub-save-many", "blur", clip, error), error);
        rig.host.ClipSaved({clip});
        // Not SavedWaitingSoon: it also counts a clip not yet matched to the add-ons that want it.
        std::vector<AddonRunInfo> runs = rig.host.Runs();
        for (int i = 0; i < 1000 && runs.size() == 1 && runs[0].waiting == 0; ++i) {
            Sleep(10);
            runs = rig.host.Runs();
        }
        REQUIRE(runs.size() == 1);
        CHECK(runs[0].waiting == 1);
        CHECK(rig.host.Cancel("stub-save-many"));
        REQUIRE(rig.End(0));
        Sleep(200);
        CHECK(rig.host.Running() == 0);
        CHECK(rig.host.SavedClipsWaiting() == 0);
    }
    SUBCASE("Ombra closes with clips waiting") {
        const InstalledAddon addon = InstallStub("stub-save-many", "wait\n", false, kOnSave);
        const std::wstring   clip  = AClip(L"addons-closing.mp4");
        rig.host.Scan();
        REQUIRE(ApproveAddon(addon, error));
        rig.host.ClipSaved({clip, clip, clip});
        REQUIRE(RunningSoon(rig.host, 1));
        REQUIRE(SavedWaitingSoon(rig.host, 2));
        rig.host.Stop();
        CHECK(rig.host.SavedClipsWaiting() == 0);
        CHECK(rig.host.Running() == 0);
    }
}

TEST_CASE("addons host: a saved clip that is being trimmed gets its run afterwards") {
    const ContainerCleanup cleanup{"stub-save-busy"};
    const std::wstring     clip  = AClip(L"addons-saved-busy.mp4");
    const InstalledAddon   addon = InstallStub("stub-save-busy", "saved\n" + NarrowUtf8(clip) + "\n", false, kOnSave);
    HostRig     rig;
    std::string error;
    rig.host.SetSavedClipRetryMs(50);
    rig.host.Scan();
    REQUIRE(ApproveAddon(addon, error));
    {
        const ClipBusyLock trim(clip);
        rig.host.ClipSaved({clip});
        Sleep(400);  // several tries
        CHECK(rig.host.Running() == 0);
        CHECK(rig.host.SavedClipsWaiting() == 1);
    }
    const std::optional<AddonRunEnd> end = rig.End(0);
    REQUIRE(end);
    CHECK(end->exit_code == 0);
}

TEST_CASE("addons host: an add-on that crashes on saved clips is turned off, and its clips dropped") {
    const ContainerCleanup cleanup{"stub-save-crash"};
    const std::wstring     clip  = AClip(L"addons-saved-crash.mp4");
    const InstalledAddon   addon = InstallStub("stub-save-crash", "crash\n", false, kOnSave);
    HostRig     rig;
    std::string error;
    rig.host.Scan();
    REQUIRE(ApproveAddon(addon, error));
    rig.host.ClipSaved(std::vector<std::wstring>(5, clip));
    const std::optional<AddonRunEnd> third = rig.End(2);
    REQUIRE(third);
    CHECK(third->crashed);
    CHECK(third->disabled);
    REQUIRE(rig.host.Failures().size() == 1);
    CHECK(rig.host.Failures()[0].reason.empty());
    CHECK(SavedWaitingSoon(rig.host, 0));
    Sleep(200);
    CHECK(rig.host.Running() == 0);
    std::lock_guard<std::mutex> lock(rig.mutex);
    CHECK(rig.ends.size() == 3);
}

TEST_CASE("addons host: a crashing game add-on starts again until it is turned off") {
    const ContainerCleanup cleanup{"stub-gcrash"};
    const InstalledAddon   addon = InstallStub("stub-gcrash", "game-crash\n", false, kGameTriggers);
    HostRig     rig;
    std::string error;
    rig.host.Scan();
    REQUIRE(ApproveAddon(addon, error));
    FakeGame game;
    rig.host.SetGame(game.exe, "Test Game", game.pi.dwProcessId);
    const std::optional<AddonRunEnd> end = rig.End(0);  // told once, at the strike that turned it off
    REQUIRE(end);
    CHECK(end->crashed);
    CHECK(end->disabled);
    Sleep(200);
    CHECK(rig.host.Running() == 0);
    std::lock_guard<std::mutex> lock(rig.mutex);
    CHECK(rig.ends.size() == 1);
}

TEST_CASE("addons host: a game add-on that couldn't be started is tried again for the same game") {
    const ContainerCleanup cleanup{"stub-held"};
    const InstalledAddon   addon = InstallStub("stub-held", "game-deaf\n", false,
        std::string(kGameTriggers) + R"(,"settings":[{"id":"key","type":"text","title":"API key","required":true}])");
    HostRig     rig;
    std::string error;
    rig.host.Scan();
    REQUIRE(ApproveAddon(addon, error));
    const JsonValue with_key = ParseJson(R"({"stub-held":{"key":"abc"}})");
    const auto      hold     = [&] {
        const HANDLE h = CreateFileW(addon.entry_path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        REQUIRE(h != INVALID_HANDLE_VALUE);
        return h;
    };
    FakeGame game;

    SUBCASE("starts once its exe is free") {
        rig.host.SetGameStartRetryMs(500);
        rig.host.SetStoredSettings(with_key);
        const HANDLE held = hold();
        rig.host.SetGame(game.exe, "Test Game", game.pi.dwProcessId);
        Sleep(200);
        CHECK(rig.host.Running() == 0);
        CloseHandle(held);
        CHECK(RunningSoon(rig.host, 1));
    }
    SUBCASE("only so many times") {
        rig.host.SetGameStartRetryMs(20);  // then 100
        rig.host.SetStoredSettings(with_key);
        const HANDLE held = hold();
        rig.host.SetGame(game.exe, "Test Game", game.pi.dwProcessId);
        Sleep(700);
        CloseHandle(held);
        Sleep(700);
        CHECK(rig.host.Running() == 0);
        REQUIRE(rig.host.SetEnabled("stub-held", false, error));
        REQUIRE(rig.host.SetEnabled("stub-held", true, error));  // the user's switch tries afresh
        CHECK(RunningSoon(rig.host, 1));
    }
    SUBCASE("not when it waits for the user") {
        rig.host.SetGameStartRetryMs(100);
        rig.host.SetGame(game.exe, "Test Game", game.pi.dwProcessId);
        Sleep(50);
        rig.host.SetStoredSettings(with_key);  // read at a next try, which nothing makes
        Sleep(700);
        CHECK(rig.host.Running() == 0);
        rig.host.SettingsSaved("stub-held", ParseJson(R"({"key":"abc"})"));
        CHECK(RunningSoon(rig.host, 1));
    }
}

namespace {

constexpr char kCs2Triggers[] = R"("triggers":["game"],"games":["ombra-test-game.exe"],"scopes":["cs2_data"])";

bool FileSoon(const std::wstring& path, bool there) {
    for (int i = 0; i < 500 && fs::exists(path) != there; ++i) Sleep(10);
    return fs::exists(path) == there;
}

}  // namespace

TEST_CASE("addons host: Counter-Strike 2's posts reach a confined add-on, and only CS2's") {
    const ContainerCleanup cleanup{"stub-cs2"};
    const FakeSteam        steam(L"host-posts");
    const InstalledAddon   addon = InstallStub("stub-cs2", "cs2\n", false, kCs2Triggers);
    HostRig                rig;
    std::string            error;
    REQUIRE(ApproveAddon(addon, error));
    rig.host.Scan();
    REQUIRE(FileSoon(steam.Config("stub-cs2"), true));
    const std::string text  = steam.ConfigText("stub-cs2");
    const uint16_t    port  = Cs2ConfigPort(text);
    const std::string token = Cs2ConfigValue(text, "token");
    FakeGame          game;
    rig.host.SetGame(game.exe, "Test Game", game.pi.dwProcessId);

    Cs2Client cs2;
    REQUIRE(cs2.Connect(port));
    REQUIRE(cs2.Send(Cs2Post(Cs2State(1, token)) + Cs2Post(Cs2State(2, token))));  // two at once
    CHECK(cs2.Answer() == 200);
    CHECK(cs2.Answer() == 200);

    Cs2Client other;  // refused, and CS2's own connection stays
    REQUIRE(other.Connect(port));
    REQUIRE(other.Send(Cs2Post(Cs2State(9, "0123456789abcdef0123456789abcdef"))));
    CHECK(other.Answer() == 403);
    CHECK(other.Closed());
    REQUIRE(other.Connect(port));
    REQUIRE(other.Send("GET / HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"));
    CHECK(other.Answer() == 400);
    REQUIRE(other.Connect(port));
    REQUIRE(other.Send("POST / HTTP/1.1\r\nContent-Length: 999999999\r\n\r\n"));
    CHECK(other.Answer() == 400);
    REQUIRE(other.Connect(port));
    REQUIRE(other.Send(std::string(40 * 1024, 'x')));  // no end of the head in sight
    CHECK(other.Closed());

    const std::string post = Cs2Post(Cs2State(3, token));  // in pieces
    REQUIRE(cs2.Send(post.substr(0, 30)));
    Sleep(50);
    REQUIRE(cs2.Send(post.substr(30, 200)));
    Sleep(50);
    REQUIRE(cs2.Send(post.substr(230)));
    CHECK(cs2.Answer() == 200);
    const std::string body = Cs2State(4, token);  // asks before it sends the body
    REQUIRE(cs2.Send("POST / HTTP/1.1\r\nExpect: 100-continue\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n"));
    CHECK(cs2.Answer() == 100);
    REQUIRE(cs2.Send(body));
    CHECK(cs2.Answer() == 200);

    game.Quit();
    const std::optional<AddonRunEnd> end = rig.End(0);
    REQUIRE(end);
    CHECK(end->exit_code == 0);  // else the stub's failed step
    CHECK(steam.ConfigText("stub-cs2") == text);  // it stays for CS2's next start

    // On again after off: a new file. Uninstalled: none.
    REQUIRE(rig.host.SetEnabled("stub-cs2", false, error));
    CHECK(FileSoon(steam.Config("stub-cs2"), false));
    REQUIRE(rig.host.SetEnabled("stub-cs2", true, error));
    CHECK(FileSoon(steam.Config("stub-cs2"), true));
    REQUIRE_MESSAGE(rig.host.Uninstall("stub-cs2", error), error);
    CHECK(FileSoon(steam.Config("stub-cs2"), false));
}

TEST_CASE("addons host: an add-on that crashed has Counter-Strike 2's port again at its next start") {
    const ContainerCleanup cleanup{"stub-cs2-crash"};
    const FakeSteam        steam(L"host-crash");
    const InstalledAddon   addon = InstallStub("stub-cs2-crash", "cs2-crash\n", false, kCs2Triggers);
    HostRig                rig;
    std::string            error;
    REQUIRE(ApproveAddon(addon, error));
    rig.host.Scan();
    FakeGame game;
    rig.host.SetGame(game.exe, "Test Game", game.pi.dwProcessId);
    const std::optional<AddonRunEnd> end = rig.End(0);  // told once, after its last start
    REQUIRE(end);
    CHECK(end->crashed);  // else it exited 11: a start that didn't get the port
    CHECK(end->disabled);
    CHECK(FileSoon(steam.Config("stub-cs2-crash"), false));  // turned off by its crashes
    REQUIRE(rig.host.Uninstall("stub-cs2-crash", error));
}

TEST_CASE("addons host: an add-on says when the running Counter-Strike 2 must restart to post to it") {
    const ContainerCleanup cleanup{"stub-cs2-restart"};
    const FakeSteam        steam(L"host-restart");
    const InstalledAddon   addon = InstallStub("stub-cs2-restart", "cs2\n", false,
                                               R"("triggers":["game"],"games":["cs2.exe"],"scopes":["cs2_data"])");
    HostRig                rig;
    std::string            error;
    rig.host.Scan();
    const auto restart = [&] {
        for (const AddonListing& a : rig.host.List())
            if (a.manifest.id == "stub-cs2-restart") return a.cs2_restart;
        FAIL("not listed");
        return false;
    };
    const auto post = [&](Cs2Client& cs2) {
        const std::string text = steam.ConfigText("stub-cs2-restart");
        REQUIRE(cs2.Connect(Cs2ConfigPort(text)));
        REQUIRE(cs2.Send(Cs2Post(Cs2State(1, Cs2ConfigValue(text, "token")))));
        CHECK(cs2.Answer() == 200);
    };
    {
        FakeGame game(L"CS2.exe");
        rig.host.SetGame(game.exe, "Counter-Strike 2", game.pi.dwProcessId);
        Sleep(300);
        CHECK_FALSE(restart());  // not allowed yet
        REQUIRE(ApproveAddon(addon, error));
        rig.host.Scan();
        CHECK(restart());  // at once, and with its file there
        REQUIRE(FileSoon(steam.Config("stub-cs2-restart"), true));
        CHECK(restart());
        REQUIRE(RunningSoon(rig.host, 1));
        {
            FakeGame other(L"other.exe");
            rig.host.SetGame(other.exe, "Other", other.pi.dwProcessId);
            CHECK(restart());  // CS2 runs on behind the other game
            other.Quit();
        }
        game.Quit();
        CHECK_FALSE(restart());  // CS2 is gone, though the test holds its process open
        REQUIRE(RunningSoon(rig.host, 0));
    }
    Sleep(300);
    FakeGame game(L"CS2.exe");
    rig.host.SetGame(game.exe, "Counter-Strike 2", game.pi.dwProcessId);
    REQUIRE(RunningSoon(rig.host, 1));
    CHECK_FALSE(restart());
    // Off and on again while CS2 is connected: its port isn't taken for another program's.
    const uint16_t port = Cs2ConfigPort(steam.ConfigText("stub-cs2-restart"));
    Cs2Client      cs2, again;
    post(cs2);
    REQUIRE(rig.host.SetEnabled("stub-cs2-restart", false, error));
    REQUIRE(RunningSoon(rig.host, 0));
    REQUIRE(FileSoon(steam.Config("stub-cs2-restart"), false));
    REQUIRE(rig.host.SetEnabled("stub-cs2-restart", true, error));
    REQUIRE(RunningSoon(rig.host, 1));
    post(again);
    CHECK(Cs2ConfigPort(steam.ConfigText("stub-cs2-restart")) == port);
    CHECK_FALSE(restart());
    game.Quit();
    REQUIRE(RunningSoon(rig.host, 0));
    REQUIRE_MESSAGE(rig.host.Uninstall("stub-cs2-restart", error), error);
}

TEST_CASE("addons host: Counter-Strike 2's data needs its scope, the user's yes and an installed CS2") {
    const ContainerCleanup cleanup{"stub-cs2-none"};
    FakeSteam              steam(L"host-none", false);
    HostRig                rig;
    std::string            error;
    FakeGame               game;
    SUBCASE("no scope") {
        steam.InstallCs2();
        const InstalledAddon addon = InstallStub("stub-cs2-none", "cs2-refused\n", false,
                                                 R"("triggers":["game"],"games":["*"],"scopes":["clips"])");
        REQUIRE(ApproveAddon(addon, error));
        rig.host.Scan();
        rig.host.SetGame(game.exe, "Test Game", game.pi.dwProcessId);
        const std::optional<AddonRunEnd> end = rig.End(0);
        REQUIRE(end);
        CHECK(end->exit_code == 0);
        CHECK_FALSE(fs::exists(steam.Config("stub-cs2-none")));
    }
    SUBCASE("not allowed yet") {
        steam.InstallCs2();
        InstallStub("stub-cs2-none", "cs2\n", false, kCs2Triggers);
        rig.host.Scan();
        Sleep(200);
        CHECK_FALSE(fs::exists(steam.Config("stub-cs2-none")));
    }
    SUBCASE("CS2 isn't installed") {
        const InstalledAddon addon = InstallStub("stub-cs2-none", "cs2-failed\n", false, kCs2Triggers);
        REQUIRE(ApproveAddon(addon, error));
        rig.host.Scan();
        rig.host.SetGame(game.exe, "Test Game", game.pi.dwProcessId);
        const std::optional<AddonRunEnd> end = rig.End(0);
        REQUIRE(end);
        CHECK(end->exit_code == 0);
    }
    game.Quit();
    Sleep(200);
    REQUIRE_MESSAGE(rig.host.Uninstall("stub-cs2-none", error), error);
}

TEST_CASE("addons sdk: Cs2Data::Open says why when Ombra's answer can't be used") {
    const ContainerCleanup cleanup{"stub-cs2-broken"};
    std::string            socket(sizeof(WSAPROTOCOL_INFOW) * 2, '0'), token = "abc", message;
    SUBCASE("socket") {
        socket  = "zz";
        message = "no socket in cs2_data's reply";
    }
    SUBCASE("token") {
        token.clear();
        message = "no token in cs2_data's reply";
    }
    SUBCASE("a socket Windows doesn't know") { message = "couldn't open Counter-Strike 2's socket (error 1"; }
    const InstalledAddon addon = InstallStub("stub-cs2-broken", "cs2-broken\n" + message + "\n", false, kCs2Triggers);
    HostRig              rig;
    std::string          error;
    rig.cs2_reply = JsonValue::MakeObject();
    rig.cs2_reply->Set("socket", JsonValue::MakeStr(socket));
    rig.cs2_reply->Set("token", JsonValue::MakeStr(token));
    REQUIRE(ApproveAddon(addon, error));
    rig.host.Scan();
    FakeGame game;
    rig.host.SetGame(game.exe, "Test Game", game.pi.dwProcessId);
    const std::optional<AddonRunEnd> end = rig.End(0);
    REQUIRE(end);
    CHECK(end->exit_code == 0);  // 11: no error code, 12: another message
    REQUIRE_MESSAGE(rig.host.Uninstall("stub-cs2-broken", error), error);
}

TEST_CASE("addons host: Counter-Strike 2 installed while Ombra runs gets its file, without a game starting") {
    const ContainerCleanup cleanup{"stub-cs2-later"};
    FakeSteam              steam(L"host-later", false);
    const InstalledAddon   addon = InstallStub("stub-cs2-later", "cs2\n", false, kCs2Triggers);
    HostRig                rig;
    std::string            error;
    REQUIRE(ApproveAddon(addon, error));
    rig.host.SetCs2RetryMs(1);
    rig.host.Scan();
    Sleep(200);
    rig.host.SetGame(L"", "", 0);  // the focus moved: it looks, and there is still no CS2
    Sleep(200);
    CHECK_FALSE(fs::exists(steam.Config("stub-cs2-later")));
    steam.InstallCs2();
    Sleep(200);
    CHECK_FALSE(fs::exists(steam.Config("stub-cs2-later")));  // nothing looks by itself
    rig.host.SetGame(L"", "", 0);
    CHECK(FileSoon(steam.Config("stub-cs2-later"), true));
    REQUIRE_MESSAGE(rig.host.Uninstall("stub-cs2-later", error), error);
    CHECK(FileSoon(steam.Config("stub-cs2-later"), false));
}

TEST_CASE("addons host: no add-on starts for a game that is already gone") {
    const ContainerCleanup cleanup{"stub-gone"};
    const InstalledAddon   addon = InstallStub("stub-gone", "game\nOmbra-Test-Game.exe\n", false, kGameTriggers);
    HostRig     rig;
    std::string error;
    rig.host.Scan();
    REQUIRE(ApproveAddon(addon, error));
    FakeGame game;
    game.Quit();
    rig.host.SetGame(game.exe, "Test Game", game.pi.dwProcessId);
    rig.host.SetGame(game.exe, "Test Game", GetCurrentProcessId());  // its id is another program's now
    Sleep(300);
    CHECK(rig.host.Running() == 0);
}

// A running add-on hears its settings and Ombra's language in the hello, and new values when they
// are saved; a required setting left empty stops the run before it starts.
TEST_CASE("addons host: settings reach the hello, and a save reaches a running add-on") {
    const ContainerCleanup cleanup{"stub-settings"};
    const std::wstring     clip  = AClip(L"addons-settings.mp4");
    const InstalledAddon   addon = InstallStub(
        "stub-settings",
        "settings\n"
        R"({"amount":0.5,"weighting":"equal","gamma":1,"tag":"","flash":false})"
        "\npt-BR\n"
        R"({"amount":1,"weighting":"pyramid","gamma":2,"tag":"","flash":false})"
        "\n",
        false, std::string(kClipTools) + kBlurSettings);
    HostRig rig;
    std::string error;
    REQUIRE(ApproveAddon(addon, error));
    rig.host.Scan();
    rig.host.SetStoredSettings(ParseJson(R"({"stub-settings":{"amount":0.5,"gone":3},"other":{"x":1}})"));
    REQUIRE_MESSAGE(rig.host.RunClipAction("stub-settings", "blur", clip, error), error);
    for (int i = 0; i < 1000; ++i) {  // its progress: it checked the hello
        const std::vector<AddonRunInfo> runs = rig.host.Runs();
        if (runs.size() == 1 && runs[0].fraction >= 0) break;
        Sleep(10);
    }
    rig.host.SettingsSaved("other", ParseJson(R"({"x":2})"));  // not its business
    rig.host.SettingsSaved("stub-settings", ParseJson(R"({"weighting":"pyramid","gamma":2})"));
    const std::optional<AddonRunEnd> end = rig.End(0);
    REQUIRE(end);
    CHECK(end->exit_code == 0);  // 5: hello settings, 6: language, 8: the event's settings

    const std::optional<AddonManifest> m = rig.host.ManifestOf("stub-settings");
    REQUIRE(m);
    CHECK(m->settings.size() == 6);
    CHECK_FALSE(rig.host.ManifestOf("not-installed"));
}

TEST_CASE("addons host: a clip action never hears unsaved settings") {
    const ContainerCleanup cleanup{"stub-tried"};
    const std::wstring     clip  = AClip(L"addons-tried.mp4");
    std::string            tools = kClipTools;
    tools.replace(tools.find(R"("scopes":[)"), 10, R"("scopes":["panels",)");
    tools.replace(tools.find(R"("clip_action")"), 13, R"("clip_action","game")");
    const InstalledAddon addon = InstallStub(
        "stub-tried",
        "settings\n"
        R"({"amount":0.5,"weighting":"equal","gamma":1,"tag":"","flash":false})"
        "\npt-BR\n"
        R"({"amount":1,"weighting":"pyramid","gamma":2,"tag":"","flash":false})"
        "\n",
        false, tools + R"(,"games":["ombra-test-game.exe"],"panels":[{"id":"p","title":"P"}],"preview_settings":true)" + kBlurSettings);
    HostRig     rig;
    std::string error;
    REQUIRE(ApproveAddon(addon, error));
    rig.host.Scan();
    rig.host.SetStoredSettings(ParseJson(R"({"stub-tried":{"amount":0.5}})"));
    // Tried already as it starts, and changed while it runs.
    rig.host.HoldPanels(7, true, ParseJson(R"({"stub-tried":{"amount":0.25}})"));
    REQUIRE_MESSAGE(rig.host.RunClipAction("stub-tried", "blur", clip, error), error);
    for (int i = 0; i < 1000; ++i) {  // its progress: it checked the hello
        const std::vector<AddonRunInfo> runs = rig.host.Runs();
        if (runs.size() == 1 && runs[0].fraction >= 0) break;
        Sleep(10);
    }
    rig.host.HoldPanels(7, true, ParseJson(R"({"stub-tried":{"amount":0.75}})"));
    rig.host.SettingsSaved("stub-tried", ParseJson(R"({"weighting":"pyramid","gamma":2})"));
    const std::optional<AddonRunEnd> end = rig.End(0);
    REQUIRE(end);
    CHECK(end->exit_code == 0);  // 5: hello settings, 8: the event's settings
}

TEST_CASE("addons host: a required setting left empty refuses the run") {
    const ContainerCleanup cleanup{"stub-required"};
    const std::wstring     clip  = AClip(L"addons-required.mp4");
    const InstalledAddon   addon = InstallStub(
        "stub-required", "exit\n", false,
        std::string(kClipTools) + R"(,"settings":[{"id":"key","type":"text","title":"API key","required":true}])");
    HostRig rig;
    std::string error;
    REQUIRE(ApproveAddon(addon, error));
    rig.host.Scan();
    CHECK_FALSE(rig.host.RunClipAction("stub-required", "blur", clip, error));
    CHECK(error == "set \"API key\" in its settings first");
    rig.host.SettingsSaved("stub-required", ParseJson(R"({"key":"abc"})"));
    CHECK_MESSAGE(rig.host.RunClipAction("stub-required", "blur", clip, error), error);
    REQUIRE(rig.End(0));
}

TEST_CASE("addons host: a changed entry, a new scope or full access needs allowing again") {
    const ContainerCleanup cleanup{"stub-changed"};
    const std::wstring     clip  = AClip();
    InstalledAddon         addon = InstallStub("stub-changed", "exit\n", false, kClipActionTriggers);
    HostRig rig;
    std::string error;
    REQUIRE(ApproveAddon(addon, error));

    SUBCASE("entry") {
        std::ofstream(fs::path(addon.entry_path), std::ios::binary | std::ios::app) << "tampered";
        rig.host.Scan();
        CHECK_FALSE(rig.host.RunClipAction("stub-changed", "blur", clip, error));
        CHECK(error == "the add-on changed since it was allowed");
    }
    SUBCASE("an entry another program holds open hasn't changed") {
        rig.host.Scan();
        const HANDLE held = CreateFileW(addon.entry_path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        REQUIRE(held != INVALID_HANDLE_VALUE);
        CHECK_FALSE(rig.host.RunClipAction("stub-changed", "blur", clip, error));
        CHECK(error == "couldn't start the add-on");
        CloseHandle(held);
        CHECK_MESSAGE(rig.host.RunClipAction("stub-changed", "blur", clip, error), error);
        REQUIRE(rig.End(0));
    }
    SUBCASE("scope") {
        RewriteManifest(addon, R"("scopes":["observe"])", R"("scopes":["observe","control"])");
        rig.host.Scan();
        CHECK_FALSE(rig.host.RunClipAction("stub-changed", "blur", clip, error));
        CHECK(error == "this add-on asks for access it wasn't allowed");
    }
    SUBCASE("access") {
        RewriteManifest(addon, R"("scopes":["observe"])", R"("scopes":["observe"],"access":"full")");
        rig.host.Scan();
        CHECK_FALSE(rig.host.RunClipAction("stub-changed", "blur", clip, error));
        CHECK(error == "this add-on asks for access it wasn't allowed");
    }
    SUBCASE("fewer scopes still run") {
        RewriteManifest(addon, R"("scopes":["observe"])", R"("scopes":[])");
        rig.host.Scan();
        CHECK_MESSAGE(rig.host.RunClipAction("stub-changed", "blur", clip, error), error);
        REQUIRE(rig.End(0));
    }
    CHECK(rig.host.Running() == 0);
}

TEST_CASE("addons host: three crashes turn an add-on off, and it stays off for a new host") {
    const ContainerCleanup cleanup{"stub-crashy"};
    const std::wstring     clip  = AClip();
    const InstalledAddon   addon = InstallStub("stub-crashy", "crash\n", false, kClipActionTriggers);
    std::string error;
    {
        HostRig rig;
        REQUIRE(ApproveAddon(addon, error));
        rig.host.Scan();
        for (size_t i = 0; i < static_cast<size_t>(kAddonStrikes); ++i) {
            CAPTURE(i);
            REQUIRE_MESSAGE(rig.host.RunClipAction("stub-crashy", "blur", clip, error), error);
            const std::optional<AddonRunEnd> end = rig.End(i);
            REQUIRE(end);
            CHECK(end->crashed);
            CHECK(end->exit_code == 0xC0000005);
            CHECK(end->disabled == (i + 1 == static_cast<size_t>(kAddonStrikes)));
        }
        CHECK_FALSE(rig.host.RunClipAction("stub-crashy", "blur", clip, error));
        CHECK(error == "this add-on was turned off after it crashed repeatedly");

        // The approvals file outlives the host (HostRig's start would clear it).
        AddonHost fresh([](HANDLE pipe, PipeCaller) { CloseHandle(pipe); return false; }, [] { return TestRoot(); });
        fresh.Scan();
        CHECK_FALSE(fresh.RunClipAction("stub-crashy", "blur", clip, error));
        CHECK(error == "this add-on was turned off after it crashed repeatedly");

        REQUIRE(ApproveAddon(addon, error));  // allowing it again turns it back on
        CHECK_MESSAGE(rig.host.RunClipAction("stub-crashy", "blur", clip, error), error);
        REQUIRE(rig.End(kAddonStrikes));
    }
}

TEST_CASE("addons host: a crash is an exception's exit, not a negative return") {
    CHECK(AddonExitIsCrash(0xC0000005));  // access violation
    CHECK(AddonExitIsCrash(0xC0000409));  // fast fail
    CHECK(AddonExitIsCrash(0xC00000FD));  // stack overflow
    CHECK_FALSE(AddonExitIsCrash(0));
    CHECK_FALSE(AddonExitIsCrash(1));
    CHECK_FALSE(AddonExitIsCrash(3));                          // abort()
    CHECK_FALSE(AddonExitIsCrash(static_cast<DWORD>(-1)));
    CHECK_FALSE(AddonExitIsCrash(static_cast<DWORD>(-100)));
}

TEST_CASE("addons host: an approval grants only the scopes it names") {
    fs::remove(AddonApprovalsPath());
    WriteText(AddonApprovalsPath(),
              R"({"approved":[{"id":"named","entry_sha256":")" + std::string(64, 'a') +
                  R"(","scopes":["observe","?","no-such-scope"],"access":"confined","disabled":false}]})");
    const std::vector<AddonApproval> approvals = LoadAddonApprovals();
    REQUIRE(approvals.size() == 1);
    CHECK(approvals[0].scopes == static_cast<AddonScopes>(AddonScope::kObserve));
    REQUIRE(SaveAddonApprovals(approvals));
    CHECK(LoadAddonApprovals()[0].scopes == approvals[0].scopes);
    fs::remove(AddonApprovalsPath());
}

TEST_CASE("addons host: one run per add-on, and Stop ends a running one without a strike") {
    const ContainerCleanup cleanup{"stub-long"};
    const std::wstring     clip  = AClip();
    const InstalledAddon   addon = InstallStub("stub-long", "wait\n", false, kClipActionTriggers);
    HostRig rig;
    std::string error;
    REQUIRE(ApproveAddon(addon, error));
    rig.host.Scan();
    REQUIRE_MESSAGE(rig.host.RunClipAction("stub-long", "blur", clip, error), error);
    CHECK_FALSE(rig.host.RunClipAction("stub-long", "blur", clip, error));
    CHECK(error == "this add-on is already running");
    CHECK(rig.host.Running() == 1);
    rig.host.Stop();
    CHECK(rig.host.Running() == 0);
    Sleep(200);  // a report would have come by now: Stop's runs have none
    {
        std::lock_guard<std::mutex> lock(rig.mutex);
        CHECK(rig.ends.empty());
    }
    CHECK_FALSE(rig.host.RunClipAction("stub-long", "blur", clip, error));
    CHECK(error == "Ombra is closing");
}

TEST_CASE("addons host: installed add-ons cost no thread and no handle until one runs") {
    const InstalledAddon addon = InstallStub("stub-idle", "exit\n", false, kClipActionTriggers);
    const ContainerCleanup cleanup{"stub-idle"};
    std::string error;
    REQUIRE(ApproveAddon(addon, error));
    DWORD handles_before = 0;
    GetProcessHandleCount(GetCurrentProcess(), &handles_before);
    const size_t threads_before = ThreadsOfThisProcess();
    {
        AddonHost host([](HANDLE pipe, PipeCaller) { CloseHandle(pipe); return false; }, [] { return TestRoot(); });
        host.Scan();
        REQUIRE(host.Installed().size() >= 1);
        DWORD handles = 0;
        GetProcessHandleCount(GetCurrentProcess(), &handles);
        CHECK(handles == handles_before);
        CHECK(ThreadsOfThisProcess() == threads_before);
    }
    fs::remove(AddonApprovalsPath());
}

TEST_CASE("addons: a file open to hand over can be read, not written, renamed or deleted") {
    const std::wstring path = TestOutputPath(L"open_to_give.mp4"), moved = TestOutputPath(L"open_to_give moved.mp4");
    DeleteFileW(moved.c_str());
    std::ofstream(fs::path(path), std::ios::binary) << "clip";
    const HANDLE file = OpenToGive(path);
    REQUIRE(file != nullptr);
    CHECK(std::ifstream(fs::path(path), std::ios::binary).get() == 'c');
    CHECK_FALSE(std::ofstream(fs::path(path), std::ios::binary | std::ios::app).is_open());
    CHECK_FALSE(MoveFileExW(path.c_str(), moved.c_str(), 0));
    CHECK_FALSE(DeleteFileW(path.c_str()));
    CloseHandle(file);
    CHECK(DeleteFileW(path.c_str()));
    CHECK(OpenToGive(path) == nullptr);
}

namespace {

// Unfinished derived clips (DerivedClip's hidden temp files) left in the clips folder.
size_t PartFiles() {
    size_t n = 0;
    for (const fs::directory_entry& e : fs::directory_iterator(TestRoot()))
        if (e.path().extension() == kDerivedClipPartExt) ++n;
    return n;
}

// Starts allowed add-on `id` on `clip` and returns its end (the n-th of the rig).
std::optional<AddonRunEnd> RunToEnd(HostRig& rig, const InstalledAddon& addon, const std::wstring& clip, size_t n) {
    std::string error;
    REQUIRE(ApproveAddon(addon, error));
    rig.host.Scan();
    REQUIRE_MESSAGE(rig.host.RunClipAction(addon.manifest.id, "blur", clip, error), error);
    return rig.End(n);
}

}  // namespace

TEST_CASE("addons host: a clip action runs only on a clip inside the clips folder") {
    const ContainerCleanup cleanup{"stub-where"};
    const InstalledAddon   addon = InstallStub("stub-where", "exit\n", false, kClipTools);
    HostRig rig;
    std::string error;
    REQUIRE(ApproveAddon(addon, error));
    rig.host.Scan();

    const std::wstring sibling = TestOutputPath(L"addons-clips-other\\a.mp4");
    fs::create_directories(fs::path(sibling).parent_path());
    fs::copy_file(AClip(), sibling, fs::copy_options::overwrite_existing);
    rig.root = TestOutputPath(L"addons-clips");  // a prefix of the sibling's folder, not its parent
    fs::create_directories(rig.root);
    CHECK_FALSE(rig.host.RunClipAction("stub-where", "blur", sibling, error));
    CHECK(error == "that file isn't in Ombra's clips folder");

    rig.root = TestRoot();
    const std::wstring text = TestOutputPath(L"addons-not-a-clip.mp4");
    WriteText(text, "not really a clip");
    CHECK_FALSE(rig.host.RunClipAction("stub-where", "blur", text, error));
    CHECK(error == "that file isn't a clip Ombra can read");
    CHECK_MESSAGE(rig.host.RunClipAction("stub-where", "blur", sibling, error), error);
    REQUIRE(rig.End(0));
}

TEST_CASE("addons host: a confined add-on reads its clip through the handle Ombra gives it") {
    const ContainerCleanup cleanup{"stub-read"};
    const InstalledAddon   addon = InstallStub("stub-read", "read\n", false, kClipTools);
    HostRig rig;
    const std::optional<AddonRunEnd> end = RunToEnd(rig, addon, AClip(L"addons-read.mp4"), 0);
    REQUIRE(end);
    CHECK(end->exit_code == 0);  // 11: the handle didn't read, 12: the path opened
}

TEST_CASE("addons host: each clip request needs its scope") {
    const ContainerCleanup cleanup{"stub-refused"};
    InstalledAddon addon = InstallStub("stub-refused", "refused\nclip_read\n", false, kClipActionTriggers);
    HostRig rig;
    const std::wstring clip = AClip(L"addons-refused.mp4");
    size_t n = 0;
    for (const char* type : {"clip_read", "clip_write", "clip_write_finish", "progress"}) {
        CAPTURE(type);
        WriteText(fs::path(addon.dir) / "stub.txt", std::string("refused\n") + type + "\n");
        const std::optional<AddonRunEnd> end = RunToEnd(rig, addon, clip, n++);
        REQUIRE(end);
        CHECK(end->exit_code == 0);
    }
}

// `fail` needs no scope; its sentence reaches the end only when the add-on then exits non-zero.
TEST_CASE("addons host: a failure's sentence goes with a non-zero exit only") {
    const ContainerCleanup cleanup{"stub-fail"};
    InstalledAddon addon = InstallStub("stub-fail", "fail\n3\n", false, kClipActionTriggers);
    HostRig rig;
    const std::wstring clip = AClip(L"addons-fail.mp4");
    std::optional<AddonRunEnd> end = RunToEnd(rig, addon, clip, 0);
    REQUIRE(end);
    CHECK(end->exit_code == 3);  // 20-23: a sentence was refused or taken wrongly
    CHECK(end->reason == "Este clipe tem 60 fps; o desfoque precisa de 120.");
    const std::vector<AddonFailure> failures = rig.host.Failures();  // kept for the overlay
    REQUIRE(failures.size() == 1);
    CHECK(failures[0].id == "stub-fail");
    CHECK(failures[0].action == "blur");
    CHECK(failures[0].clip == clip);
    CHECK(failures[0].reason == end->reason);
    {  // Another file in its place didn't fail.
        std::error_code ec;
        const auto size = fs::file_size(clip, ec);
        fs::resize_file(clip, size + 1);
        CHECK(rig.host.Failures().empty());
        fs::resize_file(clip, size);
        CHECK(rig.host.Failures().size() == 1);
    }
    CHECK(end->icon.empty());  // it has no picture

    // The end names the picture the manifest declares, for the toast.
    WriteText(fs::path(addon.dir) / "icon.png",
              std::string("\x89PNG\r\n\x1a\n\0\0\0\x0dIHDR\0\0\0\x40\0\0\0\x40\x08\x06\0\0\0", 29));
    WriteText(fs::path(addon.dir) / "addon.json",
              std::string(R"({"id":"stub-fail","name":"Stub","version":"1.0.0","author":"Tests","api":1,)") +
                  R"("entry":"stub.exe","icon":"icon.png",)" + kClipActionTriggers + "}");
    WriteText(fs::path(addon.dir) / "stub.txt", "fail\n0\n");
    end = RunToEnd(rig, addon, clip, 1);
    REQUIRE(end);
    CHECK(end->exit_code == 0);
    CHECK(end->reason.empty());
    CHECK(rig.host.Failures().empty());  // its next run started
    CHECK(end->icon == addon.dir + L"\\icon.png");
}

TEST_CASE("addons host: a derived clip appears beside its source only once finished and valid") {
    const ContainerCleanup cleanup{"stub-write"};
    const std::wstring     clip  = AClip(L"addons-write.mp4");
    const InstalledAddon   addon = InstallStub("stub-write", "write\nBlur\n", false, kClipTools);
    HostRig rig;
    for (size_t i = 0; i < 2; ++i) {
        CAPTURE(i);
        const std::optional<AddonRunEnd> end = RunToEnd(rig, addon, clip, i);
        REQUIRE(end);
        CHECK(end->exit_code == 0);  // 16: finishing with the handle open worked, 17: finishing failed
        const std::wstring expected = TestOutputPath(i == 0 ? L"addons-write (Blur).mp4" : L"addons-write (Blur 2).mp4");
        REQUIRE(!end->written.empty());
        CHECK(fs::equivalent(end->written, expected));
        ClipInfo info;
        CHECK(ReadClipInfo(expected, info));
        CHECK((GetFileAttributesW(expected.c_str()) & FILE_ATTRIBUTE_HIDDEN) == 0);
    }
    CHECK(PartFiles() == 0);
}

TEST_CASE("addons host: what isn't a clip, or isn't finished, is deleted") {
    const ContainerCleanup cleanup{"stub-junk"};
    const std::wstring     clip  = AClip(L"addons-junk.mp4");
    InstalledAddon         addon = InstallStub("stub-junk", "junk\n", false, kClipTools);
    HostRig rig;
    std::optional<AddonRunEnd> end = RunToEnd(rig, addon, clip, 0);
    REQUIRE(end);
    CHECK(end->exit_code == 0);  // 14: finishing didn't say not_a_clip
    CHECK(end->written.empty());

    WriteText(fs::path(addon.dir) / "stub.txt", "abandon\n");
    end = RunToEnd(rig, addon, clip, 1);
    REQUIRE(end);
    CHECK(end->exit_code == 0);
    CHECK(end->written.empty());

    CHECK_FALSE(fs::exists(TestOutputPath(L"addons-junk (Stub).mp4")));
    CHECK(PartFiles() == 0);
}

TEST_CASE("addons host: a run shows its progress, holds its clip, and cancelling it is no strike") {
    const ContainerCleanup cleanup{"stub-progress"};
    const ContainerCleanup other_cleanup{"stub-other"};
    const std::wstring     clip  = AClip(L"addons-progress.mp4");
    const InstalledAddon   addon = InstallStub("stub-progress", "progress\n", false, kClipTools);
    const InstalledAddon   other = InstallStub("stub-other", "exit\n", false, kClipTools);
    HostRig rig;
    std::string error;
    REQUIRE(ApproveAddon(addon, error));
    REQUIRE(ApproveAddon(other, error));
    rig.host.Scan();
    REQUIRE_MESSAGE(rig.host.RunClipAction("stub-progress", "blur", clip, error), error);

    std::vector<AddonRunInfo> runs;
    for (int i = 0; i < 1000; ++i) {
        runs = rig.host.Runs();
        if (runs.size() == 1 && runs[0].fraction >= 0) break;
        Sleep(10);
    }
    REQUIRE(runs.size() == 1);
    CHECK(runs[0].id == "stub-progress");
    CHECK(runs[0].action == "blur");
    CHECK(runs[0].fraction == 0.5);
    CHECK(runs[0].text == "Blurring");
    CHECK(fs::equivalent(runs[0].clip, clip));

    CHECK_FALSE(rig.host.RunClipAction("stub-other", "blur", clip, error));
    CHECK(error == "that clip is being edited");

    CHECK(rig.host.EndedRuns() == 0);
    CHECK(rig.host.Cancel("stub-progress"));
    const std::optional<AddonRunEnd> end = rig.End(0);
    REQUIRE(end);
    CHECK(rig.host.EndedRuns() == 1);  // counted before on_end: the overlay relists on it
    CHECK(end->name == addon.manifest.name);
    CHECK(end->cancelled);
    CHECK_FALSE(end->crashed);
    CHECK(end->exit_code == kAddonCancelledExit);
    CHECK_FALSE(rig.host.Cancel("stub-progress"));
    CHECK(rig.host.Runs().empty());
    CHECK(rig.host.Failures().empty());  // cancelled, not failed

    CHECK_MESSAGE(rig.host.RunClipAction("stub-other", "blur", clip, error), error);  // let go of
    REQUIRE(rig.End(1));
}

namespace {

// When the process started, in FILETIME units; 0 if it can't be read.
uint64_t StartTime(HANDLE process) {
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) return 0;
    return (uint64_t{created.dwHighDateTime} << 32) | created.dwLowDateTime;
}

// Processes this one started that still run. An older process naming this id as its parent was
// started by an earlier owner of the id: Windows reuses them.
size_t ChildProcesses() {
    size_t         n    = 0;
    const uint64_t self = StartTime(GetCurrentProcess());
    const HANDLE   snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W pe{sizeof(pe)};
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        if (pe.th32ParentProcessID != GetCurrentProcessId()) continue;
        const HANDLE   child   = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
        const uint64_t started = child ? StartTime(child) : 0;
        if (child) CloseHandle(child);
        if (started == 0 || started >= self) ++n;  // unreadable counts: a leak must not hide
    }
    CloseHandle(snap);
    return n;
}

}  // namespace

TEST_CASE("gpu: an add-on's frame pass writes the frames it hands back, at its rate" * doctest::test_suite("gpu")) {
    const ContainerCleanup cleanup{"stub-frames"};
    const std::wstring     clip  = AClip(L"addons-frames.mp4");
    const H264Fixture&     fx    = StandardFixture();
    const uint32_t         half  = fx.fps / 2;
    const InstalledAddon   addon = InstallStub("stub-frames", "frames\n" + std::to_string(half) + "\n", false, kClipTools);
    HostRig rig;
    const std::optional<AddonRunEnd> end = RunToEnd(rig, addon, clip, 0);
    REQUIRE(end);
    CHECK(end->exit_code == 0);  // 10-22: the stub's step that failed
    REQUIRE(!end->written.empty());
    CHECK(fs::equivalent(end->written, TestOutputPath(L"addons-frames (Frames).mp4")));

    ClipInfo info;
    REQUIRE(ReadClipInfo(end->written, info));
    CHECK(std::lround(info.fps) == static_cast<long>(half));
    const VideoBgra out = DecodeVideoBgra(end->written);
    CHECK(out.FrameCount() == (fx.aus.size() + 1) / 2);  // every other frame, the first kept
    REQUIRE(out.FrameCount() > 0);
    for (size_t f : {size_t{0}, out.FrameCount() - 1}) {
        CAPTURE(f);
        const uint8_t* px = out.Frame(f) + (size_t(out.height / 2) * out.width + out.width / 2) * 4;
        CHECK(px[0] > 230);  // B: the stub's blue, not the source
        CHECK(px[1] < 25);
        CHECK(px[2] < 25);
    }
    CHECK(PartFiles() == 0);
    CHECK(ChildProcesses() == 0);
}

TEST_CASE("gpu: a frame pass that holds back its first frames starts the clip at the first one it hands back" *
          doctest::test_suite("gpu")) {
    const ContainerCleanup cleanup{"stub-frames-late"};
    // 4 s at 60 fps, silent but for a 1 kHz tone from 1.0 s.
    const std::wstring clip = TestOutputPath(L"addons-frames-late.mp4");
    {
        const std::wstring cmd = L"\"" + FfmpegPath() + L"\" -v error -y -f lavfi -i testsrc2=size=320x180:rate=60 "
                                 L"-f lavfi -i \"aevalsrc=if(gte(t\\,1)\\,0.5*sin(2*PI*1000*t)\\,0):s=48000\" -t 4 "
                                 L"-c:v libx264 -preset veryfast -g 60 -bf 0 -pix_fmt yuv420p -c:a aac \"" + clip + L"\"";
        REQUIRE(_wsystem((L"\"" + cmd + L"\"").c_str()) == 0);
    }
    constexpr double kFps  = 60;
    constexpr size_t kLate = 30;  // half a second
    const InstalledAddon addon =
        InstallStub("stub-frames-late", "frames-late\n" + std::to_string(kLate) + "\n", false, kClipTools);
    HostRig rig;
    const std::optional<AddonRunEnd> end = RunToEnd(rig, addon, clip, 0);
    REQUIRE(end);
    CHECK(end->exit_code == 0);
    REQUIRE(!end->written.empty());

    const VideoBgra src = DecodeVideoBgra(clip);
    const VideoBgra out = DecodeVideoBgra(end->written);
    REQUIRE(src.FrameCount() == 240);
    REQUIRE(out.FrameCount() == src.FrameCount() - kLate);
    ClipInfo info;
    REQUIRE(ReadClipInfo(end->written, info));
    CHECK(std::fabs(info.duration_s - double(out.FrameCount()) / kFps) < 1.5 / kFps);

    // The audio moved with the video: the tone now starts half a second in, not at 1.0 s.
    const Pcm pcm = DecodeAudio(end->written, 0);
    REQUIRE(pcm.Seconds() > 1.0);
    const size_t window = pcm.sample_rate / 100;  // 10 ms
    double       onset  = -1;
    for (size_t f = 0; f + window <= pcm.Frames() && onset < 0; f += window / 2)
        if (ToneAmplitude(pcm, 1000, f, window) > 0.2) onset = double(f) / pcm.sample_rate;
    CHECK(std::fabs(onset - (1.0 - kLate / kFps)) < 0.06);  // AAC priming and pre-echo; the shift is 0.5 s
    CHECK(std::fabs(pcm.Seconds() - info.duration_s) < 0.05);
    // The new clip's first frame is source frame kLate (testsrc2 moves every frame), not frame 0.
    const auto difference = [&](size_t s) {
        const size_t bytes = size_t(src.width) * src.height * 4;
        uint64_t     sum   = 0;
        for (size_t b = 0; b < bytes; ++b) sum += std::abs(int(src.Frame(s)[b]) - int(out.Frame(0)[b]));
        return sum;
    };
    for (size_t s : {size_t{0}, kLate - 1, kLate + 1}) {
        CAPTURE(s);
        CHECK(difference(kLate) < difference(s));
    }
    CHECK(PartFiles() == 0);
    CHECK(ChildProcesses() == 0);
}

// What a frame pass adds to an export at 1080p60: the same `ombra.exe export` of a 10 s clip, alone
// and through the stub's pass at the full rate (which only paints, so this is the round trip).
// Run by name: `ombra-tests --gpu -tc="*frame pass cost*" --no-skip`.
TEST_CASE("addons bench: frame pass cost at 1080p60" * doctest::test_suite("gpu") * doctest::skip()) {
    const ContainerCleanup cleanup{"stub-frames-bench"};
    const std::wstring     clip = TestOutputPath(L"addons-bench.mp4");
    {
        const std::wstring cmd = L"\"" + FfmpegPath() + L"\" -v error -y -f lavfi -i testsrc2=size=1920x1080:rate=60 -t 10 "
                                 L"-c:v libx264 -preset veryfast -g 60 -bf 0 -pix_fmt yuv420p \"" + clip + L"\"";
        REQUIRE(_wsystem((L"\"" + cmd + L"\"").c_str()) == 0);
    }
    const InstalledAddon addon = InstallStub("stub-frames-bench", "frames\n\n", false, kClipTools);
    HostRig rig;
    const auto now_ms = [] { return static_cast<double>(GetTickCount64()); };

    double alone = 1e9, through = 1e9;
    for (int i = 0; i < 3; ++i) {
        wchar_t self[MAX_PATH]{};
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        const std::wstring exe = (fs::path(self).parent_path() / L"ombra.exe").wstring();
        std::wstring cmd = L"\"" + exe + L"\" export \"" + clip + L"\" \"" + TestOutputPath(L"addons-bench-alone.mp4") +
                           L"\" 0 11 --replace";
        STARTUPINFOW        si{sizeof(si)};
        PROCESS_INFORMATION pi{};
        double t = now_ms();
        REQUIRE(CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi));
        WaitForSingleObject(pi.hProcess, INFINITE);
        alone = (std::min)(alone, now_ms() - t);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);

        t = now_ms();
        const std::optional<AddonRunEnd> end = RunToEnd(rig, addon, clip, i);
        through = (std::min)(through, now_ms() - t);
        REQUIRE(end);
        REQUIRE(end->exit_code == 0);
        fs::remove(end->written);
    }
    MESSAGE("1080p60 10 s export: alone " << alone << " ms, through a frame pass " << through << " ms, "
                                          << (through - alone) / 600.0 << " ms per frame added");
}

TEST_CASE("gpu: a frame pass that hangs or crashes leaves no clip and no export behind" * doctest::test_suite("gpu")) {
    const ContainerCleanup cleanup{"stub-frames-bad"};
    const std::wstring     clip  = AClip(L"addons-frames-bad.mp4");
    const InstalledAddon   addon = InstallStub("stub-frames-bad", "frames-hang\n", false, kClipTools);
    HostRig rig;
    std::string error;
    REQUIRE(ApproveAddon(addon, error));
    rig.host.Scan();

    SUBCASE("cancelled while it hangs") {
        REQUIRE_MESSAGE(rig.host.RunClipAction("stub-frames-bad", "blur", clip, error), error);
        // The export runs once a part file exists beside the clip and the first frame went out.
        for (int i = 0; i < 1000 && (PartFiles() == 0 || ChildProcesses() < 2); ++i) Sleep(10);
        Sleep(500);
        REQUIRE(PartFiles() == 1);
        CHECK(rig.host.Cancel("stub-frames-bad"));
        const std::optional<AddonRunEnd> end = rig.End(0);
        REQUIRE(end);
        CHECK(end->cancelled);
        CHECK(end->written.empty());
    }
    SUBCASE("crashes mid-pass") {
        WriteText(fs::path(addon.dir) / "stub.txt", "frames-crash\n");
        REQUIRE_MESSAGE(rig.host.RunClipAction("stub-frames-bad", "blur", clip, error), error);
        const std::optional<AddonRunEnd> end = rig.End(0);
        REQUIRE(end);
        CHECK(end->crashed);
        CHECK(end->written.empty());
    }
    CHECK(PartFiles() == 0);
    CHECK(ChildProcesses() == 0);
    CHECK_FALSE(fs::exists(TestOutputPath(L"addons-frames-bad (Frames).mp4")));
}

namespace {

// A developer's add-on folder outside the add-ons root: the stub doing `instructions`, as `id`.
fs::path DevFolder(const std::string& id, const std::string& instructions, const std::string& triggers = kClipTools) {
    wchar_t self[MAX_PATH]{};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const fs::path dir = fs::path(Instance().data_dir) / "dev-src" / id;
    fs::remove_all(dir);
    fs::create_directories(dir / "assets");
    fs::copy_file(fs::path(self).parent_path() / L"ombra-addon-stub.exe", dir / L"stub.exe");
    WriteText(dir / "stub.txt", instructions);
    WriteText(dir / "assets" / "note.txt", "copied too");
    WriteText(dir / "addon.json", R"({"id":")" + id + R"(","name":"Dev stub","version":"0.1.0","author":"Tests","api":1,)"
                                  R"("entry":"stub.exe",)" + triggers + "}");
    return dir;
}

void RewriteFile(const fs::path& path, const std::string& from, const std::string& to) {
    std::ifstream in(path, std::ios::binary);
    std::string   text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    const size_t at = text.find(from);
    REQUIRE(at != std::string::npos);
    text.replace(at, from.size(), to);
    WriteText(path, text);
}

// Links, slots and sources, after a test and before (a failed run may have left them).
struct DevCleanup {
    DevCleanup() { Clear(); }
    ~DevCleanup() { Clear(); }
    static void Clear() {
        std::error_code ec;
        fs::remove_all(AddonDevRoot(), ec);
        fs::remove_all(fs::path(Instance().data_dir) / "dev-src", ec);
    }
};

// A dev rig: the Developer switch is `on`.
struct DevRig : HostRig {
    std::atomic<bool> on{true};
    DevRig() { host.SetDevEnabled([this] { return on.load(); }); }
};

AddonDevRecord WaitDevEnd(AddonHost& host, const std::string& id) {
    std::optional<AddonDevRecord> rec;
    for (int i = 0; i < 1000; ++i) {
        rec = host.DevRecord(id);
        if (rec && rec->ended) break;
        Sleep(10);
    }
    REQUIRE(rec);
    REQUIRE(rec->ended);
    return *rec;
}

}  // namespace

TEST_CASE("addons dev: nothing links or runs with the Developer switch off") {
    const DevCleanup       dev;
    const ContainerCleanup cleanup{"stub-dev-off"};
    const std::wstring     clip   = AClip(L"addons-dev-off.mp4");
    const fs::path         folder = DevFolder("stub-dev-off", "exit\n");
    DevRig rig;
    rig.on = false;
    AddonManifest m;
    std::string   error;
    CHECK_FALSE(rig.host.LinkDev(folder.wstring(), m, error));
    CHECK(error == kAddonDevOffError);
    CHECK_FALSE(rig.host.IsDevLinked("stub-dev-off"));
    CHECK(LoadAddonDevLinks().empty());

    rig.on = true;
    REQUIRE_MESSAGE(rig.host.LinkDev(folder.wstring(), m, error), error);
    rig.on = false;
    CHECK_FALSE(rig.host.RunClipAction("stub-dev-off", "blur", clip, error));
    CHECK(error == kAddonDevOffError);
    const std::optional<AddonDevRecord> rec = rig.host.DevRecord("stub-dev-off");
    REQUIRE(rec);
    CHECK(rec->error == error);
    CHECK_FALSE(rec->running);
    CHECK(rig.host.Running() == 0);
}

TEST_CASE("addons dev: a folder named as the entry doesn't link") {
    const DevCleanup       dev;
    const ContainerCleanup cleanup{"stub-dev-entry"};
    const fs::path         folder = DevFolder("stub-dev-entry", "exit\n");
    DevRig        rig;
    AddonManifest m;
    std::string   error;
    fs::remove(folder / "stub.exe");
    SUBCASE("missing") {}
    SUBCASE("a folder") { fs::create_directories(folder / "stub.exe"); }
    CHECK_FALSE(rig.host.LinkDev(folder.wstring(), m, error));
    CHECK(error == "its entry, stub.exe, isn't in the folder (build it first)");
    CHECK_FALSE(rig.host.IsDevLinked("stub-dev-entry"));
}

TEST_CASE("addons dev: a linked add-on runs for a saved clip, and from the command line as if one was saved") {
    const DevCleanup       dev;
    const ContainerCleanup cleanup{"stub-dev-save"};
    const std::wstring     clip   = AClip(L"addons-dev-save.mp4");
    const fs::path         folder = DevFolder("stub-dev-save", "saved\n" + NarrowUtf8(clip) + "\n", kOnSave);
    DevRig        rig;
    AddonManifest m;
    std::string   error;
    REQUIRE_MESSAGE(rig.host.LinkDev(folder.wstring(), m, error), error);
    SUBCASE("saved") { rig.host.ClipSaved({clip}); }
    SUBCASE("command line") { REQUIRE_MESSAGE(rig.host.RunClipAction("stub-dev-save", "", clip, error), error); }
    const std::optional<AddonRunEnd> end = rig.End(0);
    REQUIRE(end);
    CHECK(end->on_save);
    CHECK(end->exit_code == 0);

    // The next saved clip is being trimmed: that run's record stays until there is a new one.
    CHECK(WaitDevEnd(rig.host, "stub-dev-save").error.empty());
    const ClipBusyLock trim(clip);
    rig.host.ClipSaved({clip});
    Sleep(300);
    CHECK(rig.host.SavedClipsWaiting() == 1);
    const std::optional<AddonDevRecord> rec = rig.host.DevRecord("stub-dev-save");
    REQUIRE(rec);
    CHECK(rec->ended);
    CHECK(rec->error.empty());
}

TEST_CASE("addons dev: a linked add-on for saved clips starts from the command line beside a full set of clip actions") {
    const DevCleanup                               dev;
    std::vector<std::unique_ptr<ContainerCleanup>> cleanups;
    std::vector<InstalledAddon>                    addons;
    for (size_t i = 0; i < kMaxRunningAddons; ++i) {
        const std::string id = "stub-full" + std::to_string(i);
        cleanups.push_back(std::make_unique<ContainerCleanup>(id));
        addons.push_back(InstallStub(id, "wait\n", false, kClipActionTriggers));
    }
    const ContainerCleanup save_cleanup{"stub-dev-full"};
    const ContainerCleanup tools_cleanup{"stub-dev-fifth"};
    const std::wstring     clip = AClip(L"addons-dev-full.mp4");
    DevRig        rig;
    AddonManifest m;
    std::string   error;
    rig.host.Scan();
    for (const InstalledAddon& a : addons) REQUIRE(ApproveAddon(a, error));
    REQUIRE_MESSAGE(rig.host.LinkDev(DevFolder("stub-dev-full", "wait\n", kOnSave).wstring(), m, error), error);
    REQUIRE_MESSAGE(rig.host.LinkDev(DevFolder("stub-dev-fifth", "wait\n").wstring(), m, error), error);
    for (const InstalledAddon& a : addons) {  // each on its own clip: one run a clip
        const std::wstring own = AClip(L"addons-" + WideFromUtf8(a.manifest.id) + L".mp4");
        REQUIRE_MESSAGE(rig.host.RunClipAction(a.manifest.id, "blur", own, error), error);
    }
    REQUIRE(RunningSoon(rig.host, kMaxRunningAddons));
    CHECK_FALSE(rig.host.RunClipAction("stub-dev-fifth", "", clip, error));  // one with a clip action: no place
    CHECK(error.starts_with("too many add-ons are running"));
    CHECK_MESSAGE(rig.host.RunClipAction("stub-dev-full", "", clip, error), error);
    CHECK(rig.host.Running() == kMaxRunningAddons + 1);
}

TEST_CASE("addons dev: a linked folder runs confined from a fresh copy, read again at each run") {
    const DevCleanup       dev;
    const ContainerCleanup cleanup{"stub-dev"};
    const std::wstring     clip   = AClip(L"addons-dev.mp4");
    const fs::path         folder = DevFolder("stub-dev", "hello\nblur\n" + NarrowUtf8(clip) + "\n");
    DevRig rig;
    std::string error;
    AddonManifest m;
    CHECK_FALSE(rig.host.LinkDev((folder / "missing").wstring(), m, error));
    CHECK(error == "that folder can't be found");
    REQUIRE_MESSAGE(rig.host.LinkDev(folder.wstring(), m, error), error);
    CHECK(m.id == "stub-dev");
    CHECK(rig.host.IsDevLinked("stub-dev"));
    CHECK_FALSE(rig.host.DevRecord("stub-dev"));  // hasn't run

    // The hello names the action and clip (else exit 3); confined (the hello test's container).
    REQUIRE_MESSAGE(rig.host.RunClipAction("stub-dev", "blur", clip, error), error);
    AddonDevRecord rec = WaitDevEnd(rig.host, "stub-dev");
    CHECK(rec.exit_code == 0);
    CHECK(rec.error.empty());
    const fs::path slot = AddonDevSlot("stub-dev");
    CHECK(fs::exists(slot / "stub.exe"));
    CHECK(fs::exists(slot / "assets" / "note.txt"));

    // A rebuild: new instructions and an unhashed entry run without linking again; the copy follows.
    WriteText(folder / "stub.txt", "log\n7\n");
    fs::remove(folder / "assets" / "note.txt");
    REQUIRE_MESSAGE(rig.host.RunClipAction("stub-dev", "", clip, error), error);  // its first action
    rec = WaitDevEnd(rig.host, "stub-dev");
    CHECK(rec.exit_code == 7);
    CHECK_FALSE(rec.crashed);
    CHECK(rec.lines == std::vector<std::string>{"first", "second line", "third"});
    CHECK(rec.first_line == 0);
    CHECK_FALSE(fs::exists(slot / "assets" / "note.txt"));
    const std::optional<AddonDevRecord> tail = rig.host.DevRecord("stub-dev", 2);
    REQUIRE(tail);
    CHECK(tail->first_line == 2);
    CHECK(tail->lines == std::vector<std::string>{"third"});
    CHECK_FALSE(tail->more);

    // A long log comes in pieces that each fit a pipe reply, read on from where the last ended.
    WriteText(folder / "stub.txt", "long_log\n60\n");
    REQUIRE_MESSAGE(rig.host.RunClipAction("stub-dev", "", clip, error), error);
    rec = WaitDevEnd(rig.host, "stub-dev");
    CHECK(rec.more);
    CHECK(rec.lines.size() < 60);
    size_t total = 0;
    for (std::optional<AddonDevRecord> part = rec;;) {
        REQUIRE(part);
        CHECK(part->first_line == total);
        size_t bytes = 0;
        for (const std::string& l : part->lines) bytes += l.size() + 1;
        CHECK(bytes <= kAddonDevStatusBytes);
        total += part->lines.size();
        if (!part->more) break;
        part = rig.host.DevRecord("stub-dev", total);
    }
    CHECK(total == 60);

    // Not unlinked while it runs: the run holds its copy and its record.
    WriteText(folder / "stub.txt", "wait\n");
    REQUIRE_MESSAGE(rig.host.RunClipAction("stub-dev", "", clip, error), error);
    CHECK_FALSE(rig.host.UnlinkDev("stub-dev", error));
    CHECK(error == "it's running: wait for it to end, or cancel it");
    REQUIRE(rig.host.Cancel("stub-dev"));
    WaitDevEnd(rig.host, "stub-dev");
    WriteText(folder / "stub.txt", "log\n7\n");

    SUBCASE("asking for more needs linking again") {
        RewriteFile(folder / "addon.json", R"("progress"])", R"("progress","control"])");
        CHECK_FALSE(rig.host.RunClipAction("stub-dev", "blur", clip, error));
        CHECK(error == "this add-on asks for access it wasn't allowed: link its folder again to allow it");
        CHECK(rig.host.DevRecord("stub-dev")->error == error);
        REQUIRE_MESSAGE(rig.host.LinkDev(folder.wstring(), m, error), error);
        CHECK_MESSAGE(rig.host.RunClipAction("stub-dev", "blur", clip, error), error);
        CHECK(WaitDevEnd(rig.host, "stub-dev").error.empty());
    }
    SUBCASE("a broken manifest or another id doesn't start") {
        RewriteFile(folder / "addon.json", R"("id":"stub-dev")", R"("id":"stub-renamed")");
        CHECK_FALSE(rig.host.RunClipAction("stub-dev", "blur", clip, error));
        CHECK(error == "its addon.json now says it is \"stub-renamed\": link the folder again");
        WriteText(folder / "addon.json", "{");
        CHECK_FALSE(rig.host.RunClipAction("stub-dev", "blur", clip, error));
        CHECK(error.rfind("addon.json: ", 0) == 0);
    }
    SUBCASE("an installed add-on's approval isn't a developer's, nor the reverse") {
        std::vector<AddonApproval> approvals = LoadAddonApprovals();
        REQUIRE(approvals.size() == 1);
        CHECK(approvals[0].dev);
        CHECK(approvals[0].entry_sha256.empty());
        approvals[0].dev          = false;
        approvals[0].entry_sha256 = std::string(64, 'a');
        REQUIRE(SaveAddonApprovals(approvals));
        CHECK_FALSE(rig.host.RunClipAction("stub-dev", "blur", clip, error));
        CHECK(error == "this add-on hasn't been allowed yet: link its folder again to allow it");
    }
    CHECK(rig.host.Running() == 0);

    // Unlinking takes the link, the developer's permission, the record and the copy; an installed
    // add-on's permission of the same id (the last subcase) stays.
    size_t installed_approvals = 0;
    for (const AddonApproval& ap : LoadAddonApprovals()) installed_approvals += ap.dev ? 0 : 1;
    REQUIRE_MESSAGE(rig.host.UnlinkDev("stub-dev", error), error);
    CHECK_FALSE(rig.host.IsDevLinked("stub-dev"));
    CHECK(LoadAddonDevLinks().empty());
    CHECK_FALSE(rig.host.DevRecord("stub-dev"));
    CHECK_FALSE(fs::exists(slot));
    CHECK(LoadAddonApprovals().size() == installed_approvals);
    for (const AddonApproval& ap : LoadAddonApprovals()) CHECK_FALSE(ap.dev);
    CHECK_FALSE(rig.host.RunClipAction("stub-dev", "blur", clip, error));
    CHECK_FALSE(rig.host.UnlinkDev("stub-dev", error));
    CHECK(error == "no add-on is linked with that id");
}

TEST_CASE("addons dev: a run from the command line is told its panels show only while its game is there") {
    const DevCleanup       dev;
    const ContainerCleanup cleanup{"stub-dev-panels"};
    const fs::path         folder = DevFolder("stub-dev-panels", "panels\n",
                                              R"("triggers":["game"],"games":["ombra-test-game.exe"],"scopes":["panels"])");
    DevRig                 rig;
    rig.host.SetPanelLook([](uint32_t) { return PanelsShown::kShown; }, 20);
    const auto wait_text = [&](const std::string& text) {
        for (int i = 0; i < 1000; ++i, Sleep(10)) {
            const auto up = rig.host.Panels();
            if (up.size() == 1 && up[0].panel.Find("layout")->Find("text")->str == text) return true;
        }
        return false;
    };
    std::string   error;
    AddonManifest m;
    CHECK_FALSE(rig.host.HasPanels());
    REQUIRE_MESSAGE(rig.host.LinkDev(folder.wstring(), m, error), error);
    CHECK(rig.host.HasPanels());
    REQUIRE_MESSAGE(rig.host.RunForGame("stub-dev-panels", "ombra-test-game.exe", error), error);
    REQUIRE(wait_text("unseen"));  // no game yet
    FakeGame game;
    rig.host.SetGame(game.exe, "Test Game", game.pi.dwProcessId);
    REQUIRE(wait_text("seen"));
    game.Quit();  // the run goes on
    REQUIRE(wait_text("unseen"));
    REQUIRE(rig.host.Cancel("stub-dev-panels"));
    CHECK(WaitDevEnd(rig.host, "stub-dev-panels").cancelled);
    CHECK(rig.host.Panels().empty());
}

TEST_CASE("addons dev: a game add-on runs without its game until it is cancelled") {
    const DevCleanup       dev;
    const ContainerCleanup cleanup{"stub-dev-game"};
    const fs::path         folder = DevFolder("stub-dev-game", "game\nTest Game.exe\n",
                                              R"("triggers":["game"],"games":["Test Game.exe"],"scopes":["clips"])");
    DevRig        rig;
    std::string   error;
    AddonManifest m;
    REQUIRE_MESSAGE(rig.host.LinkDev(folder.wstring(), m, error), error);
    CHECK_FALSE(rig.host.RunForGame("stub-dev-game", "other.exe", error));
    CHECK(error == "that add-on isn't for that game");
    REQUIRE_MESSAGE(rig.host.RunForGame("stub-dev-game", "Test Game.exe", error), error);
    Sleep(500);
    CHECK(rig.host.Running() == 1);  // else its exit code says why
    CHECK_FALSE(rig.host.RunForGame("stub-dev-game", "Test Game.exe", error));
    CHECK_FALSE(rig.host.UnlinkDev("stub-dev-game", error));
    CHECK(error == "it's running: wait for it to end, or cancel it");  // no game to close
    rig.host.SetGame(L"", "", 0);
    Sleep(100);
    CHECK(rig.host.Running() == 1);
    REQUIRE(rig.host.Cancel("stub-dev-game"));
    const AddonDevRecord rec = WaitDevEnd(rig.host, "stub-dev-game");
    CHECK(rec.cancelled);
}

TEST_CASE("addons dev: a linked add-on has its file in Counter-Strike 2's folder until it is unlinked") {
    const DevCleanup       dev;
    const ContainerCleanup cleanup{"stub-dev-cs2"};
    const FakeSteam        steam(L"dev-link");
    const std::wstring     config = steam.Config("stub-dev-cs2");
    const fs::path         folder = DevFolder("stub-dev-cs2", "cs2\n", kCs2Triggers);
    DevRig        rig;
    std::string   error;
    AddonManifest m;
    REQUIRE_MESSAGE(rig.host.LinkDev(folder.wstring(), m, error), error);
    CHECK(FileSoon(config, true));

    rig.on = false;
    rig.host.DevSwitched();
    CHECK(FileSoon(config, false));
    rig.on = true;
    rig.host.DevSwitched();
    REQUIRE(FileSoon(config, true));

    REQUIRE_MESSAGE(rig.host.UnlinkDev("stub-dev-cs2", error), error);
    CHECK(FileSoon(config, false));
}

TEST_CASE("addons dev: crashes are no strikes, and links outlive the host unless an installed add-on takes the id") {
    const DevCleanup       dev;
    const ContainerCleanup cleanup{"stub-dev-crashy"};
    const std::wstring     clip   = AClip(L"addons-dev-crashy.mp4");
    const fs::path         folder = DevFolder("stub-dev-crashy", "crash\n");
    {
        DevRig rig;
        AddonManifest m;
        std::string   error;
        REQUIRE_MESSAGE(rig.host.LinkDev(folder.wstring(), m, error), error);
        for (size_t i = 0; i <= static_cast<size_t>(kAddonStrikes); ++i) {
            CAPTURE(i);
            REQUIRE_MESSAGE(rig.host.RunClipAction("stub-dev-crashy", "blur", clip, error), error);
            const std::optional<AddonRunEnd> end = rig.End(i);
            REQUIRE(end);
            CHECK(end->crashed);
            CHECK_FALSE(end->disabled);
            const AddonDevRecord rec = WaitDevEnd(rig.host, "stub-dev-crashy");
            CHECK(rec.crashed);
            CHECK(rec.exit_code == 0xC0000005);
        }
    }
    {
        DevRig rig;
        rig.host.Scan();
        CHECK(rig.host.IsDevLinked("stub-dev-crashy"));
    }
    const ContainerCleanup installed_cleanup{"stub-dev-crashy"};
    InstallStub("stub-dev-crashy", "exit\n", false, kClipTools);
    {
        DevRig rig;
        rig.host.Scan();
        CHECK_FALSE(rig.host.IsDevLinked("stub-dev-crashy"));
        AddonManifest m;
        std::string   error;
        CHECK_FALSE(rig.host.LinkDev(folder.wstring(), m, error));
        CHECK(error == "an installed add-on already has the id \"stub-dev-crashy\"");
    }
    fs::remove_all(fs::path(AddonsRoot()) / "stub-dev-crashy");
}

// The clip menu greys out what RunClipAction would refuse, before asking it.
TEST_CASE("addons host: the clip menu lists each add-on's actions and why one wouldn't start") {
    const DevCleanup dev;
    const char*      ids[] = {"stub-menu-ready", "stub-menu-new", "stub-menu-setting", "stub-menu-crashed", "stub-menu-saved"};
    const InstalledAddon ready = InstallStub(
        "stub-menu-ready", "exit\n", false,
        std::string(kClipTools) + R"(,"l10n":{"pt":{"name":"Esboço","clip_actions":{"blur":"Desfocar"}}})");
    InstallStub("stub-menu-new", "exit\n", false, kClipTools);
    const InstalledAddon setting = InstallStub(
        "stub-menu-setting", "exit\n", false,
        std::string(kClipTools) + R"(,"settings":[{"id":"key","type":"text","title":"API key","required":true}])");
    const InstalledAddon crashed = InstallStub("stub-menu-crashed", "exit\n", false, kClipTools);
    InstallStub("stub-menu-saved", "exit\n");  // no clip action
    const fs::path folder = DevFolder("stub-menu-dev", "exit\n");

    DevRig      rig;  // language pt-BR
    std::string error;
    for (const InstalledAddon* a : {&ready, &setting, &crashed}) REQUIRE(ApproveAddon(*a, error));
    std::vector<AddonApproval> approvals = LoadAddonApprovals();
    for (AddonApproval& a : approvals)
        if (a.id == "stub-menu-crashed") a.disabled = true;
    REQUIRE(SaveAddonApprovals(approvals));
    rig.host.Scan();
    AddonManifest m;
    REQUIRE_MESSAGE(rig.host.LinkDev(folder.wstring(), m, error), error);

    const auto find = [](const std::vector<AddonClipActions>& list, const std::string& id) -> const AddonClipActions* {
        for (const AddonClipActions& a : list)
            if (a.id == id) return &a;
        return nullptr;
    };
    std::vector<AddonClipActions> list = rig.host.ClipActions();
    const AddonClipActions*       a    = find(list, "stub-menu-ready");
    REQUIRE(a);
    CHECK(a->state == AddonActionsState::kReady);
    CHECK(a->name == "Esboço");  // pt-BR falls back to pt
    REQUIRE(a->actions.size() == 1);
    CHECK(a->actions[0].id == "blur");
    CHECK(a->actions[0].title == "Desfocar");
    CHECK_FALSE(a->dev);
    REQUIRE(find(list, "stub-menu-new"));
    CHECK(find(list, "stub-menu-new")->state == AddonActionsState::kNotAllowed);
    REQUIRE(find(list, "stub-menu-setting"));
    CHECK(find(list, "stub-menu-setting")->state == AddonActionsState::kNeedsSetting);
    REQUIRE(find(list, "stub-menu-crashed"));
    CHECK(find(list, "stub-menu-crashed")->state == AddonActionsState::kCrashed);
    CHECK_FALSE(find(list, "stub-menu-saved"));
    a = find(list, "stub-menu-dev");
    REQUIRE(a);
    CHECK(a->dev);
    CHECK(a->state == AddonActionsState::kReady);
    CHECK(a->name == "Dev stub");
    CHECK(list.back().id == "stub-menu-dev");  // after the installed ones

    // A setting saved, or the add-on asking for more than was allowed, changes its state at once.
    rig.host.SettingsSaved("stub-menu-setting", ParseJson(R"({"key":"abc"})"));
    RewriteFile(folder / "addon.json", R"("scopes":["clip_read")", R"("scopes":["control","clip_read")");
    list = rig.host.ClipActions();
    CHECK(find(list, "stub-menu-setting")->state == AddonActionsState::kReady);
    CHECK(find(list, "stub-menu-dev")->state == AddonActionsState::kNotAllowed);

    rig.on = false;  // the Developer switch off: its add-ons aren't offered
    CHECK_FALSE(find(rig.host.ClipActions(), "stub-menu-dev"));

    for (const char* id : ids) fs::remove_all(fs::path(AddonsRoot()) / id);
}

// The Add-ons page: every add-on with where it stands; its switch only turns an allowed one on or off.
TEST_CASE("addons host: the list shows each add-on's state and its switch never allows anything") {
    const DevCleanup dev;
    const char*      ids[] = {"stub-list-ready", "stub-list-new", "stub-list-setting", "stub-list-crashed"};
    const InstalledAddon ready = InstallStub("stub-list-ready", "exit\n");  // no clip action: listed all the same
    InstallStub("stub-list-new", "exit\n", false, kClipTools);
    const InstalledAddon setting = InstallStub(
        "stub-list-setting", "exit\n", false,
        std::string(kClipTools) + R"(,"settings":[{"id":"key","type":"text","title":"API key","required":true}],)"
                                  R"("l10n":{"pt":{"settings":{"key":{"title":"Chave"}}}})");
    const InstalledAddon crashed = InstallStub("stub-list-crashed", "exit\n", false, kClipTools);
    const fs::path       folder  = DevFolder("stub-list-dev", "exit\n");

    DevRig      rig;  // language pt-BR
    std::string error;
    for (const InstalledAddon* a : {&ready, &setting, &crashed}) REQUIRE(ApproveAddon(*a, error));
    std::vector<AddonApproval> approvals = LoadAddonApprovals();
    for (AddonApproval& a : approvals)
        if (a.id == "stub-list-crashed") a.disabled = true;
    REQUIRE(SaveAddonApprovals(approvals));
    rig.host.Scan();
    AddonManifest m;
    REQUIRE_MESSAGE(rig.host.LinkDev(folder.wstring(), m, error), error);

    const auto find = [](const std::vector<AddonListing>& list, const std::string& id) -> const AddonListing* {
        for (const AddonListing& a : list)
            if (a.manifest.id == id) return &a;
        return nullptr;
    };
    std::vector<AddonListing> list = rig.host.List();
    REQUIRE(find(list, "stub-list-ready"));
    CHECK(find(list, "stub-list-ready")->state == AddonListState::kReady);
    CHECK_FALSE(find(list, "stub-list-ready")->dev);
    CHECK(find(list, "stub-list-new")->state == AddonListState::kNotAllowed);
    const AddonListing* a = find(list, "stub-list-setting");
    REQUIRE(a);
    CHECK(a->state == AddonListState::kNeedsSetting);
    CHECK(a->missing_setting == "Chave");  // in Ombra's language, as the page shows it
    REQUIRE(a->manifest.settings.size() == 1);
    CHECK(a->manifest.settings[0].title == "Chave");
    CHECK(find(list, "stub-list-crashed")->state == AddonListState::kCrashed);
    a = find(list, "stub-list-dev");
    REQUIRE(a);
    CHECK(a->dev);
    CHECK(a->dev_folder == folder.wstring());
    CHECK(a->state == AddonListState::kReady);
    CHECK(list.back().manifest.id == "stub-list-dev");

    // Off by its switch: refused as off, the clip menu shows it off, and on brings it back.
    REQUIRE_MESSAGE(rig.host.SetEnabled("stub-list-setting", false, error), error);
    CHECK(find(rig.host.List(), "stub-list-setting")->state == AddonListState::kTurnedOff);
    for (const AddonClipActions& c : rig.host.ClipActions())
        if (c.id == "stub-list-setting") CHECK(c.state == AddonActionsState::kOff);
    for (const AddonApproval& ap : LoadAddonApprovals())
        if (ap.id == "stub-list-setting")
            CHECK(std::string(AddonApprovalProblem(setting.manifest, &ap)) == "this add-on is turned off");
    REQUIRE(rig.host.SetEnabled("stub-list-setting", true, error));
    CHECK(find(rig.host.List(), "stub-list-setting")->state == AddonListState::kNeedsSetting);

    // On undoes a turn-off after crashing; off and on again leaves the approval as it was.
    REQUIRE(rig.host.SetEnabled("stub-list-crashed", true, error));
    CHECK(find(rig.host.List(), "stub-list-crashed")->state == AddonListState::kReady);
    for (const AddonApproval& ap : LoadAddonApprovals())
        if (ap.id == "stub-list-crashed") CHECK_FALSE((ap.disabled || ap.off));

    // Never a way to allow an add-on.
    CHECK_FALSE(rig.host.SetEnabled("stub-list-new", true, error));
    CHECK(error == "this add-on hasn't been allowed yet");
    CHECK(find(rig.host.List(), "stub-list-new")->state == AddonListState::kNotAllowed);

    // A linked folder that lost its manifest is listed broken, with why, and left out of the menu.
    fs::remove(folder / "addon.json");
    list = rig.host.List();
    a    = find(list, "stub-list-dev");
    REQUIRE(a);
    CHECK(a->state == AddonListState::kBroken);
    CHECK_FALSE(a->error.empty());
    for (const AddonClipActions& c : rig.host.ClipActions()) CHECK(c.id != "stub-list-dev");

    rig.on = false;  // the Developer switch off: its links aren't listed
    CHECK_FALSE(find(rig.host.List(), "stub-list-dev"));

    // A broken link is unlinked by its id alone, the switch off or not.
    REQUIRE_MESSAGE(rig.host.UnlinkDev("stub-list-dev", error), error);
    CHECK(LoadAddonDevLinks().empty());
    rig.on = true;
    CHECK_FALSE(find(rig.host.List(), "stub-list-dev"));

    for (const char* id : ids) fs::remove_all(fs::path(AddonsRoot()) / id);
}

// An Ombra that dropped the API version an add-on is made for: the add-on stays, and only an update helps.
TEST_CASE("addons host: an outdated add-on stays listed, starts and installs nowhere, and takes an update") {
    const DevCleanup       dev;
    const ContainerCleanup cleanup{"stub-old"};
    const std::wstring     clip   = AClip(L"addons-outdated.mp4");
    const InstalledAddon   addon  = InstallStub("stub-old", "exit\n", false, kClipTools);
    const fs::path         linked = DevFolder("stub-old-dev", "exit\n");
    const fs::path         folder = DevFolder("stub-old", "exit\n");  // its next version
    RewriteFile(folder / "addon.json", "0.1.0", "1.1.0");

    DevRig      rig;  // clears the approvals
    std::string error;
    REQUIRE_MESSAGE(ApproveAddon(addon, error), error);
    std::vector<AddonApproval> approvals = LoadAddonApprovals();
    for (AddonApproval& a : approvals)
        if (a.id == "stub-old") a.link = "github.com/someone/stub-old";
    REQUIRE(SaveAddonApprovals(approvals));
    AddonManifest m;
    REQUIRE_MESSAGE(rig.host.LinkDev(linked.wstring(), m, error), error);  // linked before Ombra moved on
    AddonPlatform later = ThisAddonPlatform();
    later.api_max = later.api_min = 2;
    rig.host.SetPlatform(later);
    rig.host.Scan();

    const auto state = [&](const std::string& id) -> std::optional<AddonListState> {
        for (const AddonListing& a : rig.host.List())
            if (a.manifest.id == id) return a.state;
        return std::nullopt;
    };
    CHECK(state("stub-old") == AddonListState::kOutdated);
    CHECK(state("stub-old-dev") == AddonListState::kOutdated);
    const std::string dev_error = "addon.json: \"api\" is 1, and the oldest this Ombra runs is 2";
    for (const AddonListing& a : rig.host.List()) {
        if (a.manifest.id == "stub-old") CHECK(a.link == "github.com/someone/stub-old");  // where its update comes from
        CHECK(a.error == (a.dev ? dev_error : std::string()));
    }
    int in_menu = 0;
    for (const AddonClipActions& c : rig.host.ClipActions())
        if (c.id == "stub-old" || c.id == "stub-old-dev") {
            ++in_menu;
            CHECK(c.state == AddonActionsState::kOutdated);
        }
    CHECK(in_menu == 2);

    CHECK_FALSE(rig.host.RunClipAction("stub-old", "blur", clip, error));
    CHECK(error == kAddonOutdatedError);
    CHECK_FALSE(rig.host.RunClipAction("stub-old-dev", "blur", clip, error));
    CHECK(error == dev_error);
    CHECK(rig.host.Running() == 0);
    CHECK_FALSE(rig.host.LinkDev(linked.wstring(), m, error));
    CHECK(error == dev_error);
    CHECK_FALSE(rig.host.OfferInstall(folder.wstring(), error));
    CHECK(error == kAddonOutdatedError);
    CHECK((!fs::exists(AddonStagingRoot()) || fs::is_empty(AddonStagingRoot())));

    // Its author moved it to the API version this Ombra speaks.
    RewriteFile(folder / "addon.json", "\"api\":1", "\"api\":2");
    const std::optional<AddonInstallOffer> offer = rig.host.OfferInstall(folder.wstring(), error);
    REQUIRE_MESSAGE(offer, error);
    CHECK(offer->replaces);
    std::string id;
    REQUIRE_MESSAGE(rig.host.Install(offer->token, id, error), error);
    CHECK(id == "stub-old");
    CHECK(state("stub-old") == AddonListState::kReady);
    REQUIRE_MESSAGE(rig.host.Uninstall("stub-old", error), error);
}

TEST_CASE("addons dev: a folder made for a newer API version says which, and which this Ombra runs") {
    const DevCleanup       dev;
    const ContainerCleanup cleanup{"stub-dev-ahead"};
    const std::wstring     clip   = AClip(L"addons-dev-ahead.mp4");
    const fs::path         folder = DevFolder("stub-dev-ahead", "exit\n");
    DevRig        rig;
    AddonManifest m;
    std::string   error;
    REQUIRE_MESSAGE(rig.host.LinkDev(folder.wstring(), m, error), error);
    const auto refused = [&](const std::string& why) {
        CAPTURE(why);
        CHECK_FALSE(rig.host.LinkDev(folder.wstring(), m, error));
        CHECK(error == why);
        CHECK_FALSE(rig.host.RunClipAction("stub-dev-ahead", "blur", clip, error));
        CHECK(error == why);
        const std::optional<AddonDevRecord> rec = rig.host.DevRecord("stub-dev-ahead");
        REQUIRE(rec);
        CHECK(rec->error == why);
        bool listed = false;
        for (const AddonListing& a : rig.host.List()) {
            if (a.manifest.id != "stub-dev-ahead") continue;
            listed = true;
            CHECK(a.state == AddonListState::kBroken);
            CHECK(a.error == why);
        }
        CHECK(listed);
    };
    RewriteFile(folder / "addon.json", "\"api\":1", "\"api\":2000");
    refused("addon.json: \"api\" is 2000, and the newest this Ombra runs is " + std::to_string(ThisAddonPlatform().api_max));
    // Its "min_ombra" says more: which Ombra to get.
    RewriteFile(folder / "addon.json", "\"api\":2000", "\"api\":2000,\"min_ombra\":\"99.0.0\"");
    refused("it needs Ombra 99.0.0 or newer");
}

TEST_CASE("addons host: an add-on that needs a newer Ombra stays listed, starts nowhere, and gives way to one that runs") {
    const DevCleanup       dev;
    const ContainerCleanup cleanup{"stub-ahead"};
    const std::wstring     clip   = AClip(L"addons-ahead.mp4");
    const InstalledAddon   addon  = InstallStub("stub-ahead", "exit\n", false, kClipTools);
    const fs::path         folder = DevFolder("stub-ahead", "exit\n");
    RewriteFile(folder / "addon.json", "0.1.0", "0.0.9");

    DevRig      rig;  // clears the approvals
    std::string error;
    REQUIRE_MESSAGE(ApproveAddon(addon, error), error);
    std::vector<AddonApproval> approvals = LoadAddonApprovals();
    for (AddonApproval& a : approvals)
        if (a.id == "stub-ahead") a.link = "github.com/someone/stub-ahead";
    REQUIRE(SaveAddonApprovals(approvals));
    RewriteFile(fs::path(addon.dir) / "addon.json", "\"api\":1", "\"api\":1,\"min_ombra\":\"99.0.0\"");
    rig.host.Scan();

    const auto listed = [&]() -> std::optional<AddonListing> {
        for (const AddonListing& a : rig.host.List())
            if (a.manifest.id == "stub-ahead") return a;
        return std::nullopt;
    };
    REQUIRE(listed());
    CHECK(listed()->state == AddonListState::kTooNew);
    CHECK(listed()->link == "github.com/someone/stub-ahead");
    for (const AddonClipActions& c : rig.host.ClipActions()) CHECK(c.id != "stub-ahead");
    CHECK_FALSE(rig.host.RunClipAction("stub-ahead", "blur", clip, error));
    CHECK(error == AddonTooNew(1, AddonVersion{99, 0, 0}, ThisAddonPlatform()));
    CHECK(rig.host.Running() == 0);

    // A lower version that runs replaces it, asked about like a new install.
    const std::optional<AddonInstallOffer> offer = rig.host.OfferInstall(folder.wstring(), error);
    REQUIRE_MESSAGE(offer, error);
    CHECK_FALSE(offer->replaces);
    std::string id;
    REQUIRE_MESSAGE(rig.host.Install(offer->token, id, error), error);
    REQUIRE(listed());
    CHECK(listed()->state == AddonListState::kReady);
    CHECK(listed()->manifest.version == AddonVersion{0, 0, 9});
    CHECK_FALSE(fs::exists(addon.dir));
    REQUIRE_MESSAGE(rig.host.Uninstall("stub-ahead", error), error);
    CHECK_FALSE(listed());
}

TEST_CASE("addons dev: the copy follows a linked file, skips a linked folder and clears the last one") {
    const DevCleanup dev;
    const fs::path   src  = fs::path(Instance().data_dir) / "dev-src" / "links";
    const fs::path   out  = fs::path(Instance().data_dir) / "dev-src" / "links-target";
    const fs::path   slot = AddonDevSlot("stub-links");
    fs::create_directories(src / "sub");
    fs::create_directories(out / "deep");
    WriteText(src / "sub" / "plain.txt", "plain");
    WriteText(out / "entry.txt", "linked file");
    WriteText(out / "deep" / "x.txt", "outside");
    const bool file_link =
        CreateSymbolicLinkW((src / "entry.txt").c_str(), (out / "entry.txt").c_str(), SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE);
    // A junction: no privilege needed, unlike a symlink.
    std::wstring cmd = L"cmd.exe /c mklink /J \"" + (src / "outside").wstring() + L"\" \"" + (out / "deep").wstring() + L"\"";
    STARTUPINFOW        si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    REQUIRE(CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi));
    WaitForSingleObject(pi.hProcess, 10000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    REQUIRE(fs::exists(src / "outside" / "x.txt"));
    if (!file_link) MESSAGE("file symlinks need Developer Mode here: a linked file isn't checked");

    // A last run's copy with something the new one doesn't have.
    for (int i = 0; i < 50; ++i) WriteText(slot / ("stale" + std::to_string(i) + ".dll"), "old");
    std::string error;
    // An install takes no link at all: the add-on would read what it points to.
    const fs::path staged = fs::path(Instance().data_dir) / "dev-src" / "links-staged";
    CHECK_FALSE(CopyAddonFolder(src.wstring(), staged.wstring(), AddonFolderSource::kInstall, error));
    CHECK(error == std::string(file_link ? "entry.txt" : "outside") +
                       " is a link to something else: an add-on's folder can only hold its own files");
    fs::remove_all(staged);
    REQUIRE_MESSAGE(CopyAddonFolder(src.wstring(), slot.wstring(), AddonFolderSource::kDeveloper, error), error);
    CHECK(fs::exists(slot / "sub" / "plain.txt"));
    CHECK_FALSE(fs::exists(slot / "stale0.dll"));
    CHECK(std::distance(fs::directory_iterator(slot), fs::directory_iterator()) == (file_link ? 2 : 1));
    if (file_link) {
        CHECK_FALSE(fs::is_symlink(slot / "entry.txt"));
        std::ifstream     in(slot / "entry.txt", std::ios::binary);
        const std::string copied((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        CHECK(copied == "linked file");
    }
    CHECK_FALSE(fs::exists(slot / "outside"));

    fs::remove(out / "entry.txt");  // a link to nothing fails the copy, naming it
    if (file_link) {
        CHECK_FALSE(CopyAddonFolder(src.wstring(), slot.wstring(), AddonFolderSource::kDeveloper, error));
        CHECK(error == "entry.txt is a link to a file that can't be found");
    }
    fs::remove(src / "outside");  // the junction, not what it points to
    fs::remove_all(out);
}

TEST_CASE("addons dev: a developer's add-on may say hello after the deadline an app has") {
    const DevCleanup       dev;
    const ContainerCleanup cleanup{"stub-dev-late"};
    const std::wstring     clip   = AClip(L"addons-dev-late.mp4");
    const fs::path         folder = DevFolder("stub-dev-late", "hello-late\n" + std::to_string(kHelloTimeoutMs + 1500) + "\n");
    DevRig rig;
    AddonManifest m;
    std::string   error;
    REQUIRE_MESSAGE(rig.host.LinkDev(folder.wstring(), m, error), error);
    REQUIRE_MESSAGE(rig.host.RunClipAction("stub-dev-late", "blur", clip, error), error);
    const AddonDevRecord rec = WaitDevEnd(rig.host, "stub-dev-late");
    CHECK(rec.exit_code == 0);  // 4: the connection was closed before the hello
    CHECK(rig.host.Running() == 0);
}

namespace {

// Whether the add-on's AppContainer profile exists (creating it says so; one made here is removed).
bool ContainerExists(const std::string& id) {
    PSID          sid = nullptr;
    const HRESULT hr  = CreateAppContainerProfile(AddonContainerName(id).c_str(), L"test", L"test", nullptr, 0, &sid);
    if (sid) FreeSid(sid);
    if (SUCCEEDED(hr)) DeleteAddonContainer(id);
    return hr == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS);
}

std::optional<AddonInstallOffer> Offer(AddonHost& host, const fs::path& folder) {
    std::string                      error;
    std::optional<AddonInstallOffer> offer = host.OfferInstall(folder.wstring(), error);
    INFO(error);
    REQUIRE(offer);
    return offer;
}

}  // namespace

// The download runs in a child (this binary, as `addon-fetch`), from a local catalog naming local zips.
TEST_CASE("addons install: from the catalog, only the zip its hash names and only what it lists") {
    const DevCleanup       dev;
    const ContainerCleanup cleanup{"stub-cat"};
    const fs::path         folder = DevFolder("stub-cat", "hello\n");
    const fs::path         id_dir = fs::path(AddonsRoot()) / "stub-cat";
    const fs::path         src    = fs::path(Instance().data_dir) / "catalog-src";
    fs::remove_all(id_dir);
    fs::remove_all(src);
    fs::remove(AddonCatalogCachePath());
    fs::create_directories(src);

    // As a release zip usually is: one top folder.
    ZipWriter zip;
    for (const fs::directory_entry& e : fs::recursive_directory_iterator(folder)) {
        if (!e.is_regular_file()) continue;
        std::ifstream in(e.path(), std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        zip.Add("stub-cat/" + fs::relative(e.path(), folder).generic_string(), bytes);
    }
    zip.Finish();
    REQUIRE(zip.Write((src / "stub-cat.zip").wstring()));
    const std::string sha  = Sha256Hex(zip.Bytes());
    const std::string size = std::to_string(zip.Bytes().size());
    const std::string url  = NarrowUtf8((src / "stub-cat.zip").wstring());
    const auto entry = [&](const std::string& id, const std::string& version, const std::string& hash) {
        JsonValue e = JsonValue::MakeObject();
        e.Set("id", JsonValue::MakeStr(id));
        e.Set("version", JsonValue::MakeStr(version));
        e.Set("api", JsonValue::MakeNum(1));
        e.Set("type", JsonValue::MakeStr("addon"));
        e.Set("url", JsonValue::MakeStr(url));
        e.Set("size", JsonValue::MakeNum(std::stod(size)));
        e.Set("sha256", JsonValue::MakeStr(hash));
        return e;
    };
    JsonValue list = JsonValue::MakeArray();
    list.arr.push_back(entry("stub-cat", "0.1.0", sha));
    list.arr.push_back(entry("stub-cat", "0.2.0", std::string(64, '0')));  // the zip isn't this one
    list.arr.push_back(entry("other-id", "1.0.0", sha));                   // the zip is stub-cat
    JsonValue catalog = JsonValue::MakeObject();
    catalog.Set("catalog", JsonValue::MakeNum(1));
    catalog.Set("addons", std::move(list));
    {
        std::ofstream out(src / "catalog.json", std::ios::binary);
        WriteJson(out, catalog);
    }
    const std::wstring source = (src / "catalog.json").wstring();
    SetEnvironmentVariableW(L"OMBRA_ADDON_CATALOG", source.c_str());
    struct EnvReset {
        ~EnvReset() { SetEnvironmentVariableW(L"OMBRA_ADDON_CATALOG", nullptr); }
    } env_reset;

    DevRig rig;
    rig.host.Scan();
    AddonCatalogService catalogs(rig.host);
    CHECK_FALSE(catalogs.List(false).catalog);  // nothing fetched yet
    AddonCatalogService::Listing listing = catalogs.List(true);
    INFO(listing.fetch.error);
    REQUIRE(listing.fetch.ok);
    REQUIRE(listing.catalog);
    CHECK(listing.catalog->entries.size() == 3);
    CHECK(listing.fetched_unix > 0);

    std::string error, id;
    CHECK_FALSE(catalogs.Offer("stub-cat", "0.2.0", {}, error));
    CHECK(error == "the download doesn't match the catalog's checksum");
    CHECK_FALSE(catalogs.Offer("other-id", "1.0.0", {}, error));
    CHECK(error == "the download is stub-cat 0.1.0, not what the catalog lists");
    CHECK_FALSE(catalogs.Offer("stub-cat", "9.0.0", {}, error));
    CHECK(error == "the catalog no longer lists that add-on: refresh it");
    CHECK((!fs::exists(AddonStagingRoot()) || fs::is_empty(AddonStagingRoot())));  // no download left

    std::optional<AddonInstallOffer> offer = catalogs.Offer("stub-cat", "0.1.0", {}, error);
    INFO(error);
    REQUIRE(offer);
    CHECK(offer->manifest.id == "stub-cat");
    REQUIRE_MESSAGE(rig.host.Install(offer->token, id, error), error);
    CHECK(fs::exists(id_dir / "0.1.0" / "stub.exe"));
    std::vector<AddonApproval> approvals = LoadAddonApprovals();
    REQUIRE(approvals.size() == 1);
    CHECK(approvals[0].source == NarrowUtf8(source));
    CHECK_FALSE(catalogs.Offer("stub-cat", "0.1.0", {}, error));  // refused before downloading
    CHECK(error == "version 0.1.0 is already installed");
    for (const fs::directory_entry& e : fs::directory_iterator(AddonStagingRoot()))
        CHECK_MESSAGE(false, "left in staging: " << e.path().string());

    // A catalog that isn't there is "missing", and the last good copy stays.
    fs::remove(src / "catalog.json");
    listing = catalogs.List(true);
    CHECK_FALSE(listing.fetch.ok);
    CHECK(listing.fetch.missing);
    CHECK(listing.catalog);
    // Once stopped (engine exit), nothing more is fetched.
    catalogs.Stop();
    CHECK(catalogs.List(true).fetch.error == "stopped");

    REQUIRE_MESSAGE(rig.host.Uninstall("stub-cat", error), error);
    fs::remove_all(src);
    fs::remove(AddonCatalogCachePath());
}

TEST_CASE("addons catalog: its pictures are fetched once, checked, and dropped when no entry names them") {
    const fs::path src = fs::path(Instance().data_dir) / "icons-src";
    const fs::path kept = fs::path(Instance().data_dir) / "addon-icons";
    fs::remove_all(src);
    fs::remove_all(kept);
    fs::create_directories(src);
    const auto png = [](uint32_t side, char fill) {
        std::string s("\x89PNG\r\n\x1a\n\0\0\0\rIHDR", 16);
        for (int n = 0; n < 2; ++n)
            for (int shift = 24; shift >= 0; shift -= 8) s += static_cast<char>(side >> shift);
        return s + std::string(60, fill);
    };
    const std::string good = png(64, 'a'), next = png(64, 'b'), large = png(kAddonIconMaxPx + 1, 'c');
    WriteText(src / "good.png", good);
    WriteText(src / "next.png", next);
    WriteText(src / "large.png", large);
    const auto entry = [&](const std::string& id, const char* file, const std::string& bytes) {
        JsonValue icon = JsonValue::MakeObject();
        icon.Set("url", JsonValue::MakeStr(NarrowUtf8((src / file).wstring())));
        icon.Set("sha256", JsonValue::MakeStr(Sha256Hex(bytes)));
        JsonValue e = JsonValue::MakeObject();
        e.Set("id", JsonValue::MakeStr(id));
        e.Set("version", JsonValue::MakeStr("1.0.0"));
        e.Set("api", JsonValue::MakeNum(1));
        e.Set("type", JsonValue::MakeStr("addon"));
        e.Set("url", JsonValue::MakeStr("https://example.com/a.zip"));
        e.Set("size", JsonValue::MakeNum(1));
        e.Set("sha256", JsonValue::MakeStr(std::string(64, '0')));
        e.Set("icon", std::move(icon));
        return e;
    };
    const auto publish = [&](std::vector<JsonValue> entries) {
        JsonValue list = JsonValue::MakeArray();
        list.arr = std::move(entries);
        JsonValue catalog = JsonValue::MakeObject();
        catalog.Set("catalog", JsonValue::MakeNum(1));
        catalog.Set("addons", std::move(list));
        std::ofstream out(src / "catalog.json", std::ios::binary);
        WriteJson(out, catalog);
    };
    const auto files = [&] {
        std::set<std::string> names;
        std::error_code       ec;
        for (const fs::directory_entry& f : fs::directory_iterator(kept, ec)) names.insert(f.path().filename().string());
        return names;
    };
    SetEnvironmentVariableW(L"OMBRA_ADDON_CATALOG", (src / "catalog.json").wstring().c_str());
    struct EnvReset {
        ~EnvReset() { SetEnvironmentVariableW(L"OMBRA_ADDON_CATALOG", nullptr); }
    } env_reset;

    DevRig              rig;
    AddonCatalogService catalogs(rig.host);
    // One whose file isn't what the catalog says, one past the limits, one that isn't there: the
    // good one after them still comes.
    publish({entry("wrong", "good.png", next), entry("large", "large.png", large), entry("gone", "gone.png", good),
             entry("good", "good.png", good)});
    REQUIRE(catalogs.List(true).fetch.ok);
    CHECK(files().empty());  // the listing never waits for pictures
    catalogs.FetchIcons();
    CHECK(files() == std::set<std::string>{Sha256Hex(good) + ".png"});
    const std::optional<AddonCatalog> cached = LoadCachedAddonCatalog(nullptr);
    REQUIRE(cached);
    CHECK(fs::path(AddonCatalogIconPath(cached->entries[3])).filename().string() == Sha256Hex(good) + ".png");

    // Kept, not fetched again: its source can be gone.
    fs::remove(src / "good.png");
    catalogs.FetchIcons();
    CHECK(files() == std::set<std::string>{Sha256Hex(good) + ".png"});

    // Another picture for it replaces the old one, once the catalog says so.
    publish({entry("good", "next.png", next)});
    REQUIRE(catalogs.List(true).fetch.ok);
    catalogs.FetchIcons();
    CHECK(files() == std::set<std::string>{Sha256Hex(next) + ".png"});

    fs::remove_all(src);
    fs::remove_all(kept);
    fs::remove(AddonCatalogCachePath());
}

TEST_CASE("addons updates: only a confined catalog add-on's old enough update installs by itself") {
    AddonApproval a;
    a.id     = "x";
    a.source = NarrowUtf8(AddonCatalogSource());
    a.access = AddonAccess::kConfined;
    AddonCatalogEntry e;
    const int64_t now  = 2'000'000'000;
    e.published_unix   = now - kAddonAutoUpdateAgeS;
    CHECK(AddonAutoUpdateRefusal(a, true, e, now) == nullptr);
    e.published_unix = now - kAddonAutoUpdateAgeS + 60;
    CHECK(std::string(AddonAutoUpdateRefusal(a, true, e, now)) == "it was published less than 3 days ago");
    e.published_unix = 0;
    CHECK(std::string(AddonAutoUpdateRefusal(a, true, e, now)) == "the catalog doesn't say when it was published");
    e.published_unix = now - kAddonAutoUpdateAgeS;

    // The global switch off stops every add-on; on, an add-on's own off leaves it out.
    CHECK(std::string(AddonAutoUpdateRefusal(a, false, e, now)) == "automatic updates are off");
    a.updates = false;
    CHECK(std::string(AddonAutoUpdateRefusal(a, true, e, now)) == "its automatic updates are off");
    CHECK(std::string(AddonAutoUpdateRefusal(a, false, e, now)) == "automatic updates are off");
    a.updates = true;

    a.access = AddonAccess::kFull;
    CHECK(std::string(AddonAutoUpdateRefusal(a, true, e, now)) == "it has full access");
    a.access   = AddonAccess::kConfined;
    a.disabled = true;
    CHECK(std::string(AddonAutoUpdateRefusal(a, true, e, now)) == "it was turned off after crashing");
    a.disabled = false;
    a.source   = "C:\\somewhere";  // a folder install
    CHECK(std::string(AddonAutoUpdateRefusal(a, true, e, now)) == "it isn't from the catalog");
    a.source = NarrowUtf8(AddonCatalogSource());
    a.dev    = true;
    CHECK(std::string(AddonAutoUpdateRefusal(a, true, e, now)) == "it isn't from the catalog");
}

TEST_CASE("addons updates: the check installs what may, waits while it runs and leaves more access to the user") {
    const DevCleanup       dev;
    const ContainerCleanup cleanup{"stub-upd"};
    const std::wstring     clip   = AClip(L"addons-updates.mp4");
    const fs::path         folder = DevFolder("stub-upd", "wait\n");
    const fs::path         id_dir = fs::path(AddonsRoot()) / "stub-upd";
    const fs::path         src    = fs::path(Instance().data_dir) / "catalog-upd";
    fs::remove_all(id_dir);
    fs::remove_all(src);
    fs::remove(AddonCatalogCachePath());
    fs::create_directories(src);

    struct Release {
        std::string version, published, sha;
        uint64_t    size = 0;
    };
    std::vector<Release> releases;
    // Zips the folder as it is now as `version`, and lists every release so far.
    const auto publish = [&](const std::string& version, const std::string& published) {
        ZipWriter zip;
        for (const fs::directory_entry& e : fs::recursive_directory_iterator(folder)) {
            if (!e.is_regular_file()) continue;
            std::ifstream     in(e.path(), std::ios::binary);
            const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            zip.Add("stub-upd/" + fs::relative(e.path(), folder).generic_string(), bytes);
        }
        zip.Finish();
        REQUIRE(zip.Write((src / (version + ".zip")).wstring()));
        releases.push_back({version, published, Sha256Hex(zip.Bytes()), zip.Bytes().size()});
        JsonValue list = JsonValue::MakeArray();
        for (const Release& r : releases) {
            JsonValue e = JsonValue::MakeObject();
            e.Set("id", JsonValue::MakeStr("stub-upd"));
            e.Set("version", JsonValue::MakeStr(r.version));
            e.Set("api", JsonValue::MakeNum(1));
            e.Set("type", JsonValue::MakeStr("addon"));
            e.Set("url", JsonValue::MakeStr(NarrowUtf8((src / (r.version + ".zip")).wstring())));
            e.Set("size", JsonValue::MakeNum(static_cast<double>(r.size)));
            e.Set("sha256", JsonValue::MakeStr(r.sha));
            if (!r.published.empty()) e.Set("published", JsonValue::MakeStr(r.published));
            list.arr.push_back(std::move(e));
        }
        JsonValue catalog = JsonValue::MakeObject();
        catalog.Set("catalog", JsonValue::MakeNum(1));
        catalog.Set("addons", std::move(list));
        std::ofstream out(src / "catalog.json", std::ios::binary);
        WriteJson(out, catalog);
    };
    const auto days_ago = [](int days) {
        const std::time_t t = std::time(nullptr) - static_cast<std::time_t>(days) * 24 * 3600;
        std::tm           utc{};
        gmtime_s(&utc, &t);
        char text[32];
        std::strftime(text, sizeof text, "%Y-%m-%dT%H:%M:%SZ", &utc);
        return std::string(text);
    };
    const auto installed_version = [&] {
        std::string v;
        for (const fs::directory_entry& e : fs::directory_iterator(id_dir))
            if (e.is_directory()) v = e.path().filename().string();
        return v;
    };
    const auto staging_empty = [] { return !fs::exists(AddonStagingRoot()) || fs::is_empty(AddonStagingRoot()); };

    publish("0.1.0", days_ago(30));
    const std::wstring source = (src / "catalog.json").wstring();
    SetEnvironmentVariableW(L"OMBRA_ADDON_CATALOG", source.c_str());
    struct EnvReset {
        ~EnvReset() { SetEnvironmentVariableW(L"OMBRA_ADDON_CATALOG", nullptr); }
    } env_reset;

    DevRig rig;
    rig.host.Scan();
    AddonCatalogService catalogs(rig.host);
    // Nothing from the catalog installed: nothing is fetched.
    AddonCatalogService::UpdateCheck check = catalogs.CheckUpdates(true);
    CHECK(check.fetch.ok);
    CHECK_FALSE(fs::exists(AddonCatalogCachePath()));

    std::string error, id;
    REQUIRE(catalogs.List(true).fetch.ok);
    std::optional<AddonInstallOffer> offer = catalogs.Offer("stub-upd", "0.1.0", {}, error);
    INFO(error);
    REQUIRE(offer);
    REQUIRE_MESSAGE(rig.host.Install(offer->token, id, error), error);
    CHECK_FALSE(rig.host.SetUpdates("nobody", true, error));
    CHECK(error == "that add-on isn't installed");

    // Out a day: listed as newer, not installed.
    RewriteFile(folder / "addon.json", R"("version":"0.1.0")", R"("version":"0.2.0")");
    publish("0.2.0", days_ago(1));
    check = catalogs.CheckUpdates(true);
    CHECK(check.fetch.ok);
    CHECK(check.installed.empty());
    CHECK(catalogs.NewerInCatalog("stub-upd", *ParseAddonVersion("0.1.0")).version == "0.2.0");
    CHECK(installed_version() == "0.1.0");

    // Out 4 days, but the add-on's own off, then the global switch off, keep it waiting.
    releases.pop_back();
    publish("0.2.0", days_ago(4));
    REQUIRE_MESSAGE(rig.host.SetUpdates("stub-upd", false, error), error);
    CHECK_FALSE(LoadAddonApprovals().at(0).updates);
    CHECK(catalogs.CheckUpdates(true).installed.empty());
    REQUIRE_MESSAGE(rig.host.SetUpdates("stub-upd", true, error), error);
    CHECK(catalogs.CheckUpdates(false).installed.empty());
    CHECK(installed_version() == "0.1.0");

    // Running: not even downloaded; the next check installs it, keeping the switch and the pick.
    REQUIRE_MESSAGE(rig.host.RunClipAction("stub-upd", "blur", clip, error), error);
    CHECK(catalogs.CheckUpdates(true).installed.empty());
    CHECK(staging_empty());
    REQUIRE(rig.host.Cancel("stub-upd"));
    REQUIRE(rig.End(0));
    REQUIRE_MESSAGE(rig.host.SetEnabled("stub-upd", false, error), error);
    check = catalogs.CheckUpdates(true);
    REQUIRE(check.installed.size() == 1);
    CHECK(check.installed[0] == "stub-upd 0.2.0");
    CHECK(installed_version() == "0.2.0");
    std::vector<AddonApproval> approvals = LoadAddonApprovals();
    REQUIRE(approvals.size() == 1);
    CHECK(approvals[0].off);
    CHECK(approvals[0].updates);
    CHECK(approvals[0].source == NarrowUtf8(source));
    const std::vector<AddonListing> listed = rig.host.List();
    const auto mine = std::find_if(listed.begin(), listed.end(), [](const AddonListing& l) { return l.manifest.id == "stub-upd"; });
    REQUIRE(mine != listed.end());
    CHECK(mine->updates);
    CHECK(mine->source == NarrowUtf8(source));

    // So does one that would start by itself with a game.
    RewriteFile(folder / "addon.json", R"("version":"0.2.0")", R"("version":"0.2.5")");
    RewriteFile(folder / "addon.json", R"("triggers":["clip_action"])", R"("triggers":["clip_action","game"],"games":["*"])");
    publish("0.2.5", days_ago(5));
    CHECK(catalogs.CheckUpdates(true).installed.empty());
    CHECK(installed_version() == "0.2.0");
    RewriteFile(folder / "addon.json", R"("triggers":["clip_action","game"],"games":["*"])", R"("triggers":["clip_action"])");
    RewriteFile(folder / "addon.json", R"("version":"0.2.5")", R"("version":"0.2.0")");

    // And one that would run for every saved clip, which its card then says.
    RewriteFile(folder / "addon.json", R"("version":"0.2.0")", R"("version":"0.2.6")");
    RewriteFile(folder / "addon.json", R"("triggers":["clip_action"])", R"("triggers":["clip_action","clip_saved"])");
    publish("0.2.6", days_ago(5));
    CHECK(catalogs.CheckUpdates(true).installed.empty());
    CHECK(installed_version() == "0.2.0");
    offer = catalogs.Offer("stub-upd", "0.2.6", {}, error);
    REQUIRE_MESSAGE(offer, error);
    CHECK(offer->new_on_save);
    CHECK(offer->new_scopes == 0);
    rig.host.DropOffer(offer->token);
    RewriteFile(folder / "addon.json", R"("triggers":["clip_action","clip_saved"])", R"("triggers":["clip_action"])");
    RewriteFile(folder / "addon.json", R"("version":"0.2.6")", R"("version":"0.2.0")");

    // Asking for more access waits for the user, leaving nothing downloaded; the user's Update installs it.
    RewriteFile(folder / "addon.json", R"("version":"0.2.0")", R"("version":"0.3.0")");
    RewriteFile(folder / "addon.json", R"("progress"])", R"("progress","control"])");
    publish("0.3.0", days_ago(5));
    CHECK(catalogs.CheckUpdates(true).installed.empty());
    CHECK(staging_empty());
    CHECK(installed_version() == "0.2.0");
    CHECK(catalogs.NewerInCatalog("stub-upd", *ParseAddonVersion("0.2.0")).version == "0.3.0");
    // For an Ombra too old to run it, it is only named.
    AddonPlatform older = ThisAddonPlatform();
    older.api_max       = 0;
    rig.host.SetPlatform(older);
    const AddonNewer waits = catalogs.NewerInCatalog("stub-upd", *ParseAddonVersion("0.2.0"));
    CHECK(waits.version.empty());
    CHECK(waits.blocked == "0.3.0");
    CHECK(waits.needs_ombra.empty());
    CHECK(catalogs.NewerInCatalog("stub-upd", *ParseAddonVersion("0.3.0")).blocked.empty());
    rig.host.SetPlatform(ThisAddonPlatform());
    offer = catalogs.Offer("stub-upd", "0.3.0", {}, error);
    REQUIRE(offer);
    CHECK(offer->new_scopes == static_cast<AddonScopes>(AddonScope::kControl));
    REQUIRE_MESSAGE(rig.host.Install(offer->token, id, error), error);
    CHECK(installed_version() == "0.3.0");
    CHECK(catalogs.NewerInCatalog("stub-upd", *ParseAddonVersion("0.3.0")).version.empty());

    // A lower version isn't offered, unless the installed one needs a newer Ombra.
    CHECK_FALSE(catalogs.Offer("stub-upd", "0.2.0", {}, error));
    CHECK(error == "a newer version (0.3.0) is installed");
    RewriteFile(id_dir / "0.3.0" / "addon.json", R"("api":1)", R"("api":1,"min_ombra":"99.0.0")");
    rig.host.Scan();
    offer = catalogs.Offer("stub-upd", "0.2.0", {}, error);
    REQUIRE_MESSAGE(offer, error);
    CHECK(offer->manifest.version == *ParseAddonVersion("0.2.0"));
    rig.host.DropOffer(offer->token);

    REQUIRE_MESSAGE(rig.host.Uninstall("stub-upd", error), error);
    fs::remove_all(src);
    fs::remove(AddonCatalogCachePath());
}

TEST_CASE("addons links: repo links, release zips and list links") {
    const auto repo = [](const std::string& link) {
        const std::optional<AddonRepo> r = ParseAddonRepoLink(link);
        return r ? r->owner + "/" + r->name : std::string("-");
    };
    CHECK(repo("github.com/alice/clip-tools") == "alice/clip-tools");
    CHECK(repo("https://www.github.com/alice/clip-tools/releases?x=1") == "alice/clip-tools");
    CHECK(repo("http://github.com/alice/clip-tools.git") == "alice/clip-tools");
    CHECK(repo("github.com/alice/clip-tools#readme") == "alice/clip-tools");
    CHECK(repo("github.com/alice") == "-");
    CHECK(repo("gitlab.com/alice/clip-tools") == "-");
    CHECK(repo("github.com/alice/..") == "-");
    CHECK(repo("github.com/al ice/x") == "-");
    CHECK(repo("github.com/alice/x\"y") == "-");
    CHECK(AddonRepoLinkText({"alice", "clip-tools"}) == "github.com/alice/clip-tools");

    const std::optional<AddonRepo> of =
        AddonRepoOfAssetUrl("https://github.com/alice/clip-tools/releases/download/v1.0.0/clip-tools.zip");
    REQUIRE(of);
    CHECK((*of == AddonRepo{"alice", "clip-tools"}));
    CHECK_FALSE(AddonRepoOfAssetUrl("https://example.com/alice/clip-tools/releases/download/v1/x.zip"));

    ReleaseInfo release;
    const auto  asset = [](const std::string& name) { return ReleaseAsset{name, "https://github.com/a/b/" + name, "", 1}; };
    const AddonRepo r{"alice", "clip-tools"};
    std::string     error;
    release.assets = {asset("notes.txt"), asset("anything.zip")};
    const ReleaseAsset* picked = PickAddonReleaseZip(release, r, {}, error);
    REQUIRE(picked);
    CHECK(picked->name == "anything.zip");  // the only zip
    release.assets = {asset("source.zip"), asset("clip-tools-1.0.0.zip")};
    picked = PickAddonReleaseZip(release, r, {}, error);
    REQUIRE(picked);
    CHECK(picked->name == "clip-tools-1.0.0.zip");  // named after the repo
    release.assets = {asset("source.zip"), asset("tools.zip")};
    CHECK_FALSE(PickAddonReleaseZip(release, r, {}, error));
    CHECK_FALSE(error.empty());
    picked = PickAddonReleaseZip(release, r, "tools", error);  // named after the add-on
    REQUIRE(picked);
    CHECK(picked->name == "tools.zip");
    release.assets = {asset("notes.txt")};
    CHECK_FALSE(PickAddonReleaseZip(release, r, {}, error));

    CHECK(IsAddonListLink("https://raw.githubusercontent.com/alice/lists/main/addons.json"));
    CHECK(IsAddonListLink("https://example.com/addons.json?x=1"));
    CHECK_FALSE(IsAddonListLink("github.com/alice/clip-tools"));

    // A list's own name and author; "access" is a hint only it may give, kept when it's a known one.
    const std::string list = R"({"catalog":1,"name":"Alice's picks","author":"Alice","addons":[)"
                             R"({"id":"a-one","version":"1.0.0","api":1,"type":"addon","url":"https://x/a.zip","size":1,)"
                             R"("sha256":")" + std::string(64, 'a') + R"(","access":"full"},)"
                             R"({"id":"a-two","version":"1.0.0","api":1,"type":"addon","url":"https://x/b.zip","size":1,)"
                             R"("sha256":")" + std::string(64, 'b') + R"(","access":"root"}]})";
    const std::optional<AddonCatalog> parsed = ParseAddonCatalog(list, error);
    INFO(error);
    REQUIRE(parsed);
    CHECK(parsed->name == "Alice's picks");
    CHECK(parsed->author == "Alice");
    REQUIRE(parsed->entries.size() == 2);
    CHECK(parsed->entries[0].access == "full");
    CHECK(parsed->entries[1].access.empty());
}

// GitHub is a local folder here (OMBRA_ADDON_GITHUB); the lookups and the download run in a child.
TEST_CASE("addons links: a repo's latest release installs, remembers its repo, and lists keep") {
    const DevCleanup       dev;
    const ContainerCleanup cleanup{"stub-link"};
    const fs::path         folder = DevFolder("stub-link", "hello\n");
    const fs::path         id_dir = fs::path(AddonsRoot()) / "stub-link";
    const fs::path         data   = Instance().data_dir;
    const fs::path         gh     = data / "github-stand-in";
    const auto             clean  = [&] {
        fs::remove_all(id_dir);
        fs::remove_all(gh);
        fs::remove_all(data / "addon-lists");
        fs::remove(data / "addon-lists.json");
        fs::remove(data / "addon-link-releases.json");
    };
    clean();
    fs::create_directories(gh / "alice" / "stub-link");
    fs::create_directories(gh / "bob");

    ZipWriter  zip;
    const auto pack = [&] {
        zip = ZipWriter();
        for (const fs::directory_entry& e : fs::recursive_directory_iterator(folder)) {
            if (!e.is_regular_file()) continue;
            std::ifstream in(e.path(), std::ios::binary);
            const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            zip.Add("stub-link/" + fs::relative(e.path(), folder).generic_string(), bytes);
        }
        zip.Finish();
        REQUIRE(zip.Write((gh / "alice" / "stub-link" / "stub-link.zip").wstring()));
    };
    pack();
    // GitHub gives each upload an id of its own, a replaced file included; an old one has no digest.
    int        upload  = 1;
    bool       digest  = true;
    const auto release = [&](const std::string& tag) {
        const std::string url = R"("browser_download_url":"https://github.com/alice/stub-link/releases/download/)" + tag;
        WriteText(gh / "alice" / "stub-link.json",
                  R"({"tag_name":")" + tag + R"(","assets":[{"name":"stub-link.zip","id":)" + std::to_string(upload) +
                      R"(,"size":)" + std::to_string(zip.Bytes().size()) +
                      (digest ? R"(,"digest":"sha256:)" + Sha256Hex(zip.Bytes()) + R"(",)" : std::string(",")) + url +
                      R"(/stub-link.zip"},{"name":"notes.txt","id":900,"size":5,"digest":"sha256:)" + Sha256Hex("notes") +
                      R"(",)" + url + R"(/notes.txt"}]})");
    };
    release("v0.1.0");
    SetEnvironmentVariableW(L"OMBRA_ADDON_GITHUB", gh.wstring().c_str());
    struct EnvReset {
        ~EnvReset() { SetEnvironmentVariableW(L"OMBRA_ADDON_GITHUB", nullptr); }
    } env_reset;

    DevRig rig;
    rig.host.Scan();
    AddonCatalogService catalogs(rig.host);
    std::string         error, id;
    CHECK_FALSE(catalogs.Link("github.com/nobody/thing", {}, error));
    CHECK(error == "github.com/nobody/thing can't be found: check the link (a private repo can't be read)");
    CHECK_FALSE(catalogs.Link("github.com/bob/thing", {}, error));
    CHECK(error == "github.com/bob/thing has no release yet (drafts and pre-releases don't count)");
    CHECK_FALSE(catalogs.Link("example.com/alice/stub-link", {}, error));
    CHECK_FALSE(catalogs.Link("github.com/alice/stub-link", "stub-link", error));  // not installed: no update
    CHECK(error == "stub-link isn't installed");

    std::optional<AddonCatalogService::LinkResult> linked = catalogs.Link("https://github.com/Alice/stub-link/", {}, error);
    INFO(error);
    REQUIRE(linked);
    REQUIRE(linked->offer);
    CHECK(linked->release == "v0.1.0");
    CHECK(linked->offer->manifest.id == "stub-link");
    REQUIRE_MESSAGE(rig.host.Install(linked->offer->token, id, error), error);
    std::vector<AddonApproval> approvals = LoadAddonApprovals();
    REQUIRE(approvals.size() == 1);
    CHECK(approvals[0].link == "github.com/Alice/stub-link");
    CHECK(approvals[0].source.empty());
    bool listed = false;
    for (const AddonListing& a : rig.host.List())
        if (a.manifest.id == "stub-link") listed = a.link == "github.com/Alice/stub-link";
    CHECK(listed);
    const auto newer = [&](const char* installed, const char* of = "stub-link") {
        return catalogs.NewerRelease("github.com/alice/STUB-link", of, *ParseAddonVersion(installed)).version;
    };
    const auto blocked = [&] { return catalogs.NewerRelease("github.com/alice/stub-link", "stub-link", *ParseAddonVersion("0.1.5")); };
    CHECK(newer("0.1.0").empty());

    // A newer release is noticed by the release check, and offered only for the add-on it updates.
    release("v0.2.0");
    catalogs.CheckLinkReleases();
    CHECK(newer("0.1.0") == "0.2.0");
    CHECK(newer("0.2.0").empty());
    CHECK_FALSE(catalogs.Link("github.com/bob/stub-link", "stub-link", error));
    CHECK(error == "stub-link didn't come from github.com/bob/stub-link");
    CHECK_FALSE(catalogs.Link("github.com/alice/stub-link", "stub-link", error));  // the zip is still 0.1.0
    CHECK(error == "Can't update: the latest release contains version 0.1.0, and you already have 0.1.0.");
    CHECK((!fs::exists(AddonStagingRoot()) || fs::is_empty(AddonStagingRoot())));

    // What that zip held is remembered, past another check; the repo's other add-ons aren't judged by it.
    CHECK(newer("0.1.0").empty());
    catalogs.CheckLinkReleases();
    CHECK(newer("0.1.0").empty());
    CHECK(newer("0.1.0", "another") == "0.2.0");
    // The same when only the release's other file has a digest.
    digest = false;
    release("v0.2.0");
    catalogs.CheckLinkReleases();
    CHECK(newer("0.1.0").empty());
    // Nor is it news with its files gone, or the same zip uploaded again.
    WriteText(gh / "alice" / "stub-link.json", R"({"tag_name":"v0.2.0","assets":[]})");
    catalogs.CheckLinkReleases();
    CHECK(newer("0.1.0").empty());
    digest = true;
    ++upload;
    release("v0.2.0");
    catalogs.CheckLinkReleases();
    CHECK(newer("0.1.0").empty());
    // Pasted, it is no update: nothing to say about its author.
    CHECK_FALSE(catalogs.Link("github.com/alice/stub-link", {}, error));
    CHECK(error == "version 0.1.0 is already installed");

    // Another add-on in the release is no update, and that is the reason even when it couldn't install.
    RewriteFile(folder / "addon.json", R"("id":"stub-link")", R"("id":"stub-other","min_ombra":"99.0.0")");
    pack();
    ++upload;
    release("v0.2.0");
    CHECK_FALSE(catalogs.Link("github.com/alice/stub-link", "stub-link", error));
    CHECK(error == "github.com/alice/stub-link's latest release is stub-other, not stub-link");
    RewriteFile(folder / "addon.json", R"("id":"stub-other","min_ombra":"99.0.0")", R"("id":"stub-link")");

    // The zip replaced under the same tag is news; still behind its tag, it installs and stays quiet.
    RewriteFile(folder / "addon.json", R"("version":"0.1.0")", R"("version":"0.1.5")");
    pack();
    ++upload;
    release("v0.2.0");
    catalogs.CheckLinkReleases();
    CHECK(newer("0.1.0") == "0.2.0");
    linked = catalogs.Link("github.com/alice/stub-link", "stub-link", error);
    REQUIRE_MESSAGE(linked, error);
    REQUIRE(linked->offer);
    REQUIRE_MESSAGE(rig.host.Install(linked->offer->token, id, error), error);
    CHECK(newer("0.1.5").empty());
    catalogs.CheckLinkReleases();
    CHECK(newer("0.1.5").empty());
    release("v0.3.0");  // so is a new tag
    catalogs.CheckLinkReleases();
    CHECK(newer("0.1.5") == "0.3.0");

    // One this Ombra can't run is offered until its download says so, then once Ombra can. Its
    // manifest may hold what only a newer Ombra reads.
    const AddonPlatform now = ThisAddonPlatform();
    const auto refused = [&](const std::string& why) {
        pack();
        ++upload;
        release("v0.3.0");
        catalogs.CheckLinkReleases();
        CHECK(newer("0.1.5") == "0.3.0");
        CHECK_FALSE(catalogs.Link("github.com/alice/stub-link", "stub-link", error));
        CHECK(error == why);
        CHECK(newer("0.1.5").empty());
        catalogs.CheckLinkReleases();
        CHECK(newer("0.1.5").empty());
    };
    RewriteFile(folder / "addon.json", R"("version":"0.1.5")", R"("version":"0.3.0","min_ombra":"99.0.0")");
    RewriteFile(folder / "addon.json", R"("progress"])", R"("progress","from-the-future"])");
    refused("it needs Ombra 99.0.0 or newer");
    CHECK(blocked().blocked == "0.3.0");
    CHECK(blocked().needs_ombra == "99.0.0");
    AddonPlatform later = now;
    later.ombra = {99, 0, 0};
    rig.host.SetPlatform(later);
    CHECK(newer("0.1.5") == "0.3.0");
    rig.host.SetPlatform(now);

    RewriteFile(folder / "addon.json", R"(,"min_ombra":"99.0.0")", "");
    RewriteFile(folder / "addon.json", R"("api":1)", R"("api":2000)");
    refused("it needs a newer Ombra");
    CHECK(blocked().blocked == "0.3.0");
    CHECK(blocked().needs_ombra.empty());
    later = now;
    later.api_max = 2000;
    rig.host.SetPlatform(later);
    CHECK(newer("0.1.5") == "0.3.0");

    RewriteFile(folder / "addon.json", R"("api":2000)", R"("api":1)");
    RewriteFile(folder / "addon.json", R"(,"from-the-future"])", "]");
    later.api_max = later.api_min = 2;
    rig.host.SetPlatform(later);
    refused(kAddonOutdatedError);
    CHECK(blocked().blocked.empty());  // a newer Ombra wouldn't help
    rig.host.SetPlatform(now);
    CHECK(newer("0.1.5") == "0.3.0");

    // A list link keeps the list; removing it forgets it.
    WriteText(gh / "list.json",
              R"({"catalog":1,"name":"Picks","addons":[{"id":"a-one","version":"1.0.0","api":1,"type":"addon",)"
              R"("url":"https://github.com/alice/a-one/releases/download/v1.0.0/a-one.zip","size":1,"sha256":")" +
                  std::string(64, 'a') + R"("}]})");
    linked = catalogs.Link((gh / "list.json").string(), {}, error);
    INFO(error);
    REQUIRE(linked);
    CHECK_FALSE(linked->offer);
    AddonCatalogService::Listing listing = catalogs.List(false);
    REQUIRE(listing.lists.size() == 1);
    CHECK(listing.lists[0].catalog.name == "Picks");
    CHECK(listing.lists[0].catalog.entries.size() == 1);
    CHECK_FALSE(catalogs.Link((gh / "list.json").string(), "a-one", error));  // lists don't update add-ons
    REQUIRE_MESSAGE(catalogs.RemoveList(listing.lists[0].id, error), error);
    CHECK(catalogs.List(false).lists.empty());
    CHECK_FALSE(catalogs.RemoveList(listing.lists[0].id, error));

    REQUIRE_MESSAGE(rig.host.Uninstall("stub-link", error), error);
    clean();
}

TEST_CASE("addons install: a folder installs as shown, updates, and uninstalls leaving nothing behind") {
    const DevCleanup       dev;
    const ContainerCleanup cleanup{"stub-inst"};
    const std::wstring     clip   = AClip(L"addons-install.mp4");
    const fs::path         folder = DevFolder("stub-inst", "hello\nblur\n" + NarrowUtf8(clip) + "\n");
    const fs::path         id_dir = fs::path(AddonsRoot()) / "stub-inst";
    fs::remove_all(id_dir);
    DevRig rig;
    rig.host.Scan();
    std::string error, id;

    CHECK_FALSE(rig.host.OfferInstall((folder / "missing").wstring(), error));
    CHECK(error == "that folder can't be found");
    // A hard link is another name for a file elsewhere: refused like a symlink, and nothing stays.
    REQUIRE(CreateHardLinkW((folder / "assets" / "hard.txt").c_str(), (folder / "stub.txt").c_str(), nullptr));
    CHECK_FALSE(rig.host.OfferInstall(folder.wstring(), error));
    CHECK(error == "assets\\hard.txt is a link to something else: an add-on's folder can only hold its own files");
    CHECK((!fs::exists(AddonStagingRoot()) || fs::is_empty(AddonStagingRoot())));
    fs::remove(folder / "assets" / "hard.txt");
    std::optional<AddonInstallOffer> offer = Offer(rig.host, folder);
    CHECK(offer->manifest.id == "stub-inst");
    CHECK_FALSE(offer->replaces);
    CHECK(offer->new_scopes == offer->manifest.scopes);
    CHECK_FALSE(offer->new_full_access);
    const fs::path staged = fs::path(AddonStagingRoot()) / offer->token;
    CHECK(fs::exists(staged / "stub.exe"));
    CHECK_FALSE(fs::exists(id_dir));  // nothing installs before it is confirmed
    CHECK_FALSE(rig.host.Install("not-a-token", id, error));
    CHECK(error == "that add-on is no longer waiting to install: pick its folder again");

    // What it was shown is what installs: the source changing afterwards doesn't reach it.
    WriteText(folder / "stub.txt", "exit\n");
    REQUIRE_MESSAGE(rig.host.Install(offer->token, id, error), error);
    CHECK(id == "stub-inst");
    CHECK_FALSE(fs::exists(staged));
    CHECK(fs::exists(id_dir / "0.1.0" / "assets" / "note.txt"));
    std::vector<AddonApproval> approvals = LoadAddonApprovals();
    REQUIRE(approvals.size() == 1);
    CHECK_FALSE(approvals[0].dev);
    CHECK(approvals[0].entry_sha256.size() == 64);
    REQUIRE_MESSAGE(rig.host.RunClipAction("stub-inst", "blur", clip, error), error);
    REQUIRE(rig.End(0));
    CHECK(rig.End(0)->exit_code == 0);  // the hello it was shown with, not the source's "exit"
    CHECK(ContainerExists("stub-inst"));

    // The same version again, or a developer's link of its id, is refused.
    CHECK_FALSE(rig.host.OfferInstall(folder.wstring(), error));
    CHECK(error == "version 0.1.0 is already installed");
    AddonManifest m;
    CHECK_FALSE(rig.host.LinkDev(folder.wstring(), m, error));

    // An update asks only for what's beyond what was allowed, keeps the switch, drops the old version.
    REQUIRE(rig.host.SetEnabled("stub-inst", false, error));
    WriteText(folder / "stub.txt", "wait\n");
    RewriteFile(folder / "addon.json", R"("version":"0.1.0")", R"("version":"0.2.0")");
    RewriteFile(folder / "addon.json", R"("progress"])", R"("progress","control"])");
    offer = Offer(rig.host, folder);
    REQUIRE(offer->replaces);
    CHECK(AddonVersionText(*offer->replaces) == "0.1.0");
    CHECK(offer->new_scopes == static_cast<AddonScopes>(AddonScope::kControl));
    REQUIRE_MESSAGE(rig.host.Install(offer->token, id, error), error);
    CHECK_FALSE(fs::exists(id_dir / "0.1.0"));
    CHECK(fs::exists(id_dir / "0.2.0" / "stub.exe"));
    approvals = LoadAddonApprovals();
    REQUIRE(approvals.size() == 1);
    CHECK(approvals[0].off);
    CHECK(approvals[0].scopes == offer->manifest.scopes);

    // Neither installed over nor removed while it runs; the offer waits for another try.
    REQUIRE(rig.host.SetEnabled("stub-inst", true, error));
    REQUIRE_MESSAGE(rig.host.RunClipAction("stub-inst", "blur", clip, error), error);
    RewriteFile(folder / "addon.json", R"("version":"0.2.0")", R"("version":"0.3.0")");
    offer = Offer(rig.host, folder);
    CHECK_FALSE(rig.host.Install(offer->token, id, error));
    CHECK(error == "it's running: wait for it to end, or cancel it");
    CHECK_FALSE(rig.host.Uninstall("stub-inst", error));
    CHECK(error == "it's running: wait for it to end, or cancel it");
    REQUIRE(rig.host.Cancel("stub-inst"));
    REQUIRE(rig.End(1));

    // An entry changed after it was shown doesn't install, and its copy goes.
    const fs::path waiting = fs::path(AddonStagingRoot()) / offer->token;
    {
        std::ofstream out(waiting / "stub.exe", std::ios::binary | std::ios::app);
        out << "changed";
    }
    CHECK_FALSE(rig.host.Install(offer->token, id, error));
    CHECK(error == "the add-on changed since it was shown: pick its folder again");
    CHECK_FALSE(fs::exists(waiting));
    CHECK(fs::exists(id_dir / "0.2.0"));

    // A new engine's scan clears what waited; a dropped offer's copy goes at once.
    offer = Offer(rig.host, folder);
    rig.host.Scan();
    CHECK_FALSE(fs::exists(AddonStagingRoot()));
    CHECK_FALSE(rig.host.Install(offer->token, id, error));
    offer = Offer(rig.host, folder);
    rig.host.DropOffer(offer->token);
    CHECK_FALSE(fs::exists(fs::path(AddonStagingRoot()) / offer->token));

    // Uninstalling takes its folder, its permission and its sandbox.
    REQUIRE_MESSAGE(rig.host.Uninstall("stub-inst", error), error);
    CHECK_FALSE(fs::exists(id_dir));
    CHECK(LoadAddonApprovals().empty());
    CHECK_FALSE(ContainerExists("stub-inst"));
    CHECK_FALSE(rig.host.RunClipAction("stub-inst", "blur", clip, error));
    CHECK(error == "that add-on isn't installed");
    CHECK_FALSE(rig.host.Uninstall("stub-inst", error));
    CHECK(error == "that add-on isn't installed");

    // A developer's link keeps its id from being installed.
    REQUIRE_MESSAGE(rig.host.LinkDev(folder.wstring(), m, error), error);
    CHECK_FALSE(rig.host.OfferInstall(folder.wstring(), error));
    CHECK(error == "a developer's add-on is linked as \"stub-inst\": unlink it first");
}

TEST_CASE("addons: log lines are cut, cleaned and never empty") {
    CHECK(AddonLogLines("a\r\nb\n\n\rc") == std::vector<std::string>{"a", "b", "c"});
    CHECK(AddonLogLines("tab\there\x1b[31m  ") == std::vector<std::string>{"tab here [31m"});
    CHECK(AddonLogLines("").empty());
    CHECK(AddonLogLines("bad \xFF\xC3 byte") == std::vector<std::string>{"bad \xEF\xBF\xBD\xEF\xBF\xBD byte"});
    const std::string long_line = std::string(kAddonLogLineMaxBytes - 1, 'x') + "\xC3\xA9";  // é across the cut
    const std::vector<std::string> cut = AddonLogLines(long_line);
    REQUIRE(cut.size() == 1);
    CHECK(cut[0] == std::string(kAddonLogLineMaxBytes - 1, 'x'));
}

TEST_CASE("gpu: a developer's frame pass may hold a frame past the deadline an installed one has" *
          doctest::test_suite("gpu")) {
    const DevCleanup       dev;
    const ContainerCleanup cleanup{"stub-dev-slow"};
    const std::wstring     clip   = AClip(L"addons-dev-slow.mp4");
    const fs::path         folder = DevFolder("stub-dev-slow", "frames-slow\n" + std::to_string(kFramePassSyncTimeoutMs + 1500) + "\n");
    DevRig rig;
    AddonManifest m;
    std::string   error;
    REQUIRE_MESSAGE(rig.host.LinkDev(folder.wstring(), m, error), error);
    REQUIRE_MESSAGE(rig.host.RunClipAction("stub-dev-slow", "blur", clip, error), error);
    std::optional<AddonDevRecord> rec;
    for (int i = 0; i < 3000; ++i) {  // 30 s
        rec = rig.host.DevRecord("stub-dev-slow");
        if (rec && rec->ended) break;
        Sleep(10);
    }
    REQUIRE(rec);
    REQUIRE(rec->ended);
    CHECK(rec->exit_code == 0);  // 11: the pass failed
    CHECK_FALSE(rec->written.empty());
    CHECK(PartFiles() == 0);
}

// ---- Add-ons that come with Ombra ----

namespace {

// ombra-addon-stub.exe as add-on `id` in a bundled root of its own, doing `instructions`.
struct BundledStub {
    fs::path root, dir;
    BundledStub(const std::string& id, const std::string& instructions, const std::string& triggers)
        : root(fs::path(TestOutputPath(L"addons-bundled")) / id), dir(root / id) {
        wchar_t self[MAX_PATH]{};
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        fs::remove_all(root);
        fs::create_directories(dir);
        fs::copy_file(fs::path(self).parent_path() / L"ombra-addon-stub.exe", dir / L"stub.exe");
        WriteText(dir / "stub.txt", instructions);
        Version(id, "1.0.0", triggers);
    }
    void Version(const std::string& id, const std::string& version, const std::string& triggers) const {
        WriteText(dir / "addon.json", R"({"id":")" + id + R"(","name":"Stub","version":")" + version +
                                          R"(","author":"Tests","api":1,"entry":"stub.exe",)" + triggers + "}");
    }
};

std::optional<AddonListing> Listed(const AddonHost& host, const std::string& id) {
    for (AddonListing& a : host.List())
        if (a.manifest.id == id) return a;
    return std::nullopt;
}

}  // namespace

TEST_CASE("addons bundled: the scan reads one unversioned folder per add-on, confined ones only") {
    const fs::path root = fs::path(TestOutputPath(L"addons-bundled-scan"));
    fs::remove_all(root);
    WriteText(root / "watermark" / "addon.json", ManifestWith("watermark", "0.1.0"));
    WriteText(root / "motion-blur" / "addon.json", ManifestWith("motion-blur", "1.0.0"));
    WriteText(root / "greedy" / "addon.json", ManifestWith("greedy", "1.0.0", R"(,"access":"full")"));
    WriteText(root / "liar" / "addon.json", ManifestWith("motion-blur", "2.0.0"));
    WriteText(root / "broken" / "addon.json", "{");
    WriteText(root / "versioned" / "1.0.0" / "addon.json", ManifestWith("versioned", "1.0.0"));
    WriteText(root / "future" / "addon.json", ManifestWith("future", "1.0.0", R"(,"min_ombra":"0.5.0")"));
    for (const char* id : {"watermark", "motion-blur", "greedy", "liar", "future"})
        WriteText(root / id / "bin" / "blur.exe", "x");
    WriteText(root / "no-exe" / "addon.json", ManifestWith("no-exe", "1.0.0"));

    std::vector<InstalledAddon> found = ScanBundledAddons(root.wstring(), {1, {0, 4, 0}});
    REQUIRE(found.size() == 2);
    std::sort(found.begin(), found.end(),
              [](const InstalledAddon& a, const InstalledAddon& b) { return a.manifest.id < b.manifest.id; });
    CHECK(found[0].manifest.id == "motion-blur");
    CHECK(found[0].manifest.version == AddonVersion{1, 0, 0});
    CHECK(found[0].dir == (root / "motion-blur").wstring());
    CHECK(found[0].entry_path == (root / "motion-blur").wstring() + L"\\bin\\blur.exe");
    CHECK(found[0].Kind() == AddonKind::kBundled);
    CHECK(found[1].manifest.id == "watermark");
    CHECK(ScanBundledAddons(root.wstring(), {1, {0, 5, 0}}).size() == 3);
    CHECK(ScanBundledAddons((root / "missing").wstring()).empty());
    CHECK(ScanBundledAddons(L"").empty());
}

TEST_CASE("addons bundled: an isolated instance has only those its test names") {
    CHECK(BundledAddonsRoot().empty());
    SetEnvironmentVariableW(L"OMBRA_TEST_BUNDLED_ADDONS", L"C:\\somewhere");
    CHECK(BundledAddonsRoot() == L"C:\\somewhere");
    SetEnvironmentVariableW(L"OMBRA_TEST_BUNDLED_ADDONS", nullptr);
}

TEST_CASE("addons bundled: runs confined without being allowed, and only its switch changes") {
    const DevCleanup       dev;
    const ContainerCleanup cleanup{"stub-bun"};
    const std::wstring     clip = AClip(L"addons-bundled.mp4");
    const BundledStub      stub("stub-bun", "hello\nblur\n" + NarrowUtf8(clip) + "\n", kClipTools);
    const fs::path         folder = DevFolder("stub-bun", "exit\n");
    DevRig                 rig;
    std::string            error;
    AddonManifest          linked;
    // What a developer's link of the same id leaves behind allows nothing here.
    REQUIRE_MESSAGE(rig.host.LinkDev(folder.wstring(), linked, error), error);
    rig.host.SetBundledRoot(stub.root.wstring());
    rig.host.Scan();
    CHECK_FALSE(rig.host.IsDevLinked("stub-bun"));
    const std::vector<AddonListing> all = rig.host.List();  // and what other tests installed
    REQUIRE(std::count_if(all.begin(), all.end(), [](const AddonListing& a) { return a.manifest.id == "stub-bun"; }) == 1);
    CHECK(Listed(rig.host, "stub-bun")->bundled);
    CHECK_FALSE(Listed(rig.host, "stub-bun")->dev);
    CHECK(Listed(rig.host, "stub-bun")->state == AddonListState::kReady);
    REQUIRE_MESSAGE(rig.host.RunClipAction("stub-bun", "blur", clip, error), error);
    std::optional<AddonRunEnd> end = rig.End(0);
    REQUIRE(end);
    CHECK(end->exit_code == 0);  // the hello names the action and clip, else 3; confined
    CHECK(rig.served_bundled);

    // It is Ombra's: nothing else installs, links, updates or removes it.
    CHECK_FALSE(rig.host.LinkDev(folder.wstring(), linked, error));
    CHECK(error == "an add-on that comes with Ombra has the id \"stub-bun\"");
    RewriteFile(folder / "addon.json", R"("version":"0.1.0")", R"("version":"9.0.0")");
    CHECK_FALSE(rig.host.OfferInstall(folder.wstring(), error));
    CHECK(error == kAddonBundledError);
    CHECK((!fs::exists(AddonStagingRoot()) || fs::is_empty(AddonStagingRoot())));
    CHECK_FALSE(rig.host.SetUpdates("stub-bun", false, error));
    CHECK(error == kAddonBundledError);
    CHECK_FALSE(rig.host.Uninstall("stub-bun", error));
    CHECK(error == "that add-on comes with Ombra: turn it off instead");
    CHECK(fs::exists(stub.dir / "stub.exe"));

    // Off stays off across a restart and an update of Ombra.
    REQUIRE_MESSAGE(rig.host.SetEnabled("stub-bun", false, error), error);
    CHECK_FALSE(rig.host.RunClipAction("stub-bun", "blur", clip, error));
    stub.Version("stub-bun", "1.1.0", kClipTools);
    rig.host.Scan();
    CHECK(Listed(rig.host, "stub-bun")->state == AddonListState::kTurnedOff);
    REQUIRE_MESSAGE(rig.host.SetEnabled("stub-bun", true, error), error);
    CHECK(Listed(rig.host, "stub-bun")->state == AddonListState::kReady);
}

TEST_CASE("addons bundled: runs from a copy when its folder's permissions can't be changed") {
    const ContainerCleanup cleanup{"stub-locked"};
    const std::wstring     clip = AClip(L"addons-bundled-locked.mp4");
    const BundledStub      stub("stub-locked", "hello\nblur\n" + NarrowUtf8(clip) + "\n", kClipTools);
    const fs::path         slot = AddonRunSlot("stub-locked");
    fs::remove_all(slot);
    DevRig      rig;
    std::string error;
    rig.host.SetBundledRoot(stub.root.wstring());
    rig.host.Scan();
    REQUIRE_MESSAGE(rig.host.RunClipAction("stub-locked", "blur", clip, error), error);
    std::optional<AddonRunEnd> end = rig.End(0);
    REQUIRE(end);
    CHECK(end->exit_code == 0);
    CHECK_FALSE(fs::exists(slot));  // in place while the sandbox can be let in

    // Everyone may change the files, nobody the permissions: OW takes the owner's implied right
    // away. It replaces the grant the first run made.
    PSECURITY_DESCRIPTOR sd = nullptr;
    REQUIRE(ConvertStringSecurityDescriptorToSecurityDescriptorW(
        L"D:P(A;OICI;0x1301bf;;;OW)(A;OICI;0x1301bf;;;AU)(A;OICI;FA;;;SY)", SDDL_REVISION_1, &sd, nullptr));
    PACL dacl    = nullptr;
    BOOL present = FALSE, defaulted = FALSE;
    REQUIRE(GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted));
    std::wstring dir = stub.dir.wstring();
    const DWORD  rc  = SetNamedSecurityInfoW(dir.data(), SE_FILE_OBJECT,
                                             DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr,
                                             nullptr, dacl, nullptr);
    LocalFree(sd);
    REQUIRE(rc == ERROR_SUCCESS);

    REQUIRE_MESSAGE(rig.host.RunClipAction("stub-locked", "blur", clip, error), error);
    end = rig.End(1);
    REQUIRE(end);
    CHECK(end->exit_code == 0);
    CHECK(fs::exists(slot / "stub.exe"));

    rig.host.Scan();  // the next engine start clears it
    CHECK_FALSE(fs::exists(slot));
}

TEST_CASE("addons bundled: replaces an installed add-on with its id") {
    const ContainerCleanup cleanup{"stub-twin"};
    const InstalledAddon   addon = InstallStub("stub-twin", "exit\n", false, kClipActionTriggers);
    const BundledStub      stub("stub-twin", "exit\n", kClipActionTriggers);
    HostRig                rig;
    std::string            error;
    REQUIRE(ApproveAddon(addon, error));
    rig.host.Scan();
    REQUIRE(rig.host.SetEnabled("stub-twin", false, error));
    rig.host.SetBundledRoot(stub.root.wstring());
    // While that it was off can't be saved, the installed one stays, off.
    const HANDLE held = CreateFileW(AddonApprovalsPath().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    REQUIRE(held != INVALID_HANDLE_VALUE);
    rig.host.Scan();
    CloseHandle(held);
    CHECK_FALSE(Listed(rig.host, "stub-twin")->bundled);
    CHECK(Listed(rig.host, "stub-twin")->state == AddonListState::kTurnedOff);
    CHECK(fs::exists(addon.entry_path));
    rig.host.Scan();
    size_t with_id = 0;
    for (const InstalledAddon& a : rig.host.Installed())
        if (a.manifest.id == "stub-twin") {
            ++with_id;
            CHECK(a.dir == stub.dir.wstring());
        }
    CHECK(with_id == 1);
    // The installed one is gone with its permission; the user had turned it off, so this one is off.
    CHECK_FALSE(fs::exists(fs::path(AddonsRoot()) / "stub-twin"));
    std::vector<AddonApproval> left = LoadAddonApprovals();
    std::erase_if(left, [](const AddonApproval& a) { return a.id != "stub-twin"; });
    REQUIRE(left.size() == 1);
    CHECK(left[0].bundled);
    CHECK(left[0].off);
    CHECK(Listed(rig.host, "stub-twin")->state == AddonListState::kTurnedOff);

    // Installed again over a bundled one that was on, then turned off: the later choice holds, also
    // when the installed one's folder can't be read any more.
    for (const bool readable : {true, false}) {
        CAPTURE(readable);
        REQUIRE(rig.host.SetEnabled("stub-twin", true, error));
        rig.host.SetBundledRoot(L"");
        const InstalledAddon again = InstallStub("stub-twin", "exit\n", false, kClipActionTriggers);
        REQUIRE(ApproveAddon(again, error));
        rig.host.Scan();
        REQUIRE(rig.host.SetEnabled("stub-twin", false, error));
        if (!readable) REQUIRE(fs::remove(fs::path(again.dir) / "addon.json"));
        rig.host.SetBundledRoot(stub.root.wstring());
        rig.host.Scan();
        REQUIRE(Listed(rig.host, "stub-twin"));
        CHECK(Listed(rig.host, "stub-twin")->bundled);
        CHECK(Listed(rig.host, "stub-twin")->state == AddonListState::kTurnedOff);
        CHECK_FALSE(fs::exists(fs::path(AddonsRoot()) / "stub-twin"));
    }

    // And the other way round: off as a bundled one, then installed and left on.
    rig.host.SetBundledRoot(L"");
    REQUIRE(ApproveAddon(InstallStub("stub-twin", "exit\n", false, kClipActionTriggers), error));
    rig.host.Scan();
    REQUIRE(Listed(rig.host, "stub-twin")->state == AddonListState::kReady);
    rig.host.SetBundledRoot(stub.root.wstring());
    rig.host.Scan();
    CHECK(Listed(rig.host, "stub-twin")->bundled);
    CHECK(Listed(rig.host, "stub-twin")->state == AddonListState::kReady);
}

TEST_CASE("addons bundled: three crashes turn it off until the next version") {
    const ContainerCleanup cleanup{"stub-bcrash"};
    const std::wstring     clip = AClip(L"addons-bundled-crash.mp4");
    const BundledStub      stub("stub-bcrash", "crash\n", kClipActionTriggers);
    HostRig                rig;
    std::string            error;
    rig.host.SetBundledRoot(stub.root.wstring());
    rig.host.Scan();
    for (size_t i = 0; i < static_cast<size_t>(kAddonStrikes); ++i) {
        REQUIRE_MESSAGE(rig.host.RunClipAction("stub-bcrash", "blur", clip, error), error);
        REQUIRE(rig.End(i));
    }
    CHECK(rig.End(static_cast<size_t>(kAddonStrikes) - 1)->disabled);
    CHECK_FALSE(rig.host.RunClipAction("stub-bcrash", "blur", clip, error));
    rig.host.Scan();
    CHECK(Listed(rig.host, "stub-bcrash")->state == AddonListState::kCrashed);
    // An installed copy that was allowed and left on is the later choice, and clears it.
    rig.host.SetBundledRoot(L"");
    REQUIRE(ApproveAddon(InstallStub("stub-bcrash", "exit\n", false, kClipActionTriggers), error));
    rig.host.Scan();
    rig.host.SetBundledRoot(stub.root.wstring());
    rig.host.Scan();
    CHECK(Listed(rig.host, "stub-bcrash")->bundled);
    CHECK(Listed(rig.host, "stub-bcrash")->state == AddonListState::kReady);
    for (size_t i = 0; i < static_cast<size_t>(kAddonStrikes); ++i) {
        REQUIRE_MESSAGE(rig.host.RunClipAction("stub-bcrash", "blur", clip, error), error);
        REQUIRE(rig.End(static_cast<size_t>(kAddonStrikes) + i));
    }
    rig.host.Scan();
    CHECK(Listed(rig.host, "stub-bcrash")->state == AddonListState::kCrashed);
    stub.Version("stub-bcrash", "1.0.1", kClipActionTriggers);
    rig.host.Scan();
    CHECK(Listed(rig.host, "stub-bcrash")->state == AddonListState::kReady);
}

TEST_CASE("addons bundled: runs with its game, and its Counter-Strike 2 file goes when it is turned off") {
    const ContainerCleanup cleanup{"stub-bcs2"};
    const FakeSteam        steam(L"host-bundled");
    const BundledStub      stub("stub-bcs2", "game\nOmbra-Test-Game.exe\n",
                                R"("triggers":["game"],"games":["ombra-test-game.exe"],"scopes":["cs2_data","clips"])");
    HostRig                rig;
    std::string            error;
    rig.host.SetBundledRoot(stub.root.wstring());
    rig.host.Scan();
    REQUIRE(FileSoon(steam.Config("stub-bcs2"), true));
    FakeGame game;
    rig.host.SetGame(game.exe, "Test Game", game.pi.dwProcessId);
    REQUIRE(RunningSoon(rig.host, 1));
    Sleep(500);  // it says hello first, or it would end before it listens
    REQUIRE(rig.host.SetEnabled("stub-bcs2", false, error));
    CHECK(rig.End(0));
    CHECK(FileSoon(steam.Config("stub-bcs2"), false));
}

}  // namespace ombra::test
