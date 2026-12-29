#include "ombra-ui/setup_screen.h"

#include "ombra-ui/ui/containers.h"
#include "ombra-ui/ui/paint.h"
#include "ombra/brand.h"
#include "ombra/hotkey_spec.h"
#include "ombra/i18n.h"
#include "ombra/log.h"
#include "ombra/paths.h"

#include <windows.h>
#include <shellapi.h>
#include <winioctl.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>

namespace ombra_ui {

using ombra::Tr;
using ombra::TrF;

using ombra::JsonValue;

std::wstring FirstRunMarkerPath() {
    const std::wstring dir = ombra::Instance().config_dir;
    return dir.empty() ? L"" : dir + L"\\first_run_done";
}

bool FirstRunComplete() {
    const std::wstring path = FirstRunMarkerPath();
    // Nowhere to keep the marker: asking on every launch would be worse than never asking.
    if (path.empty()) return true;
    return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

static void WriteMarker(const std::wstring& path) {
    if (path.empty()) return;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        ombra::Log::Warn("ombra-ui: could not write setup marker %ls (err=%lu)", path.c_str(), GetLastError());
        return;
    }
    CloseHandle(h);
}

void MarkFirstRunComplete() {
    const std::wstring path = FirstRunMarkerPath();
    if (path.empty()) return;
    WriteMarker(path);
    const std::wstring shown = path + L".shown";
    DeleteFileW(shown.c_str());
}

void NoteFirstRunShown() {
    const std::wstring path = FirstRunMarkerPath();
    if (path.empty()) return;
    const std::wstring shown = path + L".shown";
    int count = 0;
    if (std::ifstream in(shown); in) in >> count;
    if (++count >= kFirstRunMaxShows) {
        MarkFirstRunComplete();
        return;
    }
    std::ofstream(shown) << count;
}

namespace {

std::wstring Wide(const std::string& s) {
    if (s.empty()) return L"";
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string Narrow(const std::wstring& s) {
    if (s.empty()) return "";
    const int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    std::string out(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::string StrOf(const JsonValue* obj, const char* key, const std::string& fallback) {
    if (!obj) return fallback;
    const JsonValue* v = obj->Find(key);
    return v && v->type == JsonValue::Type::String ? v->str : fallback;
}

bool BoolOf(const JsonValue* obj, const char* key, bool fallback) {
    if (!obj) return fallback;
    const JsonValue* v = obj->Find(key);
    return v && v->type == JsonValue::Type::Bool ? v->b : fallback;
}

// "NVIDIA GeForce RTX 5060 Laptop GPU" -> "RTX 5060 Laptop": the name a person calls it.
std::wstring ShortGpuName(std::wstring name) {
    // Intel's names carry trademark marks: "Intel(R) Iris(R) Xe Graphics", "Intel(R) Arc(TM) A770 Graphics".
    for (const wchar_t* mark : {L"(R)", L"(TM)"})
        for (size_t at; (at = name.find(mark)) != std::wstring::npos;) name.erase(at, wcslen(mark));
    for (const wchar_t* prefix : {L"NVIDIA GeForce ", L"NVIDIA ", L"AMD ", L"Advanced Micro Devices ", L"Intel "})
        if (name.rfind(prefix, 0) == 0) { name.erase(0, wcslen(prefix)); break; }
    for (const wchar_t* suffix : {L" GPU", L" Graphics"}) {
        const size_t n = wcslen(suffix);
        if (name.size() > n && name.compare(name.size() - n, n, suffix) == 0) { name.resize(name.size() - n); break; }
    }
    return name;
}

std::wstring FreeOn(const std::wstring& path) {
    std::wstring probe = path;
    ULARGE_INTEGER avail{};
    while (!probe.empty() && !GetDiskFreeSpaceExW(probe.c_str(), &avail, nullptr, nullptr)) {
        const size_t up = probe.find_last_of(L"\\/");
        probe = up == std::wstring::npos ? L"" : probe.substr(0, up);
    }
    if (probe.empty()) return L"";
    return TrF(L"{0} free on {1}", {FormatMemory(static_cast<double>(avail.QuadPart)), path.substr(0, 2)});
}

// True for a spinning disk. Needs no admin rights: a zero-access handle may ask this.
bool DriveIsHdd(wchar_t letter) {
    const wchar_t path[] = {L'\\', L'\\', L'.', L'\\', letter, L':', 0};
    HANDLE h = CreateFileW(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    STORAGE_PROPERTY_QUERY query{};
    query.PropertyId = StorageDeviceSeekPenaltyProperty;
    query.QueryType = PropertyStandardQuery;
    DEVICE_SEEK_PENALTY_DESCRIPTOR seek{};
    DWORD got = 0;
    const BOOL ok = DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), &seek, sizeof(seek), &got, nullptr);
    CloseHandle(h);
    return ok && seek.IncursSeekPenalty;
}

// Where a disk replay should live without asking: a hard drive with room, else the drive with the
// most free space, in an Ombra folder at its root (the engine creates it). `why` says which.
std::wstring SuggestRingFile(int64_t needed, std::wstring* why) {
    wchar_t best = 0, best_hdd = 0;
    ULONGLONG best_free = 0, best_hdd_free = 0;
    int drives = 0, hdds = 0;
    const DWORD mask = GetLogicalDrives();
    for (wchar_t c = L'C'; c <= L'Z'; ++c) {
        if (!(mask & (1u << (c - L'A')))) continue;
        const wchar_t root[] = {c, L':', L'\\', 0};
        if (GetDriveTypeW(root) != DRIVE_FIXED) continue;
        ULARGE_INTEGER avail{};
        if (!GetDiskFreeSpaceExW(root, &avail, nullptr, nullptr)) continue;
        ++drives;
        if (avail.QuadPart > best_free) { best_free = avail.QuadPart; best = c; }
        if (DriveIsHdd(c)) {
            ++hdds;
            if (avail.QuadPart > best_hdd_free && avail.QuadPart > static_cast<ULONGLONG>(needed) * 2) {
                best_hdd_free = avail.QuadPart;
                best_hdd = c;
            }
        }
    }
    const wchar_t pick = best_hdd ? best_hdd : best;
    if (!pick) return L"";
    if (why) *why = best_hdd ? Tr(L"A hard drive, with the most room.")
                  : hdds == 0 && drives > 1 ? Tr(L"Most free space. All your drives are SSDs.")
                  : hdds == 0 ? Tr(L"Your only drive, an SSD.")
                  : Tr(L"Most free space.");
    return std::wstring(1, pick) + L":\\" OMBRA_PRODUCT_NAME L"\\ring.dat";
}

}  // namespace

SetupScreen::SetupScreen(ScreenHost* host) : host_(host) {}

template <class T> T& SetupScreen::Get(const std::string& name) {
    auto& slot = widgets_[name];
    if (!slot) slot = std::make_shared<T>();
    return *static_cast<T*>(slot.get());
}

D2D1_RECT_F SetupScreen::R(float x, float y, float w, float h) const {
    return D2D1::RectF(bounds_.left + x * s_, bounds_.top + y * s_, bounds_.left + (x + w) * s_, bounds_.top + (y + h) * s_);
}

bool SetupScreen::Hovering(const D2D1_RECT_F& r) const {
    return mouse_.x >= r.left && mouse_.x < r.right && mouse_.y >= r.top && mouse_.y < r.bottom;
}

float SetupScreen::Put(Widget& w, float x, float y) {
    const LayoutContext ctx{s_, theme_};
    const D2D1_SIZE_F m = w.Measure(LayoutConstraints{}, ctx);
    const float px = bounds_.left + x * s_, py = bounds_.top + y * s_;
    w.Arrange(D2D1::RectF(px, py, px + m.width, py + m.height), ctx);
    w.Draw(*canvas_, *theme_, s_);
    live_.push_back(&w);
    return m.width / s_;
}

float SetupScreen::PutMid(Widget& w, float x, float row_y, float row_h) {
    const float h = w.Measure(LayoutConstraints{}, LayoutContext{s_, theme_}).height / s_;
    return Put(w, x, row_y + (row_h - h) * 0.5f);
}

SwitchControl& SetupScreen::Switch(const std::string& name, bool on, std::function<void(bool)> fn) {
    auto& c = Get<SwitchControl>(name);
    c.on = on;
    c.on_change = std::move(fn);
    return c;
}

SegmentedControl& SetupScreen::Seg(const std::string& name, std::vector<std::wstring> options, int selected, std::function<void(int)> fn) {
    auto& c = Get<SegmentedControl>(name);
    c.options = std::move(options);
    c.selected = selected;
    c.on_change = std::move(fn);
    return c;
}

SelectControl& SetupScreen::Select(const std::string& name, std::vector<std::wstring> options, int selected, float width, std::function<void(int)> fn) {
    auto& c = Get<SelectControl>(name);
    c.options = std::move(options);
    c.selected = selected;
    c.width_dip = width;
    c.on_change = fn;
    SelectControl* self = &c;
    c.on_open = [this, self, fn](SelectControl&) {
        self->open = true;
        host_->ShowDropdown(self->bounds, self->options, self->selected, fn, [self] { self->open = false; });
    };
    return c;
}

ButtonControl& SetupScreen::Button(const std::string& name, const std::wstring& label, ButtonControl::Kind kind, std::function<void()> fn) {
    auto& c = Get<ButtonControl>(name);
    c.label = label;
    c.kind = kind;
    c.on_click = std::move(fn);
    return c;
}

KeyCaptureControl& SetupScreen::KeyField(const std::string& name, std::string* spec, const std::string* other) {
    auto& c = Get<KeyCaptureControl>(name);
    c.can_clear = false;  // nothing here says Backspace would; Settings does
    if (!c.Recording()) c.spec = Wide(*spec);
    const paint::Paint measure{canvas_, *theme_, s_};
    c.width_dip = c.Recording() ? 88.0f
                : c.spec.empty() ? measure.TextW(Tr(L"Not set"), TypeRole::Body) / s_ + 2 * theme_->size.space_sm()
                                 : measure.Keys(paint::SplitKeys(c.spec), 0, 0, theme_->size.control_xs() * s_, false) / s_ + 8;
    c.validate = [this, other](const std::wstring& candidate) -> std::wstring {
        ombra::HotkeyCombo want, theirs;
        if (!ombra::ParseHotkeySpec(Narrow(candidate), want)) return Tr(L"" OMBRA_PRODUCT_NAME " can't bind that.");
        if (ombra::ParseHotkeySpec(*other, theirs) && theirs == want) return Tr(L"already used by the other shortcut.");
        for (const char* key : {"hotkeys.toggle_buffer", "hotkeys.toggle_record", "hotkeys.bookmark", "hotkeys.screenshot"}) {
            const std::string taken = StrOf(&ui_config_, key, "");
            if (ombra::ParseHotkeySpec(taken, theirs) && theirs == want) return TrF(L"{0} is already a shortcut in Settings.", {Wide(taken)});
        }
        return L"";
    };
    c.on_commit = [spec](const std::wstring& v) { *spec = Narrow(v); };
    KeyCaptureControl* self = &c;
    c.on_recording_changed = [this, self](bool on) {
        recording_ = on ? self : nullptr;
        if (host_) host_->SetHotkeysSuspended(on);
    };
    return c;
}

bool SetupScreen::IsRecordingShortcut() const { return recording_ != nullptr; }
void SetupScreen::OnShortcutKey(UINT vk, bool down) { if (recording_) recording_->OnCaptureKey(vk, down); }
void SetupScreen::CancelShortcutRecording() { if (recording_) recording_->CancelRecording(); }

void SetupScreen::Recommend(bool keep_preferences) {
    const ombra::SetupPlan old = plan_;
    plan_ = ombra::RecommendSetup(facts_);
    if (keep_preferences) {
        plan_.output_root = old.output_root;
        plan_.per_game_folders = old.per_game_folders;
        plan_.toasts = old.toasts;
        plan_.toast_position = old.toast_position;
        plan_.hotkey_save = old.hotkey_save;
        plan_.hotkey_overlay = old.hotkey_overlay;
        plan_.theme = old.theme;
        plan_.accent = old.accent;
        plan_.corners = old.corners;
        plan_.panel_position = old.panel_position;
        plan_.screen_frame = old.screen_frame;
        plan_.sharing = old.sharing;
    }
}

void SetupScreen::Open(const JsonValue* status, const JsonValue* config) {
    step_ = 0;
    open_row_ = -1;

    // The monitor Ombra records first: the primary. preview_config would answer only for a built
    // pipeline, and this is the display the recommendation is about.
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &mode)) {
        facts_.width = static_cast<int>(mode.dmPelsWidth);
        facts_.height = static_cast<int>(mode.dmPelsHeight);
        facts_.display_hz = static_cast<int>(mode.dmDisplayFrequency);
    }
    facts_.gpus.clear();
    gpus_.clear();
    if (status) {
        if (const JsonValue* list = status->Find("recording_gpus"); list && list->type == JsonValue::Type::Array) {
            for (const JsonValue& g : list->arr) {
                if (BoolOf(&g, "driver_too_old", false)) continue;  // can't record: nothing to recommend
                GpuInfo info;
                info.vendor = StrOf(&g, "vendor", "");
                info.name = Wide(StrOf(&g, "name", ""));
                info.av1 = BoolOf(&g, "av1", false);
                if (const JsonValue* a = g.Find("av1_align_w"); a && a->type == JsonValue::Type::Number) info.align_w = static_cast<uint32_t>((std::max)(1.0, a->num));
                if (const JsonValue* a = g.Find("av1_align_h"); a && a->type == JsonValue::Type::Number) info.align_h = static_cast<uint32_t>((std::max)(1.0, a->num));
                const bool hevc = BoolOf(&g, "hevc", false);
                facts_.gpus.push_back({info.vendor, info.av1, info.align_w, info.align_h, false, true, hevc});
                gpus_.push_back(std::move(info));
            }
        }
        display_owner_ = Wide(StrOf(status, "gpu_display_owner", ""));
        if (const JsonValue* v = status->Find("sys_mem_total_mb"); v && v->type == JsonValue::Type::Number) ram_gb_ = v->num / 1024.0;
    }
    if (ram_gb_ <= 0.0) {
        MEMORYSTATUSEX mem{};
        mem.dwLength = sizeof(mem);
        if (GlobalMemoryStatusEx(&mem)) ram_gb_ = static_cast<double>(mem.ullTotalPhys) / (1024.0 * 1024.0 * 1024.0);
    }

    const JsonValue defaults = ombra::SerializeConfigFlat(ombra::Config{});
    const JsonValue* cfg = config ? config->Find("config") : nullptr;
    const JsonValue* c = cfg ? cfg : &defaults;
    ui_config_ = *c;
    output_root_raw_ = StrOf(c, "output.root", "");
    plan_.output_root = output_root_raw_;
    plan_.per_game_folders = BoolOf(c, "output.per_game_folders", true);
    plan_.toasts = BoolOf(c, "ui.toast_enabled", true);
    plan_.toast_position = StrOf(c, "ui.toast_position", "top_right");
    plan_.hotkey_save = StrOf(c, "hotkeys.save_replay", "Alt+F10");
    plan_.hotkey_overlay = StrOf(c, "hotkeys.overlay", "Alt+Z");
    plan_.theme = StrOf(c, "ui.theme", "dark");
    plan_.accent = StrOf(c, "ui.accent", "theme");
    plan_.corners = StrOf(c, "ui.corners", "default");
    plan_.panel_position = StrOf(c, "ui.panel_position", "center");
    plan_.screen_frame = BoolOf(c, "ui.screen_frame", false);
    plan_.sharing = kSharingKeys[SharingIndex(StrOf(c, "diagnostics.sharing", "errors"))];
    has_existing_sources_ = false;
    if (const JsonValue* v = c->Find("audio.sources"); v && v->type == JsonValue::Type::Array) {
        existing_sources_ = *v;
        has_existing_sources_ = true;
    }
    Recommend(true);
    output_root_shown_ = ombra::ResolveOutputRoot(output_root_raw_);
    output_free_ = FreeOn(output_root_shown_);
    CheckFolderAsync();
}

// The engine tests the folder, not the overlay: Controlled Folder Access and anti-ransomware
// tools decide per executable, and ombra.exe is the one that writes the clips.
// After a Browse pick the old answer stays up until the new one replaces it, so the step doesn't
// rescale twice on the way from one refused folder to another.
void SetupScreen::CheckFolderAsync(bool keep_shown) {
    if (!keep_shown) folder_ = {};
    folder_pending_ = true;
    const uint64_t gen = ++folder_gen_;
    JsonValue req = JsonValue::MakeObject();
    req.Set("type", JsonValue::MakeStr("check_folder"));
    req.Set("root", JsonValue::MakeStr(plan_.output_root));
    // 8 s: the engine looks for a fallback folder for at most 3 s after testing this one.
    host_->RequestAsync(std::move(req), 8000, [this, gen](std::optional<JsonValue> resp) {
        if (gen != folder_gen_) return;
        folder_pending_ = false;
        folder_ = {};
        if (resp && BoolOf(&*resp, "ok", false)) {
            folder_.writable = BoolOf(&*resp, "writable", true);
            folder_.reason = StrOf(&*resp, "reason", "blocked");
            folder_.instead = Wide(StrOf(&*resp, "instead", ""));
            folder_.instead_known = !BoolOf(&*resp, "instead_unchecked", false);
            const JsonValue* code = resp->Find("error_code");
            folder_.cfa = !folder_.writable && StrOf(&*resp, "controlled_folder_access", "") == "block" && code &&
                          code->type == JsonValue::Type::Number && code->num == 2;
        }
        host_->RequestRepaint();
    });
}

void SetupScreen::SetFolderCheckForTest(const FolderCheck& check) {
    ++folder_gen_;
    folder_pending_ = false;
    folder_ = check;
}

void SetupScreen::SetFactsForTest(const ombra::SetupFacts& facts, std::vector<GpuInfo> gpus, const std::wstring& display_owner, double ram_gb) {
    facts_ = facts;
    gpus_ = std::move(gpus);
    display_owner_ = display_owner;
    ram_gb_ = ram_gb;
    Recommend(true);
}

void SetupScreen::SetStorage(const std::string& storage) {
    plan_.storage = storage;
    if (storage == "file" && plan_.file_path.empty()) {
        plan_.file_path = Narrow(SuggestRingFile(ombra::SetupDiskFileBytes(plan_, facts_), &disk_note_));
    }
}

void SetupScreen::ApplyThemePreview() {
    ui_config_.Set("ui.theme", JsonValue::MakeStr(plan_.theme));
    ui_config_.Set("ui.accent", JsonValue::MakeStr(plan_.accent));
    ui_config_.Set("ui.corners", JsonValue::MakeStr(plan_.corners));
    ui_config_.Set("ui.panel_position", JsonValue::MakeStr(plan_.panel_position));
    ui_config_.Set("ui.screen_frame", JsonValue::MakeBool(plan_.screen_frame));
    host_->GetTheme().ApplyUiConfig([this](const char* key) { return ui_config_.Find(key); });
    host_->RequestRepaint();
}

void SetupScreen::Finish() {
    if (recording_) recording_->CancelRecording();
    const JsonValue patch = ombra::SetupPatch(plan_, has_existing_sources_ ? &existing_sources_ : nullptr);
    host_->RequestSetConfigAsync(patch, [this](std::optional<JsonValue> resp) {
        const JsonValue* ok = resp && resp->type == JsonValue::Type::Object ? resp->Find("ok") : nullptr;
        if (ok && ok->type == JsonValue::Type::Bool && ok->b) {
            MarkFirstRunComplete();
            WriteMarker(ombra::SetupCompletedPath());
            host_->SwitchScreen(ActiveScreen::Home);
            return;
        }
        const std::string err = resp ? StrOf(&*resp, "error", "") : "";
        ombra::Log::Warn("setup: set_config failed: %s", err.empty() ? "no answer" : err.c_str());
        // The engine's own errors stay English, like the pipe API.
        host_->ShowModal(Tr(L"Couldn't apply the setup"), resp ? Wide(err) : Tr(L"The engine didn't answer."),
                         false, nullptr);
    });
}

void SetupScreen::Layout(const D2D1_RECT_F& bounds, float dpi_scale) {
    bounds_ = bounds;
    s_ = dpi_scale;
}

void SetupScreen::Draw(Canvas& canvas, const Theme& theme, float dpi_scale) {
    ID2D1DeviceContext* const dc = canvas.native();
    canvas_ = &canvas;
    dc_ = dc;
    theme_ = &theme;
    s_ = dpi_scale;
    live_.clear();
    zones_.clear();
    const paint::Paint p{&canvas, theme, s_};
    p.Fill(bounds_, theme.size.radius_panel() * s_, theme.color.panel);
    p.Stroke(bounds_, theme.size.radius_panel() * s_, theme.color.line);
    DrawHeader();
    if (step_ == 0) DrawRecording();
    else if (step_ == 1) DrawClips();
    else if (step_ == 2) DrawAppearance();
    else DrawSharing();
    dc_ = nullptr;
    canvas_ = nullptr;
}

bool SetupScreen::OnMouseMove(D2D1_POINT_2F pt) {
    mouse_ = pt;
    for (Widget* w : live_) w->OnMouseMove(pt);
    return true;
}

CursorKind SetupScreen::CursorAt(D2D1_POINT_2F pt) const {
    for (const Widget* w : live_) {
        const CursorKind c = w->CursorAt(pt);
        if (c != CursorKind::Arrow) return c;
    }
    for (const Zone& z : zones_)
        if (pt.x >= z.rect.left && pt.x < z.rect.right && pt.y >= z.rect.top && pt.y < z.rect.bottom) return CursorKind::Hand;
    return CursorKind::Arrow;
}

bool SetupScreen::QueryHoverTooltip(std::wstring* text, D2D1_POINT_2F* anchor) const {
    for (const Widget* w : live_)
        if (w->QueryTooltip(text, anchor)) return true;
    return false;
}

bool SetupScreen::OnMouseDown(D2D1_POINT_2F pt) {
    for (Widget* w : live_)
        if (w->OnMouseDown(pt)) return true;
    for (const Zone& z : zones_) {
        if (pt.x >= z.rect.left && pt.x < z.rect.right && pt.y >= z.rect.top && pt.y < z.rect.bottom) {
            const auto fn = z.fn;  // it may change the step; zones_ is rebuilt at the next Draw
            fn();
            return true;
        }
    }
    return false;
}

bool SetupScreen::OnMouseUp(D2D1_POINT_2F pt) {
    bool any = false;
    for (Widget* w : live_) any |= w->OnMouseUp(pt);
    return any;
}

// -- Pieces ---------------------------------------------------------------------------------------

void SetupScreen::DrawHeader() {
    const paint::Paint p{canvas_, *theme_, s_};
    const wchar_t* names[] = {Tr(L"Recording"), Tr(L"Clips"), Tr(L"Appearance"), Tr(L"Reports")};
    const IconType icons[] = {IconType::Record, IconType::Film, IconType::Palette, IconType::Bug};
    constexpr int n = 4;
    const float width = (bounds_.right - bounds_.left) / s_ - 48;
    const float r = 14, pad = 8, margin = 12, y = 18;
    float label_w[n], items = 0;
    for (int i = 0; i < n; ++i) {
        label_w[i] = p.TextW(names[i], TypeRole::Label) / s_ + 1;
        items += 2 * r + pad + label_w[i];
    }
    const float line = (width - items - 2 * (n - 1) * margin) / (n - 1);
    float x = 24;
    const auto& c = theme_->color;
    for (int i = 0; i < n; ++i) {
        const bool done = i < step_, here = i == step_;
        const auto mid = R(x + r, y + r, 0, 0);
        p.Circle(mid.left, mid.top, r * s_, done || here ? c.accent : c.raised);
        if (done) {
            p.Check(mid.left, mid.top, c.on_accent);
        } else {
            auto brush = p.B(here ? c.on_accent : c.text2);
            DrawIcon(dc_, *theme_, icons[i], mid.left, mid.top, 15 * s_, brush.Get());
        }
        p.Text(names[i], TypeRole::Label, R(x + 2 * r + pad, y, label_w[i], 2 * r), here ? c.text : c.text3);
        // A finished step can be gone back to from the header too.
        if (done) {
            const int target = i;
            zones_.push_back({R(x, y, 2 * r + pad + label_w[i], 2 * r), [this, target] { step_ = target; open_row_ = -1; }});
        }
        x += 2 * r + pad + label_w[i] + margin;
        if (i + 1 < n) {
            const auto a = R(x, y + r, 0, 0), b = R(x + line, y + r, 0, 0);
            p.Line(a.left, a.top, b.left, b.top, done ? c.accent : c.line_strong, 1.0f);
            x += line + margin;
        }
    }
}

void SetupScreen::DrawTitle(const std::wstring& title, const std::wstring& sub, float y) {
    const paint::Paint p{canvas_, *theme_, s_};
    const float w = (bounds_.right - bounds_.left) / s_ - 48;
    p.Text(title, TypeRole::Title, R(24, y, w, 24), theme_->color.text);
    p.Text(sub, TypeRole::Body, R(24, y + 25, w, 20), theme_->color.text2);
}

void SetupScreen::DrawCard(float x, float y, float w, float h) {
    const paint::Paint p{canvas_, *theme_, s_};
    const auto r = R(x, y, w, h);
    p.Fill(r, theme_->size.radius_card() * s_, theme_->color.card);
    p.CardEdge(r, theme_->size.radius_card() * s_);
}

void SetupScreen::DrawDisc(float cx, float cy, float r, IconType icon, bool accent) {
    const paint::Paint p{canvas_, *theme_, s_};
    const auto mid = R(cx, cy, 0, 0);
    p.Circle(mid.left, mid.top, r * s_, accent ? theme_->color.accent_soft : theme_->color.raised);
    auto brush = p.B(accent ? theme_->color.accent_text : theme_->color.text);
    DrawIcon(dc_, *theme_, icon, mid.left, mid.top, r * s_, brush.Get());
}

// An icon, a value and one short description; a click opens its controls under it.
constexpr float kRowH = 56, kOpenH = 48;
// The clip folder's warning strip: its padding, and the gap below it.
constexpr float kWarnPad = 12;
// The Clips step: the folder's row, the two cards under it, and the disk replay's path with its note.
constexpr float kFolderRowH = 64, kClipsCardsH = 304, kRingPathH = 56;

// The cards give the warning strip its room, so the step still fits a 1080p panel at 100% unscaled;
// with the disk's path showing too they keep enough for the tiles' text, and the step scales a little.
float SetupScreen::ClipsCardsHeight() const {
    const float give = plan_.storage == "file" ? 40.0f : 66.0f;
    return kClipsCardsH - (std::min)(give, FolderWarnHeight());
}

float SetupScreen::FitScale(const Theme& theme, float panel_height, float dpi_scale) const {
    // Each step's lowest card, in DrawRecording/DrawClips/DrawAppearance, then its gap and footer.
    const float content = step_ == 0 ? 102 + 6 * kRowH + (open_row_ >= 0 ? kOpenH : 0.0f)
                        : step_ == 1 ? 108.0f + kFolderRowH + FolderWarnHeight() + 12 + ClipsCardsHeight()
                        : step_ == 2 ? 112.0f + 360
                                     : 112.0f + 208;
    const float needed = content + 16 + theme.size.control() + 24;
    return dpi_scale * (std::min)(1.0f, panel_height / (needed * dpi_scale));
}

void SetupScreen::DrawRow(float x, float y, float w, int index, IconType icon, const std::wstring& value, const std::wstring& desc) {
    const paint::Paint p{canvas_, *theme_, s_};
    const auto& c = theme_->color;
    const auto row = R(x + 4, y + 3, w - 8, kRowH - 6);
    if (index >= 0 && Hovering(row)) p.Fill(row, theme_->size.radius_control() * s_, c.HoverLayer(1.0f));
    DrawDisc(x + 34, y + kRowH * 0.5f, 18, icon);
    p.Text(value, TypeRole::Label, R(x + 64, y + 10, w - 110, 18), c.text, TextOpts{TextAlign::Leading, false, true});
    p.Text(desc, TypeRole::Caption, R(x + 64, y + 30, w - 110, 16), c.text2, TextOpts{TextAlign::Leading, false, true});
    if (index < 0) return;
    const auto mid = R(x + w - 24, y + kRowH * 0.5f, 0, 0);
    p.Chevron(mid.left, mid.top, open_row_ == index, c.text2);
    zones_.push_back({R(x, y, w, kRowH), [this, index] { open_row_ = open_row_ == index ? -1 : index; }});
}

void SetupScreen::DrawOpenRow(float x, float y, float w, int index) {
    (void)w;
    float ox = x + 64;
    const float h = 36;  // kOpenH leaves the rest below; kRowH's own margin is the gap above
    if (index == 0) {
        std::vector<std::wstring> names;
        int selected = 0;
        const ombra::RecordingGpuCaps* pick = ombra::PickRecordingGpu(facts_.gpus, plan_.adapter);
        for (size_t i = 0; i < gpus_.size(); ++i) {
            names.push_back(ShortGpuName(gpus_[i].name));
            if (pick && gpus_[i].vendor == pick->vendor) selected = static_cast<int>(i);
        }
        if (names.empty()) names.push_back(Tr(L"Automatic"));
        PutMid(Select("gpu", names, selected, 220, [this](int i) {
            if (i < 0 || i >= static_cast<int>(gpus_.size())) return;
            plan_.adapter = gpus_[i].vendor;
            const ombra::RecordingGpuCaps& caps = facts_.gpus[i];
            if ((plan_.codec == "av1" && !caps.av1) || (plan_.codec == "hevc" && !caps.hevc)) plan_.codec = "h264";
        }), ox, y, h);
    } else if (index == 1) {
        static const std::pair<const wchar_t*, const char*> kSizes[] = {{L"Native", "native"}, {L"1440p", "1440p"}, {L"1080p", "1080p"}, {L"720p", "720p"}};
        std::vector<std::wstring> names;
        std::vector<std::string> keys;
        int selected = 0;
        for (const auto& [label, key] : kSizes) {
            const int shortside = key == std::string("1440p") ? 1440 : key == std::string("1080p") ? 1080 : key == std::string("720p") ? 720 : 0;
            if (shortside && shortside >= (std::min)(facts_.width, facts_.height)) continue;  // never scales up
            if (plan_.resolution == key) selected = static_cast<int>(names.size());
            names.push_back(shortside ? std::wstring(label) : TrF(L"Native ({0}p)", {std::to_wstring(facts_.height)}));
            keys.push_back(key);
        }
        ox += PutMid(Select("size", names, selected, 170, [this, keys](int i) {
            if (i >= 0 && i < static_cast<int>(keys.size())) plan_.resolution = keys[i];
        }), ox, y, h) + 8;
        std::vector<int> rates = {30, 60};
        const int display = ombra::ResolveFramerate(0, facts_.display_hz);
        if (display > 60) rates.push_back(display);
        std::vector<std::wstring> labels;
        int sel = 1;
        for (size_t i = 0; i < rates.size(); ++i) {
            labels.push_back(std::to_wstring(rates[i]));
            if (rates[i] == plan_.framerate) sel = static_cast<int>(i);
        }
        PutMid(Seg("fps", labels, sel, [this, rates](int i) { plan_.framerate = rates[i]; }), ox, y, h);
    } else if (index == 2) {
        const ombra::RecordingGpuCaps* pick = ombra::PickRecordingGpu(facts_.gpus, plan_.adapter);
        // Only what the picked GPU records, in the Settings order: AV1, HEVC, H.264.
        std::vector<std::string> values;
        if (!pick || pick->av1) values.push_back("av1");
        if (!pick || pick->hevc) values.push_back("hevc");
        values.push_back("h264");
        std::vector<std::wstring> codecs;
        int codec_sel = static_cast<int>(values.size()) - 1;
        for (size_t i = 0; i < values.size(); ++i) {
            codecs.push_back(values[i] == "av1" ? L"AV1" : values[i] == "hevc" ? L"HEVC" : L"H.264");
            if (values[i] == plan_.codec) codec_sel = static_cast<int>(i);
        }
        ox += PutMid(Select("codec", codecs, codec_sel, 88, [this, values](int i) {
            if (i >= 0 && i < static_cast<int>(values.size())) plan_.codec = values[i];
        }), ox, y, h) + 8;
        static const char* kRates[] = {"vbr", "cbr", "cqp"};
        int rc = 0;
        for (int i = 0; i < 3; ++i) if (plan_.rate_control == kRates[i]) rc = i;
        ox += PutMid(Select("rate", {L"VBR", L"CBR", L"CQP"}, rc, 80, [this](int i) { if (i >= 0 && i < 3) plan_.rate_control = kRates[i]; }), ox, y, h) + 8;
        auto& mbps = Get<StepperControl>("mbps");
        mbps.value = std::round(ombra::SetupBitrateKbps(plan_, facts_) / 1000.0);
        mbps.min = 1;
        mbps.max = 200;
        mbps.step = 1;
        mbps.unit = L"Mbps";
        mbps.on_change = [this](double v) {
            plan_.preset = "custom";
            plan_.custom_kbps = static_cast<int>(v * 1000.0);
        };
        ox += PutMid(mbps, ox, y, h) + 4;
        // A bitrate set by hand stops following the size and frame rate; this hands it back.
        if (plan_.preset == "custom") {
            auto& reset = Get<IconButtonControl>("mbps_reset");
            reset.glyph = IconButtonControl::Glyph::Reset;
            reset.tooltip = Tr(L"Back to the recommended bitrate");
            reset.on_click = [this] {
                plan_.preset = ombra::RecommendSetup(facts_).preset;
                plan_.custom_kbps = 0;
            };
            PutMid(reset, ox, y, h);
        }
    } else if (index == 3) {
        static const double kLengths[] = {30, 60, 120, 300};
        int sel = 1;
        for (int i = 0; i < 4; ++i) if (plan_.seconds == kLengths[i]) sel = i;
        PutMid(Seg("length", {TrF(L"{0} s", {L"30"}), TrF(L"{0} min", {L"1"}), TrF(L"{0} min", {L"2"}), TrF(L"{0} min", {L"5"})}, sel, [this](int i) { plan_.seconds = kLengths[i]; }), ox, y, h);
    } else if (index == 4) {
        PutMid(Seg("when", {Tr(L"Always"), Tr(L"Only in games")}, plan_.mode == "game" ? 1 : 0, [this](int i) { plan_.mode = i == 1 ? "game" : "desktop"; }), ox, y, h);
    }
}

void SetupScreen::DrawLane(float x, float y, float w, float h, std::vector<IconType> icons, const std::wstring& name, float seed, bool selected) {
    const paint::Paint p{canvas_, *theme_, s_};
    const auto& c = theme_->color;
    const auto box = R(x, y, w, h);
    p.Fill(box, theme_->size.radius_inner() * s_, selected ? c.accent_soft : c.HoverLayer(1.0f));
    p.Stroke(box, theme_->size.radius_inner() * s_, selected ? c.accent_line : c.line);
    const auto ink = selected ? c.accent_text : c.text2;
    auto brush = p.B(ink);
    float ix = x + 8;
    for (IconType icon : icons) {
        const auto mid = R(ix + 7, y + h * 0.5f, 0, 0);
        DrawIcon(dc_, *theme_, icon, mid.left, mid.top, 14 * s_, brush.Get());
        ix += 18;
    }
    const float tw = p.TextW(name, TypeRole::Caption) / s_ + 1;
    p.Text(name, TypeRole::Caption, R(ix + 2, y, tw, h), selected ? c.text : c.text2);
    // A fixed pattern, not the person's audio: it only says "sound lives here".
    int i = 0;
    for (float wx = ix + tw + 14; wx < x + w - 8; wx += 4, ++i) {
        const float k = std::fabs(std::sin(i * 0.7f + seed) * std::cos(i * 0.23f + seed * 2.0f));
        const float bar = (h - 8) * (0.2f + 0.8f * k);
        const auto a = R(wx, y + (h - bar) * 0.5f, 0, bar);
        p.Line(a.left, a.top, a.left, a.bottom, ink, 1.5f);
    }
}

constexpr float kLanesH = 48;

void SetupScreen::DrawTrackTile(float x, float y, float w, float h, const std::wstring& title, bool merged, bool selected, bool recommended, std::function<void()> fn) {
    const paint::Paint p{canvas_, *theme_, s_};
    const auto& c = theme_->color;
    const auto box = R(x, y, w, h);
    const float r = theme_->size.radius_card() * s_;
    if (selected) p.Fill(box, r, c.accent_soft);
    else if (Hovering(box)) p.Fill(box, r, c.HoverLayer(1.0f));
    p.Stroke(box, r, selected ? c.accent_line : c.line, selected ? 1.5f : 1.0f);
    p.Text(title, TypeRole::Label, R(x + 12, y + 10, w - 24, 18), c.text);
    if (recommended) {
        const std::wstring tag = Tr(L"Recommended");
        const float tw = p.TextW(tag, TypeRole::Caption) / s_ + 1;
        p.Text(tag, TypeRole::Caption, R(x + w - 12 - tw, y + 10, tw, 18), c.success);
    }
    if (merged) {
        DrawLane(x + 12, y + 34, w - 24, h - 44, {IconType::Volume, IconType::Mic}, Tr(L"Desktop + Mic"), 0.4f, selected);
    } else {
        const float lane = (h - 44 - 4) * 0.5f;
        DrawLane(x + 12, y + 34, w - 24, lane, {IconType::Volume}, Tr(L"Desktop"), 1.3f, selected);
        DrawLane(x + 12, y + 34 + lane + 4, w - 24, lane, {IconType::Mic}, Tr(L"Mic"), 2.9f, selected);
    }
    zones_.push_back({box, std::move(fn)});
}

void SetupScreen::DrawStoreTile(float x, float y, float w, float h, IconType icon, const std::wstring& name, const std::wstring& fact, bool selected, bool recommended, std::function<void()> fn) {
    const paint::Paint p{canvas_, *theme_, s_};
    const auto& c = theme_->color;
    const auto box = R(x, y, w, h);
    const float r = theme_->size.radius_card() * s_;
    if (selected) p.Fill(box, r, c.accent_soft);
    else if (Hovering(box)) p.Fill(box, r, c.HoverLayer(1.0f));
    p.Stroke(box, r, selected ? c.accent_line : c.line, selected ? 1.5f : 1.0f);
    DrawDisc(x + 30, y + h * 0.5f, 18, icon, selected);
    // The name and the fact's lines, centred on the disc.
    const TextOpts wrap{TextAlign::Leading, true, false, false};
    const float fact_h = (std::min)(48.0f, theme_->MeasureText(theme_->Font(TypeRole::Caption, wrap), fact, (w - 66) * s_).height / s_ + 1);
    const float ty = y + (h - 20 - fact_h) * 0.5f;
    p.Text(name, TypeRole::Label, R(x + 58, ty, w - 66, 18), c.text);
    if (recommended) {
        const std::wstring tag = Tr(L"Recommended");
        const float tw = p.TextW(tag, TypeRole::Caption) / s_ + 1;
        p.Text(tag, TypeRole::Caption, R(x + w - 10 - tw, ty, tw, 18), c.success);
    }
    p.Text(fact, TypeRole::Caption, R(x + 58, ty + 20, w - 66, fact_h), c.text2, wrap);
    zones_.push_back({box, std::move(fn)});
}

void SetupScreen::DrawKeysFoot() {
    const paint::Paint p{canvas_, *theme_, s_};
    const float ch = theme_->size.control();
    const float by = (bounds_.bottom - bounds_.top) / s_ - 24 - ch;
    float kx = 24;
    const auto piece = [&](IconType icon, const std::wstring& text, const std::string& name, std::string* spec, const std::string* other) {
        auto brush = p.B(theme_->color.text2);
        const auto mid = R(kx + 7, by + ch * 0.5f, 0, 0);
        DrawIcon(dc_, *theme_, icon, mid.left, mid.top, 14 * s_, brush.Get());
        kx += 20;
        const float w = p.TextW(text, TypeRole::Body) / s_ + 1;
        p.Text(text, TypeRole::Body, R(kx, by, w, ch), theme_->color.text2);
        kx += w + 12;
        // Just the keys, as in Settings: the control's hover layer and hand cursor say it's editable.
        auto& field = KeyField(name, spec, other);
        kx += PutMid(field, kx, by, ch) + 16;
    };
    piece(IconType::Save, Tr(L"Save a clip"), "key_save", &plan_.hotkey_save, &plan_.hotkey_overlay);
    piece(IconType::Sliders, Tr(L"Open this panel"), "key_overlay", &plan_.hotkey_overlay, &plan_.hotkey_save);
}

void SetupScreen::DrawFootButtons(const std::wstring& primary, std::function<void()> on_primary, bool back) {
    const float W = (bounds_.right - bounds_.left) / s_, ch = theme_->size.control();
    const float by = (bounds_.bottom - bounds_.top) / s_ - 24 - ch;
    const LayoutContext ctx{s_, theme_};
    auto& go = Button("primary", primary, ButtonControl::Kind::Primary, std::move(on_primary));
    float right = W - 24 - go.Measure(LayoutConstraints{}, ctx).width / s_;
    Put(go, right, by);
    if (back) {
        auto& b = Button("back", Tr(L"Back"), ButtonControl::Kind::Secondary, [this] { --step_; open_row_ = -1; });
        right -= 8 + b.Measure(LayoutConstraints{}, ctx).width / s_;
        Put(b, right, by);
    }
}

// -- Step 1 ---------------------------------------------------------------------------------------

void SetupScreen::DrawRecording() {
    const paint::Paint p{canvas_, *theme_, s_};
    const auto& c = theme_->color;
    const float W = (bounds_.right - bounds_.left) / s_, cw = W - 48, gap = 12, lw = cw * 0.55f, rw = cw - lw - gap;

    const ombra::RecordingGpuCaps* pick = ombra::PickRecordingGpu(facts_.gpus, plan_.adapter);
    std::wstring gpu_name = Tr(L"Automatic"), gpu_full;
    for (const GpuInfo& g : gpus_)
        if (pick && g.vendor == pick->vendor) { gpu_full = g.name; gpu_name = ShortGpuName(g.name); }
    const std::wstring ram = TrF(L"{0} GB", {ombra::FormatDecimal(ram_gb_, 1)});
    // No GPU named when the engine's status didn't arrive in time (Open(nullptr, ...)): the row says
    // "Automatic", the sentence just leaves the GPU out rather than read "your Automatic".
    const std::wstring hz = std::to_wstring(facts_.display_hz);
    DrawTitle(Tr(L"Recommended for this PC"),
              gpu_full.empty() ? TrF(L"Picked for your {0} Hz monitor and {1} of memory.", {hz, ram})
                               : TrF(L"Picked for your {0}, {1} Hz monitor and {2} of memory.",
                                     {pick->vendor == "cpu" ? std::wstring(L"CPU") : gpu_name, hz, ram}),
              54);

    const float top = 102, open_h = open_row_ >= 0 ? kOpenH : 0.0f, h = 6 * kRowH + open_h;
    DrawCard(24, top, lw, h);

    const std::wstring gpu_desc = pick && pick->vendor == "cpu" ? Tr(L"No video encoder on a GPU, so the CPU records")
                                : !display_owner_.empty() && display_owner_ != gpu_full ? Tr(L"Your monitor is on another GPU, so frames cross over")
                                : Tr(L"Records on the GPU your monitor is connected to");
    const ombra::VideoSize out = ombra::ResolveOutputSize(static_cast<uint32_t>(facts_.width), static_cast<uint32_t>(facts_.height), plan_.resolution);
    const std::wstring picture = TrF(L"{0}p, {1} fps", {std::to_wstring((std::min)(out.width, out.height)), std::to_wstring(plan_.framerate)});
    const std::wstring mbps = TrF(L"{0} Mbps", {std::to_wstring(static_cast<int>(std::round(ombra::SetupBitrateKbps(plan_, facts_) / 1000.0)))});
    const std::wstring codec = plan_.codec == "av1" ? L"AV1" : plan_.codec == "hevc" ? L"HEVC" : L"H.264";
    const std::wstring quality_desc = plan_.rate_control == "cqp" ? Tr(L"Quality stays fixed, so a busy scene can shorten the replay")
                                    : plan_.preset == "custom" ? Tr(L"Your bitrate: it won't follow size or frame rate")
                                    : plan_.codec == "av1"  ? Tr(L"Sharper clips at the same size")
                                    : plan_.codec == "hevc" ? Tr(L"Smaller clips; Windows needs the HEVC Video Extensions")
                                                            : Tr(L"Plays on anything");
    const int secs = static_cast<int>(plan_.seconds);
    const std::wstring length =
        secs < 60 ? ombra::TrNF(secs, L"Last {0} second", L"Last {0} seconds", {std::to_wstring(secs)})
                  : ombra::TrNF(secs / 60, L"Last {0} minute", L"Last {0} minutes", {std::to_wstring(secs / 60)});
    const std::wstring memory = FormatMemory(static_cast<double>(ombra::SetupMemoryBytes(plan_, facts_)));

    float y = top;
    const auto row = [&](int index, IconType icon, const std::wstring& value, const std::wstring& desc) {
        if (index > 0) {
            const auto a = R(24 + 16, y, lw - 32, 0);
            p.Line(a.left, a.top, a.right, a.top, c.line, 1.0f);
        }
        DrawRow(24, y, lw, index, icon, value, desc);
        y += kRowH;
        if (open_row_ == index) {
            DrawOpenRow(24, y, lw, index);
            y += open_h;
        }
    };
    row(0, IconType::Zap, gpu_name, gpu_desc);
    row(1, IconType::Monitor, picture, Tr(L"Your full screen, smooth enough for clips"));
    row(2, IconType::Gauge, codec + L", " + mbps, quality_desc);
    row(3, IconType::Replay, length, TrF(L"Uses up to {0} of your memory", {memory}));
    row(4, IconType::Gamepad2, plan_.mode == "game" ? Tr(L"Only in games") : Tr(L"Always ready"),
        plan_.mode == "game" ? Tr(L"Nothing records until a game is running") : Tr(L"Or only while a game is running"));
    {
        const auto a = R(24 + 16, y, lw - 32, 0);
        p.Line(a.left, a.top, a.right, a.top, c.line, 1.0f);
        DrawRow(24, y, lw, -1, IconType::Power, Tr(L"Start with Windows"), Tr(L"Ready when a game starts"));
        PutMid(Switch("autostart", plan_.autostart, [this](bool on) { plan_.autostart = on; }), 24 + lw - 16 - 36, y, kRowH);
    }

    const float rx = 24 + lw + gap;
    DrawCard(rx, top, rw, h);
    p.Text(Tr(L"Audio in your clips"), TypeRole::Label, R(rx + 16, top + 14, rw - 32, 18), c.text);
    float ax = rx + 16;
    auto& desktop = Get<ToggleChipControl>("desktop");
    desktop.label = Tr(L"Desktop");
    desktop.icon = IconType::Volume;
    desktop.on = plan_.desktop_audio;
    desktop.on_change = [this](bool on) { plan_.desktop_audio = on; };
    ax += PutMid(desktop, ax, top + 40, 32) + 8;
    auto& mic = Get<ToggleChipControl>("mic");
    mic.label = Tr(L"Microphone");
    mic.icon = IconType::Mic;
    mic.on = plan_.mic;
    mic.on_change = [this](bool on) { plan_.mic = on; };
    PutMid(mic, ax, top + 40, 32);
    const float tiles = top + 80;
    if (plan_.desktop_audio && plan_.mic) {
        const float tile_h = (top + h - 16 - tiles - 8) * 0.5f;
        DrawTrackTile(rx + 16, tiles, rw - 32, tile_h, Tr(L"Together in one track"), true, plan_.one_track, true, [this] { plan_.one_track = true; });
        DrawTrackTile(rx + 16, tiles + tile_h + 8, rw - 32, tile_h, Tr(L"Separate tracks"), false, !plan_.one_track, false, [this] { plan_.one_track = false; });
    } else if (plan_.desktop_audio || plan_.mic) {
        DrawLane(rx + 16, tiles, rw - 32, kLanesH, {plan_.mic ? IconType::Mic : IconType::Volume}, plan_.mic ? Tr(L"Mic") : Tr(L"Desktop"), 1.3f, true);
    } else {
        p.Text(Tr(L"Clips will have no sound."), TypeRole::Body, R(rx + 16, tiles, rw - 32, 24), c.text2);
    }

    DrawKeysFoot();
    DrawFootButtons(Tr(L"Next"), [this] { step_ = 1; open_row_ = -1; }, false);
    const LayoutContext ctx{s_, theme_};
    // A clip folder that refuses files stops it on Clips, where the warning says so.
    auto& rec = Button("recommended", Tr(L"Use recommended"), ButtonControl::Kind::Secondary, [this] {
        Recommend(true);
        step_ = folder_.writable && !folder_pending_ ? 3 : 1;
        open_row_ = -1;
    });
    const float ch = theme_->size.control(), by = (bounds_.bottom - bounds_.top) / s_ - 24 - ch;
    const float next_w = Get<ButtonControl>("primary").Measure(LayoutConstraints{}, ctx).width / s_;
    Put(rec, W - 24 - next_w - 8 - rec.Measure(LayoutConstraints{}, ctx).width / s_, by);
}

// -- Step 2 ---------------------------------------------------------------------------------------

std::array<D2D1_RECT_F, 6> SetupScreen::NotifySlots(float w, float h, bool attached) {
    // One size for all six, so no choice can reach its neighbour; the gap holds two attached fillets.
    const float m = attached ? 0.0f : 8.0f, gap = 20, sh = 36, sw = (std::min)(w * 0.28f, (w - 2 * m - 2 * gap) / 3);
    std::array<D2D1_RECT_F, 6> slots;
    for (int i = 0; i < 6; ++i) {
        const int col = i % 3;
        const float x = col == 0 ? m : col == 1 ? (w - sw) / 2 : w - m - sw, y = i < 3 ? m : h - m - sh;
        slots[i] = D2D1::RectF(x, y, x + sw, y + sh);
    }
    return slots;
}

// A small screen with the notification where it will show, attached or floating as the config has it.
void SetupScreen::DrawNotifyPicture(float x, float y, float w, float h) {
    const paint::Paint p{canvas_, *theme_, s_};
    const auto& c = theme_->color;
    const bool attached = StrOf(&ui_config_, "ui.toast_attach", "attached") == "attached";
    const auto screen = R(x, y, w, h);
    const float r = theme_->size.radius_control() * s_;
    const float edge_r = (std::min)(ToastCard::EdgeRadius(*theme_, s_), 9 * s_);
    // As in Settings: an attached card is the panel's colour, so the screen behind it is another
    // one, and the screen's round corners cut what sits in them.
    p.Fill(screen, r, attached ? c.raised : c.panel);
    ComPtr<ID2D1RoundedRectangleGeometry> clip;
    if (attached) {
        ComPtr<ID2D1Factory> factory;
        dc_->GetFactory(&factory);
        factory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(screen, r, r), &clip);
    }
    if (clip) dc_->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), clip.Get()), nullptr);
    static const char* const kPlaces[] = {"top_left", "top_center", "top_right", "bottom_left", "bottom_center", "bottom_right"};
    const auto slots = NotifySlots(w, h, attached);
    for (int i = 0; i < 6; ++i) {
        const auto& slot = slots[i];
        const float bx = x + slot.left, by = y + slot.top, bw = slot.right - slot.left, bh = slot.bottom - slot.top;
        const auto box = R(bx, by, bw, bh);
        const bool chosen = plan_.toast_position == kPlaces[i];
        // The whole sixth is the click target, not just the slot.
        const auto cell = R(x + w * (i % 3) / 3, i < 3 ? y : y + h * 0.5f, w / 3, h * 0.5f);
        zones_.push_back({cell, [this, key = std::string(kPlaces[i])] { plan_.toast_position = key; }});
        const float a = plan_.toasts ? 1.0f : 0.4f;
        const float fill = chosen ? a : a * (Hovering(cell) ? 0.75f : 0.45f);
        if (attached) {
            if (const auto path = AttachedToastPath(dc_, ParseToastSpot(kPlaces[i]), box, edge_r))
                dc_->FillGeometry(path.Get(), p.B(paint::Faded(c.panel, fill)).Get());
        } else if (chosen) {
            p.Fill(box, r, paint::Faded(c.raised, a));
            p.Stroke(box, r, paint::Faded(c.line_strong, a));
        } else {
            if (Hovering(cell)) p.Fill(box, r, c.HoverLayer(1.0f));
            p.Stroke(box, r, paint::Faded(c.line_strong, a));
        }
        if (!chosen) continue;
        const std::wstring saved = Tr(L"Clip saved");
        if (p.TextW(saved, TypeRole::Caption) > (bw - 42) * s_) {  // no room beside the check mark: the words alone
            p.Text(saved, TypeRole::Caption, R(bx + 6, by, bw - 12, bh), paint::Faded(c.text, a), TextOpts{TextAlign::Center, false, true});
            continue;
        }
        const auto mid = R(bx + 20, by + bh * 0.5f, 0, 0);
        p.Circle(mid.left, mid.top, 10 * s_, paint::Faded(c.accent_soft, a));
        p.Check(mid.left, mid.top, paint::Faded(c.accent_text, a));
        p.Text(saved, TypeRole::Caption, R(bx + 36, by, bw - 42, bh), paint::Faded(c.text, a), TextOpts{TextAlign::Leading, false, true});
    }
    if (clip) dc_->PopLayer();
    p.Stroke(screen, r, c.line_strong);
}

namespace {

std::wstring FolderWarnTitle(const SetupScreen::FolderCheck& check) {
    const std::string& reason = check.reason;
    if (check.cfa) return Tr(L"Windows Security blocks Ombra here");
    if (reason == "full") return Tr(L"This drive is full");
    if (reason == "missing") return Tr(L"Ombra can't create this folder");
    if (reason == "read_only") return Tr(L"This folder is read-only");
    return Tr(L"Saving here is blocked");
}

// `fits`: the line has room for this text; a long fallback path is shortened in the middle, so its
// last folders stay readable wherever the translation puts it.
std::wstring FolderWarnBody(const SetupScreen::FolderCheck& check, const std::function<bool(const std::wstring&)>& fits) {
    if (!check.instead.empty()) {
        const auto say = [](const std::wstring& path) { return TrF(L"Clips will go to {0} instead.", {path}); };
        return say(ShortenPath(check.instead, [&](const std::wstring& path) { return fits(say(path)); }));
    }
    if (check.cfa) return Tr(L"Allow Ombra, or pick another folder.");  // beside the Allow Ombra button
    return check.instead_known ? Tr(L"No other folder takes clips either. Pick another one.")
                               : Tr(L"Pick another folder.");
}

}  // namespace

// Under the clip folder's row while the engine says that folder refuses a file; 0 otherwise.
float SetupScreen::FolderWarnHeight() const {
    if (folder_.writable) return 0.0f;
    return kWarnPad + LineHeight(TypeRole::Label) + 2 + LineHeight(TypeRole::Body) + kWarnPad + kWarnPad;
}

// Controlled Folder Access has no page of its own to link: Ransomware protection holds "Allow an
// app through Controlled folder access", whose Recently blocked apps lists ombra.exe after the
// check. The folder is tested again when the user comes back, since only a write can tell.
void SetupScreen::OpenWindowsSecurity() {
    if (NativeWindowBlocked(L"Windows Security (Ransomware protection)")) return;
    host_->OpenExternalWindow(
        [] {
            const auto r = reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", L"windowsdefender://ransomwareprotection/",
                                                                   nullptr, nullptr, SW_SHOWNORMAL));
            if (r <= 32) ombra::Log::Warn("setup: Windows Security didn't open (%lld)", static_cast<long long>(r));
            return r > 32;
        },
        [this] { CheckFolderAsync(true); });
}

// Why the folder refuses and where clips go instead; the text lines up with the row's label.
void SetupScreen::DrawFolderWarn(float x, float y, float w) {
    const paint::Paint p{canvas_, *theme_, s_};
    const auto& c = theme_->color;
    const float ic = 16, gap = 12, lh_label = LineHeight(TypeRole::Label), lh_body = LineHeight(TypeRole::Body);
    const auto box = R(x, y, w, FolderWarnHeight() - kWarnPad);
    const float r = theme_->size.radius_control() * s_;
    p.Fill(box, r, paint::Faded(c.warning, 0.10f));
    p.Stroke(box, r, paint::Faded(c.warning, 0.35f));
    auto warn = p.B(c.warning);
    const auto mid = R(x + kWarnPad + ic * 0.5f, y + kWarnPad + lh_label * 0.5f, 0, 0);
    DrawIcon(dc_, *theme_, IconType::Alert, mid.left, mid.top, ic * s_, warn.Get());
    const float tx = x + kWarnPad + ic + gap;
    float tw = w - kWarnPad - ic - gap - kWarnPad;
    const TextOpts one_line{TextAlign::Leading, false, true};
    if (folder_.cfa) {  // the way out is Windows Security's, so the strip offers it
        auto& b = Button("cfa_allow", Tr(L"Allow Ombra"), ButtonControl::Kind::Secondary, [this] { OpenWindowsSecurity(); });
        b.in_row = true;
        const float bw = b.Measure(LayoutConstraints{}, LayoutContext{s_, theme_}).width / s_;
        Put(b, x + w - kWarnPad - bw, y + kWarnPad + (lh_label + 2 + lh_body - theme_->size.control_sm()) * 0.5f);
        tw -= bw + gap;
    }
    p.Text(FolderWarnTitle(folder_), TypeRole::Label, R(tx, y + kWarnPad, tw, lh_label), c.warning, one_line);
    const auto fits = [&](const std::wstring& text) { return p.TextW(text, TypeRole::Body) <= tw * s_; };
    p.Text(FolderWarnBody(folder_, fits), TypeRole::Body, R(tx, y + kWarnPad + lh_label + 2, tw, lh_body), c.text2, one_line);
}

void SetupScreen::DrawClips() {
    const paint::Paint p{canvas_, *theme_, s_};
    const auto& c = theme_->color;
    const float W = (bounds_.right - bounds_.left) / s_, cw = W - 48, gap = 12;
    DrawTitle(Tr(L"Your clips"), Tr(L"Where they go, and where the replay waits until you save."), 54);
    const float top = 108;
    const bool disk = plan_.storage == "file";
    const float warn_h = FolderWarnHeight(), h1 = kFolderRowH + warn_h;
    DrawCard(24, top, cw, h1);
    DrawDisc(24 + 34, top + kFolderRowH * 0.5f, 18, IconType::Folder);
    const TextOpts one_line{TextAlign::Leading, false, true};
    const std::wstring folder_name = Tr(L"Clip folder");
    const float name_w = (std::min)(160.0f, (std::max)(p.TextW(folder_name, TypeRole::Label), p.TextW(output_free_, TypeRole::Caption)) / s_ + 1);
    const float path_x = 24 + 64 + name_w + 20;
    p.Text(folder_name, TypeRole::Label, R(24 + 64, top + 14, name_w, 18), c.text, one_line);
    p.Text(output_free_, TypeRole::Caption, R(24 + 64, top + 33, name_w, 16), c.text2, one_line);
    // The switch sits at the row's end with its label beside it; the path takes what is left.
    const std::wstring per_game = Tr(L"A folder per game");
    const float label_w = (std::min)(190.0f, p.TextW(per_game, TypeRole::Label) / s_ + 1);
    const float switch_x = 24 + cw - 16 - 36, label_x = switch_x - 12 - label_w, line_x = label_x - 16;
    auto& folder = Get<PathControl>("folder");
    folder.path = output_root_shown_;
    folder.width_dip = line_x - 16 - path_x;
    folder.on_browse = [this] {
        const std::wstring picked = PickFolderDialog(host_->OwnerWindow(), output_root_shown_);
        if (picked.empty()) return;
        output_root_shown_ = picked;
        plan_.output_root = Narrow(picked);
        output_free_ = FreeOn(picked);
        CheckFolderAsync(true);
    };
    PutMid(folder, path_x, top, kFolderRowH);
    {
        const auto a = R(line_x, top + 16, 0, kFolderRowH - 32);
        p.Line(a.left, a.top, a.left, a.bottom, c.line, 1.0f);
    }
    p.Text(per_game, TypeRole::Label, R(label_x, top, label_w, kFolderRowH), c.text, one_line);
    PutMid(Switch("per_game", plan_.per_game_folders, [this](bool on) { plan_.per_game_folders = on; }), switch_x, top, kFolderRowH);
    if (warn_h > 0) DrawFolderWarn(24 + 16, top + kFolderRowH, cw - 32);

    // The right card's picture is a screen wide enough for three notifications side by side.
    const float lw = cw * 0.42f, rw = cw - lw - gap, sy = top + h1 + gap, sh = ClipsCardsHeight();
    const float ty = sy + 40, tw = lw - 32, th = (sh - 40 - 16 - 8 - (disk ? kRingPathH : 0.0f)) * 0.5f;
    DrawCard(24, sy, lw, sh);
    p.Text(Tr(L"Keep the replay in"), TypeRole::Label, R(24 + 16, sy + 14, tw, 18), c.text);
    ombra::SetupPlan in_memory = plan_;
    in_memory.storage = "ram";
    DrawStoreTile(24 + 16, ty, tw, th, IconType::Zap, Tr(L"Memory"),
                  TrF(L"Up to {0}. Nothing is written until you save.", {FormatMemory(static_cast<double>(ombra::SetupMemoryBytes(in_memory, facts_)))}),
                  !disk, true, [this] { SetStorage("ram"); });
    wchar_t gb_hour[32];
    swprintf_s(gb_hour, L"%.0f", ombra::SetupBitrateKbps(plan_, facts_) * 1000.0 / 8.0 * 3600.0 / 1e9);
    const std::wstring fact = TrF(L"For very long replays. Writes about {0} GB an hour, all the time.", {gb_hour});
    DrawStoreTile(24 + 16, ty + th + 8, tw, th, IconType::Save, Tr(L"Disk"), fact, disk, false, [this] { SetStorage("file"); });
    if (disk) {
        const float py = ty + 2 * th + 8 + 8;
        auto& ring = Get<PathControl>("ring");
        ring.path = Wide(plan_.file_path);
        ring.width_dip = tw;
        ring.on_browse = [this] {
            const std::wstring picked = PickFolderDialog(host_->OwnerWindow(), L"");
            if (picked.empty()) return;
            plan_.file_path = Narrow(picked + L"\\ring.dat");
            disk_note_.clear();
        };
        PutMid(ring, 24 + 16, py, 32);
        p.Text(disk_note_, TypeRole::Caption, R(24 + 16, py + 34, tw, 16), c.text2, one_line);
    }

    const float rx = 24 + lw + gap;
    DrawCard(rx, sy, rw, sh);
    DrawDisc(rx + 30, sy + 28, 14, IconType::Bell);
    p.Text(Tr(L"Notifications"), TypeRole::Label, R(rx + 52, sy + 10, rw - 110, 18), c.text, one_line);
    p.Text(Tr(L"When a clip saves"), TypeRole::Caption, R(rx + 52, sy + 29, rw - 110, 16), c.text2, one_line);
    PutMid(Switch("toasts", plan_.toasts, [this](bool on) { plan_.toasts = on; }), rx + rw - 16 - 36, sy + 6, 44);
    const float screen_h = sh - 56 - 30, screen_w = (std::min)(rw - 32, screen_h * 3.0f);
    DrawNotifyPicture(rx + (rw - screen_w) * 0.5f, sy + 56, screen_w, screen_h);
    p.Text(Tr(L"Click a place to move it."), TypeRole::Caption, R(rx + 16, sy + sh - 28, rw - 32, 24), c.text2, TextOpts{TextAlign::Center});

    DrawFootButtons(Tr(L"Next"), [this] { step_ = 2; open_row_ = -1; }, true);
}

// -- Step 3 ---------------------------------------------------------------------------------------

void SetupScreen::DrawThemeTile(float x, float y, float w, float h, ThemeMode mode, const std::wstring& name, const std::string& key,
                                bool split) {
    const paint::Paint p{canvas_, *theme_, s_};
    const auto& c = theme_->color;
    const bool selected = plan_.theme == key;
    const auto box = R(x, y, w, h);
    const float r = theme_->size.radius_card() * s_;
    if (selected) p.Fill(box, r, c.accent_soft);
    else if (Hovering(box)) p.Fill(box, r, c.HoverLayer(1.0f));
    p.Stroke(box, r, selected ? c.accent_line : c.line, selected ? 1.5f : 1.0f);
    const float ax = x + 10, ay = y + 10, aw = w - 20, ah = h - 42;
    const auto art = [&](ThemeMode m) {
        Theme mini;
        mini.ApplyMode(m);
        mini.ApplyAccentKey(plan_.accent);
        p.Fill(R(ax, ay, aw, ah), theme_->size.radius_control() * s_, mini.color.panel);
        const float cx = ax + 8, cy = ay + 8, cw = aw - 16, ch = ah - 16;
        p.Fill(R(cx, cy, cw, ch), theme_->size.radius_inner() * s_, mini.color.card);
        p.Fill(R(cx + 8, cy + 8, cw * 0.45f, 6), 3 * s_, mini.color.text);
        p.Fill(R(cx + 8, cy + 20, cw * 0.65f, 5), 2.5f * s_, mini.color.text3);
        p.Fill(R(cx + 8, cy + ch - 18, std::min(44.0f, cw * 0.45f), 10), 5 * s_, mini.color.accent);
        p.Fill(R(cx + cw - 30, cy + ch - 18, 22, 10), 5 * s_, mini.color.accent);
    };
    if (split) {
        const float mid = ax + aw * 0.5f;
        dc_->PushAxisAlignedClip(R(ax, ay, mid - ax, ah), D2D1_ANTIALIAS_MODE_ALIASED);
        art(ThemeMode::Dark);
        dc_->PopAxisAlignedClip();
        dc_->PushAxisAlignedClip(R(mid, ay, ax + aw - mid, ah), D2D1_ANTIALIAS_MODE_ALIASED);
        art(ThemeMode::Light);
        dc_->PopAxisAlignedClip();
    } else {
        art(mode);
    }
    p.Text(name, TypeRole::Label, R(x + 12, y + h - 30, w - 24, 22), c.text);
    zones_.push_back({box, [this, key] { plan_.theme = key; ApplyThemePreview(); }});
}

void SetupScreen::DrawCornerTile(float x, float y, float w, float h, float radius, const std::wstring& name, const std::string& key) {
    const paint::Paint p{canvas_, *theme_, s_};
    const auto& c = theme_->color;
    const bool selected = plan_.corners == key;
    const auto box = R(x, y, w, h);
    const float r = theme_->size.radius_card() * s_;
    if (selected) p.Fill(box, r, c.accent_soft);
    else if (Hovering(box)) p.Fill(box, r, c.HoverLayer(1.0f));
    p.Stroke(box, r, selected ? c.accent_line : c.line, selected ? 1.5f : 1.0f);
    const float side = h - 24;  // a square; Round's radius makes it a circle
    const auto art = R(x + 12, y + 12, side, side);
    p.Fill(art, std::min(radius, side * 0.5f) * s_, c.raised);
    p.Stroke(art, std::min(radius, side * 0.5f) * s_, c.text3, 1.5f);
    p.Text(name, TypeRole::Label, R(x + 12 + side + 10, y, w - side - 26, h), c.text);
    zones_.push_back({box, [this, key] { plan_.corners = key; ApplyThemePreview(); }});
}

void SetupScreen::DrawAppearance() {
    const paint::Paint p{canvas_, *theme_, s_};
    const auto& c = theme_->color;
    const float W = (bounds_.right - bounds_.left) / s_, cw = W - 48, gap = 12, lw = cw * 0.58f, rw = cw - lw - gap;
    DrawTitle(Tr(L"Make it yours"), Tr(L"Changes show right away. There's more in Settings > Appearance."), 54);
    const float top = 112, h = 360;
    DrawCard(24, top, lw, h);
    p.Text(Tr(L"Theme"), TypeRole::Label, R(24 + 16, top + 14, lw - 32, 18), c.text);
    const float tw = (lw - 32 - 24) / 3, th = 140;
    DrawThemeTile(24 + 16, top + 40, tw, th, ThemeMode::Dark, Tr(L"Dark"), "dark");
    DrawThemeTile(24 + 16 + tw + 12, top + 40, tw, th, ThemeMode::Light, Tr(L"Light"), "light");
    DrawThemeTile(24 + 16 + 2 * (tw + 12), top + 40, tw, th, ThemeMode::Dark, Tr(L"System"), "system", true);
    const float cy = top + 40 + th + 16;
    p.Text(Tr(L"Corners"), TypeRole::Label, R(24 + 16, cy, lw - 32, 18), c.text);
    const float ctw = (lw - 32 - 16) / 3, cth = 58;
    DrawCornerTile(24 + 16, cy + 26, ctw, cth, 0, Tr(L"Sharp"), "sharp");
    DrawCornerTile(24 + 16 + ctw + 8, cy + 26, ctw, cth, 7, Tr(L"Default"), "default");
    DrawCornerTile(24 + 16 + 2 * (ctw + 8), cy + 26, ctw, cth, 999, Tr(L"Round"), "round");
    const float fy = cy + 26 + cth + 14;
    p.Text(Tr(L"Screen frame"), TypeRole::Label, R(24 + 16, fy, lw - 100, 18), c.text);
    p.Text(Tr(L"Rounds the screen's corners while the overlay is open."), TypeRole::Caption, R(24 + 16, fy + 19, lw - 100, 16), c.text2);
    PutMid(Switch("screen_frame", plan_.screen_frame, [this](bool on) { plan_.screen_frame = on; ApplyThemePreview(); }),
           24 + lw - 16 - 36, fy, 36);

    const float rx = 24 + lw + gap;
    DrawCard(rx, top, rw, h);
    p.Text(Tr(L"Accent colour"), TypeRole::Label, R(rx + 16, top + 14, rw - 32, 18), c.text);
    auto& accent = Get<ColorPickerControl>("accent");
    SetAccentSwatches(accent, *theme_);
    accent.selected = AccentSwatchIndex(AccentIdFromKey(plan_.accent));
    ombra::ParseHexRgb(plan_.accent, &accent.custom);
    accent.on_change = [this](int i) {
        if (i >= 0 && i < kAccentSwatchCount) {
            plan_.accent = AccentIdToKey(kAccentSwatches[i]);
            ApplyThemePreview();
        }
    };
    accent.on_edit_custom = [this, custom = accent.custom](const D2D1_RECT_F& swatch) {
        const auto hex = [](uint32_t rgb) {
            char buf[8];
            snprintf(buf, sizeof(buf), "#%06x", rgb & 0xffffff);
            return std::string(buf);
        };
        const std::string original = plan_.accent;
        auto editor = std::make_unique<ColorEditorPopup>();
        editor->SetColor(custom);
        editor->on_preview = [this, hex](uint32_t rgb) { plan_.accent = hex(rgb); ApplyThemePreview(); };
        editor->on_commit = [this, hex](uint32_t rgb) { plan_.accent = hex(rgb); ApplyThemePreview(); };
        editor->on_cancel = [this, original] { plan_.accent = original; ApplyThemePreview(); };
        plan_.accent = hex(custom);
        ApplyThemePreview();
        host_->ShowPopup(std::move(editor), swatch);
    };
    Put(accent, rx + 16, top + 40);
    p.Text(Tr(L"Where the panel sits"), TypeRole::Label, R(rx + 16, top + 96, rw - 32, 18), c.text);
    auto& panel = Get<PanelPositionControl>("panel");
    panel.options = {L"center", L"top", L"bottom", L"left", L"right"};
    static const char* kPositions[] = {"center", "top", "bottom", "left", "right"};
    panel.selected = 0;
    for (int i = 0; i < 5; ++i) if (plan_.panel_position == kPositions[i]) panel.selected = i;
    panel.max_width_dip = rw - 32;
    panel.on_change = [this](int i) {
        if (i >= 0 && i < 5) { plan_.panel_position = kPositions[i]; ApplyThemePreview(); }
    };
    Put(panel, rx + 16 + (rw - 32 - panel.max_width_dip) * 0.5f, top + 122);

    DrawFootButtons(Tr(L"Next"), [this] { step_ = 3; open_row_ = -1; }, true);
}

// -- Step 4 ---------------------------------------------------------------------------------------

// Error reporting is asked here, every time, so each person decides it; the
// choice starts at Error reports, the opt-out default. "Use recommended" lands here too.
void SetupScreen::DrawSharing() {
    const paint::Paint p{canvas_, *theme_, s_};
    const auto& c = theme_->color;
    const float W = (bounds_.right - bounds_.left) / s_, cw = W - 48, gap = 12, lw = cw * 0.62f, rw = cw - lw - gap;
    DrawTitle(Tr(L"When something goes wrong"),
              Tr(L"What " OMBRA_PRODUCT_NAME L" may send so it can be fixed. You can change this in Settings > Advanced."), 54);
    const float top = 112, pad = 16;
    auto& detail = Get<LevelDetail>("sharing");
    if (detail.stops.empty()) {
        detail.stops = SharingStops();
        detail.tiles->options = SharingLabels();
    }
    detail.width_dip = lw - 2 * pad;
    detail.tiles->selected = SharingIndex(plan_.sharing);
    detail.tiles->on_change = [this](int i) { plan_.sharing = kSharingKeys[i]; };
    // Both cards as tall as the tiles and the tallest stop's words need, at least the "Never sent" list.
    const float dh = detail.Measure(LayoutConstraints{}, LayoutContext{s_, theme_}).height / s_;
    const float h = (std::max)(208.0f, 48 + dh + pad);
    DrawCard(24, top, lw, h);
    p.Text(Tr(L"Share with the developer"), TypeRole::Label, R(24 + pad, top + 14, lw - 2 * pad, 18), c.text);
    Put(detail, 24 + pad, top + 48);

    const float rx = 24 + lw + gap;
    DrawCard(rx, top, rw, h);
    p.Text(Tr(L"Never sent"), TypeRole::Label, R(rx + pad, top + 14, rw - 2 * pad, 18), c.text);
    const wchar_t* never[] = {Tr(L"Your clips, screenshots and sound"), Tr(L"What's on your screen or what you type"),
                              Tr(L"What's in your files")};
    float y = top + 44;
    for (const wchar_t* line : never) {
        const auto mid = R(rx + pad + 9, y + 10, 0, 0);
        p.Circle(mid.left, mid.top, 9 * s_, c.raised);
        p.Line(mid.left - 3.5f * s_, mid.top - 3.5f * s_, mid.left + 3.5f * s_, mid.top + 3.5f * s_, c.text2, 1.5f);
        p.Line(mid.left - 3.5f * s_, mid.top + 3.5f * s_, mid.left + 3.5f * s_, mid.top - 3.5f * s_, c.text2, 1.5f);
        p.Text(line, TypeRole::Body, R(rx + pad + 28, y, rw - 2 * pad - 28, 20), c.text, TextOpts{TextAlign::Leading, false, true});
        y += 32;
    }
    p.Text(Tr(L"Logs and resource tracking are always kept on this PC, so you can send them with a bug report yourself."),
           TypeRole::Caption, R(rx + pad, y + 8, rw - 2 * pad, 48), c.text2, TextOpts{TextAlign::Leading, true});

    DrawFootButtons(Tr(L"Start Instant Replay"), [this] { Finish(); }, true);
}

}  // namespace ombra_ui
