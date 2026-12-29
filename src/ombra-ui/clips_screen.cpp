#include "ombra-ui/clips_screen.h"

#include "ombra-ui/marker_icon.h"
#include "ombra-ui/ui/draw_probe.h"
#include "ombra-ui/ui/motion.h"
#include "ombra-ui/ui/paint.h"
#include "ombra/brand.h"
#include "ombra/clip_file.h"
#include "ombra/clip_ops.h"
#include "ombra/i18n.h"
#include "ombra/last_resort.h"
#include "ombra/log.h"
#include "ombra/paths.h"
#include "ombra/util.h"

#include <mfapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wrl/implements.h>

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <filesystem>
#include <utility>

namespace ombra_ui {

using ombra::Tr;
using ombra::TrF;

std::wstring FormatClipLength(double seconds) {
    const long total = static_cast<long>(std::floor((std::max)(0.0, seconds)));
    wchar_t buf[32];
    if (total >= 3600) swprintf_s(buf, L"%ld:%02ld:%02ld", total / 3600, (total / 60) % 60, total % 60);
    else swprintf_s(buf, L"%ld:%02ld", total / 60, total % 60);
    return buf;
}

std::wstring FormatClipBytes(uint64_t bytes) {
    if (bytes >= (uint64_t{1} << 30))
        return TrF(L"{0} GB", {ombra::FormatDecimal(double(bytes) / double(uint64_t{1} << 30), 1)});
    return TrF(L"{0} MB", {ombra::FormatDecimal((std::max)(1.0, double(bytes) / double(1 << 20)), 0)});
}

namespace {

ComPtr<ID2D1SolidColorBrush> Solid(ID2D1DeviceContext* dc, const D2D1_COLOR_F& c) {
    ComPtr<ID2D1SolidColorBrush> b;
    dc->CreateSolidColorBrush(c, &b);
    return b;
}

void Text(ID2D1DeviceContext* dc, const std::wstring& s, IDWriteTextFormat* fmt, const D2D1_RECT_F& r,
          const D2D1_COLOR_F& c) {
    if (!fmt || s.empty()) return;
    DrawString(dc, s.c_str(), static_cast<UINT32>(s.size()), fmt, r, Solid(dc, c).Get());
}

// "0:07.40": to the hundredth, so a frame step visibly moves it.
std::wstring FormatPrecise(double seconds) {
    const double t = (std::max)(0.0, seconds);
    const long cs = static_cast<long>(std::floor(t * 100.0 + 1e-6));
    wchar_t buf[16];
    swprintf_s(buf, L".%02ld", cs % 100);
    return FormatClipLength(t) + buf;
}

// Whether a file name still holds the date and time a save put in it ("YYYY-MM-DD HH-MM-SS", or
// with `_` between them: every output.filename choice); one without it was renamed by the user.
bool HasSaveDate(const std::wstring& stem) {
    const auto digits = [&](size_t at, size_t n) {
        for (size_t k = at; k < at + n; ++k)
            if (!std::iswdigit(stem[k])) return false;
        return true;
    };
    for (size_t i = 0; i + 19 <= stem.size(); ++i)
        if (digits(i, 4) && stem[i + 4] == L'-' && digits(i + 5, 2) && stem[i + 7] == L'-' && digits(i + 8, 2) &&
            (stem[i + 10] == L' ' || stem[i + 10] == L'_') && digits(i + 11, 2) && stem[i + 13] == L'-' &&
            digits(i + 14, 2) && stem[i + 16] == L'-' && digits(i + 17, 2))
            return true;
    return false;
}

// The per-game folder a save went into, else the file name up to its date ("Desktop 2026-10-15
// 17-49-42" -> "Desktop"). A renamed clip at the top keeps no game: one chip per name would fill
// the filter row.
std::wstring GameOf(const std::filesystem::path& file, const std::filesystem::path& root) {
    std::error_code ec;
    const auto rel = std::filesystem::relative(file.parent_path(), root, ec);
    if (!ec && !rel.empty() && rel != L".") return rel.begin()->wstring();
    std::wstring stem = file.stem().wstring();
    if (!HasSaveDate(stem)) return std::wstring(Tr(L"Clips"));
    for (size_t i = 0; i + 1 < stem.size(); ++i) {
        if (stem[i] == L' ' && std::iswdigit(stem[i + 1])) {
            stem.resize(i);
            break;
        }
    }
    return stem.empty() ? std::wstring(Tr(L"Clips")) : stem;
}

// A tile's title: the name the user gave it, else its game. The game then leads the caption
// unless it's only the "Clips" group.
std::wstring TitleOf(const ClipEntry& clip) {
    std::wstring stem = std::filesystem::path(clip.path).stem().wstring();
    return HasSaveDate(stem) ? clip.game : stem;
}
std::wstring CaptionOf(const ClipEntry& clip, const std::wstring& tail) {
    if (TitleOf(clip) == clip.game || clip.game == Tr(L"Clips")) return tail;
    return clip.game + L"  ·  " + tail;
}

// Explorer's own thumbnail (its cache answers in a few ms per clip, measured 2026-10-19), as
// top-down BGRA.
bool ShellThumbnail(const std::wstring& path, UINT px_w, UINT px_h, std::vector<uint8_t>& bgra, UINT& w, UINT& h) {
    ComPtr<IShellItemImageFactory> factory;
    if (FAILED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&factory)))) return false;
    HBITMAP bmp = nullptr;
    if (FAILED(factory->GetImage(SIZE{static_cast<LONG>(px_w), static_cast<LONG>(px_h)},
                                 SIIGBF_THUMBNAILONLY | SIIGBF_BIGGERSIZEOK, &bmp)) || !bmp) {
        return false;
    }
    BITMAP bm{};
    GetObjectW(bmp, sizeof(bm), &bm);
    bool ok = false;
    if (bm.bmWidth > 0 && bm.bmHeight > 0) {
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = bm.bmWidth;
        bi.bmiHeader.biHeight = -bm.bmHeight;  // top-down
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        bgra.resize(size_t(bm.bmWidth) * bm.bmHeight * 4);
        HDC dc = GetDC(nullptr);
        ok = GetDIBits(dc, bmp, 0, bm.bmHeight, bgra.data(), &bi, DIB_RGB_COLORS) == bm.bmHeight;
        ReleaseDC(nullptr, dc);
        w = static_cast<UINT>(bm.bmWidth);
        h = static_cast<UINT>(bm.bmHeight);
    }
    DeleteObject(bmp);
    return ok;
}

// A new file beside the original, never over it: "<name> (trim).mp4", "<name> (edit 2).mp4".
std::wstring EditedPath(const std::wstring& src, const std::wstring& word) {
    const std::filesystem::path p(src);
    for (int n = 1; n < 1000; ++n) {
        const std::wstring suffix = n == 1 ? L" (" + word + L")" : L" (" + word + L" " + std::to_wstring(n) + L")";
        const auto candidate = p.parent_path() / (p.stem().wstring() + suffix + p.extension().wstring());
        if (GetFileAttributesW(candidate.c_str()) == INVALID_FILE_ATTRIBUTES) return candidate.wstring();
    }
    return {};
}

constexpr float kTileMinWidthDip = 250.0f;  // the grid's column count, not a size token

// Heights in DIPs, from the theme so density reaches them.
float TitleBlockDip(const Sizes& z) { return LineHeight(TypeRole::Label) + LineHeight(TypeRole::Caption) + z.space_sm(); }
float HeaderDip(const Sizes& z) {
    return (std::max)(LineHeight(TypeRole::Title) + LineHeight(TypeRole::Caption), z.control()) + z.space_md();
}
float TileMetaDip(const Sizes& z) { return z.space_sm() + LineHeight(TypeRole::Label) + LineHeight(TypeRole::Caption) + z.space_sm(); }
// The timeline: a band of marker icons, the strip, and its times under it.
constexpr float kStripDip = 56.0f, kStripMinDip = 32.0f;  // the pictures' height, less where the video needs the room
float MarkerBandDip(const Sizes& z) { return LineHeight(TypeRole::Caption) + z.space_xs(); }
float TimesDip(const Sizes& z) { return z.space_sm() + LineHeight(TypeRole::Caption); }
float TimelineDip(const Sizes& z) { return MarkerBandDip(z) + kStripDip + TimesDip(z); }

// Which marker of a crowded spot is drawn: important first, then an app's, then Ombra's own.
int MarkerRank(const ombra::FileMarker& m) { return m.important ? 2 : ombra::IsOmbraMarkerType(m.type) ? 0 : 1; }
float ControlsDip(const Sizes& z) { return z.control() + z.space_sm(); }
float PlayerBelowDip(const Sizes& z) { return TimelineDip(z) + ControlsDip(z) + z.space_sm(); }

const Theme& DefaultTheme() {
    static const Theme t;
    return t;
}

}  // namespace

// Space, the arrows (5 s, as YouTube and Medal), I/O and comma/period for frames (YouTube,
// LosslessCut).
const ClipShortcut kClipShortcuts[] = {
    {VK_SPACE,      L"Space",  ClipAction::PlayPause, L"Play / pause"},
    {VK_LEFT,       L"\u2190", ClipAction::Back5,     L"Back 5 s"},
    {VK_RIGHT,      L"\u2192", ClipAction::Forward5,  L"Forward 5 s"},
    {VK_OEM_COMMA,  L",",      ClipAction::PrevFrame, L"Previous frame"},
    {VK_OEM_PERIOD, L".",      ClipAction::NextFrame, L"Next frame"},
    // Up/down: free here and the same key on every layout (DaVinci Resolve: Shift+Up/Down).
    {VK_UP,         L"\u2191", ClipAction::PrevMarker, L"Previous marker"},
    {VK_DOWN,       L"\u2193", ClipAction::NextMarker, L"Next marker"},
    {'I',           L"I",      ClipAction::StartHere, L"Start here"},
    {'O',           L"O",      ClipAction::EndHere,   L"End here"},
    {'S',           L"S",      ClipAction::Split,     L"Split here"},
    {VK_DELETE,     L"Del",    ClipAction::DeletePart, L"Delete part"},
    {'Z',           L"Ctrl+Z", ClipAction::Undo,      L"Undo", true},
    {'Y',           L"Ctrl+Y", ClipAction::Redo,      L"Redo", true},
    {'F',           L"F",      ClipAction::FullScreen, L"Full screen"},
    {VK_PRIOR,      L"PgUp",   ClipAction::PrevClip,  L"Previous clip"},
    {VK_NEXT,       L"PgDn",   ClipAction::NextClip,  L"Next clip"},
    {VK_ESCAPE,     L"Esc",    ClipAction::Close,     L"Back to clips"},
};
const size_t kClipShortcutCount = sizeof(kClipShortcuts) / sizeof(kClipShortcuts[0]);

// `text` with the action's key beside it, as DrawTooltip takes them.
static std::wstring WithKey(const std::wstring& text, ClipAction action) {
    for (const ClipShortcut& k : kClipShortcuts)
        if (k.action == action) return text + L"\t" + k.key;
    return text;
}

// The shortest part a split can leave, and the shortest one a save writes.
static constexpr double kMinPartS = 0.1;
static constexpr size_t kMaxUndo = 200;

// speed_select_'s options, in order.
static constexpr double kPreviewRates[] = {0.5, 1.0, 1.5, 2.0};

struct ClipsScreen::Hit {
    enum Kind { None, Tile, Timeline, InHandle, OutHandle, Marker, Restore, Crop, Video } kind = None;
    int index = -1;
    int ex = 0, ey = 0;  // Crop: the edges there (DragCrop)
};

ClipsScreen::ClipsScreen(ScreenHost* host) : host_(host) {
    open_folder_btn_.label = Tr(L"Open folder");
    open_folder_btn_.icon = IconType::Folder;
    open_folder_btn_.on_click = [this] {
        if (root_.empty()) return;
        CreateDirectoryW(root_.c_str(), nullptr);
        if (!NativeWindowBlocked(L"Explorer at " + root_))
            ShellExecuteW(nullptr, L"open", root_.c_str(), nullptr, nullptr, SW_SHOWDEFAULT);
        if (host_) host_->CloseOverlay();
    };
    for (IconButtonControl* b : {&close_btn_, &play_btn_}) b->glyph = IconButtonControl::Glyph::Icon;
    close_btn_.icon = IconType::Close;
    close_btn_.tooltip = WithKey(Tr(L"Back to clips"), ClipAction::Close);
    close_btn_.on_click = [this] { CloseClip(); };
    play_btn_.icon = IconType::Play;
    play_btn_.tooltip = WithKey(Tr(L"Play / pause"), ClipAction::PlayPause);
    play_btn_.on_click = [this] { TogglePlay(); };
    volume_.on_mute = [this] {
        if (!player_) return;
        player_->SetMuted(!player_->Muted());
        if (host_) host_->RequestRepaint();
    };
    reset_btn_.label = Tr(L"Reset");
    reset_btn_.on_click = [this] { ResetEdits(); };
    InitSidebar();
    sort_select_.options = {Tr(L"Newest"), Tr(L"Oldest"), Tr(L"Largest"), Tr(L"Longest"), Tr(L"Game")};
    sort_select_.width_dip = 130.0f;
    sort_select_.on_change = [this](int i) {
        sort_select_.selected = i;
        sort_ = static_cast<Sort>(i);
        scroll_y_ = 0.0f;
        if (host_) host_->RequestRepaint();
    };
    speed_select_.options = {L"0.5×", L"1×", L"1.5×", L"2×"};
    speed_select_.width_dip = 64.0f;
    speed_select_.fit_options = true;
    speed_select_.selected = 1;
    speed_select_.on_change = [this](int i) {
        speed_select_.selected = i;
        if (player_) player_->SetRate(kPreviewRates[i]);
        if (host_) host_->RequestRepaint();
    };
    for (SelectControl* sel : {&sort_select_, &speed_select_}) {
        sel->on_open = [this](SelectControl& s) {
            if (!host_) {
                s.open = false;
                return;
            }
            host_->ShowDropdown(s.bounds, s.options, s.selected, s.on_change, [this, &s] {
                s.open = false;
                if (host_) host_->RequestRepaint();
            });
        };
    }
    cancel_export_btn_.label = Tr(L"Cancel");
    cancel_export_btn_.visible = false;
    cancel_export_btn_.on_click = [this] { CancelExport(); };
    copy_btn_.label = Tr(L"Copy");
    copy_btn_.icon = IconType::Copy;
    copy_btn_.also = {{Tr(L"Copy"), IconType::Copy}, {Tr(L"Copy edited"), IconType::Copy}};
    copy_btn_.on_click = [this] {
        if (selected_ < 0) return;
        if (LastSaveStands()) CopyToClipboard(last_save_.dst);  // needn't be written again
        else if (SaveChanges()) SaveTrimmed(SaveMode::CopyThenClipboard);
        else CopyToClipboard(clips_[selected_].path);
    };
    undo_btn_.glyph = redo_btn_.glyph = split_btn_.glyph = part_btn_.glyph = full_btn_.glyph = step_back_btn_.glyph = step_fwd_btn_.glyph = start_btn_.glyph = end_btn_.glyph = IconButtonControl::Glyph::Icon;
    full_btn_.on_click = [this] { SetFullScreen(!full_screen_); };
    step_back_btn_.icon = IconType::StepBack;
    step_back_btn_.tooltip = WithKey(Tr(L"Previous frame"), ClipAction::PrevFrame);
    step_back_btn_.on_click = [this] { RunAction(ClipAction::PrevFrame); };
    step_fwd_btn_.icon = IconType::StepForward;
    step_fwd_btn_.tooltip = WithKey(Tr(L"Next frame"), ClipAction::NextFrame);
    step_fwd_btn_.on_click = [this] { RunAction(ClipAction::NextFrame); };
    undo_btn_.icon = IconType::Undo;
    undo_btn_.tooltip = WithKey(Tr(L"Undo"), ClipAction::Undo);
    undo_btn_.on_click = [this] { Undo(); };
    redo_btn_.icon = IconType::Redo;
    redo_btn_.tooltip = WithKey(Tr(L"Redo"), ClipAction::Redo);
    redo_btn_.on_click = [this] { Redo(); };
    split_btn_.icon = IconType::Scissors;
    split_btn_.tooltip = WithKey(Tr(L"Split here"), ClipAction::Split);
    split_btn_.on_click = [this] { RunAction(ClipAction::Split); };
    part_btn_.on_click = [this] {
        if (PlayerReady()) SetPartRemoved(PartAtPlayhead(), !edit_.Removed(PartAtPlayhead()));
    };
    start_btn_.icon = IconType::TrimStart;
    start_btn_.tooltip = WithKey(Tr(L"Start here"), ClipAction::StartHere);
    start_btn_.on_click = [this] { RunAction(ClipAction::StartHere); };
    end_btn_.icon = IconType::TrimEnd;
    end_btn_.tooltip = WithKey(Tr(L"End here"), ClipAction::EndHere);
    end_btn_.on_click = [this] { RunAction(ClipAction::EndHere); };
    prev_clip_btn_.glyph = next_clip_btn_.glyph = IconButtonControl::Glyph::Icon;
    prev_clip_btn_.icon = IconType::Back;
    prev_clip_btn_.tooltip = WithKey(Tr(L"Previous clip"), ClipAction::PrevClip);
    prev_clip_btn_.on_click = [this] { RunAction(ClipAction::PrevClip); };
    next_clip_btn_.icon = IconType::Forward;
    next_clip_btn_.tooltip = WithKey(Tr(L"Next clip"), ClipAction::NextClip);
    next_clip_btn_.on_click = [this] { RunAction(ClipAction::NextClip); };
    show_btn_.label = Tr(L"Show in folder");
    show_btn_.icon = IconType::Folder;
    show_btn_.on_click = [this] { if (selected_ >= 0) ShowInFolder(clips_[selected_].path); };
    delete_btn_.tooltip = Tr(L"Delete clip");
    delete_btn_.icon = IconType::Trash;
    delete_btn_.kind = ButtonControl::Kind::Danger;
    delete_btn_.on_click = [this] { if (selected_ >= 0) DeleteClip(clips_[selected_].path); };
    filter_chips_.on_change = [this](int i) {
        filter_ = i - 1;
        scroll_y_ = 0.0f;
        if (host_) host_->RequestRepaint();
    };
    volume_.on_change = [this](double v) {
        if (!player_) return;
        player_->SetVolume(v);
        if (player_->Muted()) player_->SetMuted(false);
        if (host_) host_->RequestRepaint();
    };
    store_btn_.label = Tr(L"Get the AV1 Video Extension");  // OpenClip relabels it for HEVC
    store_btn_.kind = ButtonControl::Kind::Primary;
    store_btn_.on_click = [this] {
        const bool hevc = needs_extension_ == ombra::VideoCodec::HEVC;
        const wchar_t* url = hevc ? L"ms-windows-store://pdp/?ProductId=9NMZLZ57R3T7"
                                  : L"ms-windows-store://pdp/?ProductId=9MVZQVXJBQ9V";
        if (!NativeWindowBlocked(hevc ? L"Microsoft Store (HEVC Video Extensions)"
                                      : L"Microsoft Store (AV1 Video Extension)"))
            ShellExecuteW(nullptr, L"open", url, nullptr, nullptr, SW_SHOWNORMAL);
        if (host_) host_->CloseOverlay();
    };
}

ClipsScreen::~ClipsScreen() = default;

std::vector<Control*> ClipsScreen::Buttons() {
    if (selected_ < 0) {
        std::vector<Control*> out{&open_folder_btn_, &sort_select_, &filter_chips_};
        for (const auto& b : run_cancel_btns_) out.push_back(b.get());
        return out;
    }
    if (full_screen_)
        return {&play_btn_, &volume_, &speed_select_, &step_back_btn_, &step_fwd_btn_, &prev_clip_btn_, &next_clip_btn_, &copy_btn_, &full_btn_};
    std::vector<Control*> out{&prev_clip_btn_, &next_clip_btn_, &delete_btn_, &show_btn_, &close_btn_, &full_btn_, &play_btn_, &volume_};
    for (Control* b : std::initializer_list<Control*>{&speed_select_, &undo_btn_, &redo_btn_, &step_back_btn_, &step_fwd_btn_, &start_btn_, &end_btn_, &split_btn_, &part_btn_, &reset_btn_, &save_as_, &save_btn_, &copy_btn_, &store_btn_, &cancel_export_btn_})
        out.push_back(b);
    return out;
}

// ---- list ----------------------------------------------------------------------------------

void ClipsScreen::Open(const std::wstring& root, const std::wstring& clip, std::optional<ombra::LeftClip> resume) {
    const ombra::InstancePaths& inst = ombra::Instance();
    root_ = inst.isolated ? inst.data_dir + L"\\clips" : root;
    reopen_ = clip;
    resume_ = std::move(resume);
    selected_ = -1;
    scroll_y_ = 0.0f;
    edits_.Load();
    size_mb_.value = std::clamp(static_cast<double>(edits_.Size().mb), size_mb_.min, size_mb_.max);
    ApplyRuns({}, std::nullopt);  // nothing from an earlier visit; the answer below fills it
    addon_failures_.clear();
    runs_known_ = false;
    runs_ended_.reset();
    runs_missed_ = 0;
    LoadList();
    RequestRuns();
    RequestAddonActions();
}

// ---- add-on runs ---------------------------------------------------------------------------

void ClipsScreen::OnStatusTick() {
    RequestRuns();  // the grid's tiles and the open clip's add-on column show them
    // The grid's status (a tile menu's Copy) ends here; the player's ends on its frame timer.
    if (selected_ < 0 && !status_.empty() && motion::NowMs() >= status_until_) {
        status_.clear();
        if (host_) host_->RequestRepaint();
    }
}

void ClipsScreen::RequestRuns() {
    if (!host_) return;
    if (runs_pending_) {
        runs_again_ = true;
        return;
    }
    runs_pending_ = true;
    ombra::JsonValue req = ombra::JsonValue::MakeObject();
    req.Set("type", ombra::JsonValue::MakeStr("addon_runs"));
    host_->RequestAsync(std::move(req), 1000, [this](std::optional<ombra::JsonValue> resp) {
        runs_pending_ = false;
        const bool again = std::exchange(runs_again_, false);
        if (again) RequestRuns();
        else runs_known_ = true;
        const ombra::JsonValue* arr = resp ? resp->Find("runs") : nullptr;
        if (!arr || arr->type != ombra::JsonValue::Type::Array) {
            Reopen();
            // A missed answer keeps the tiles; an engine gone for good (closed, restarting) ran
            // its add-ons down with it, so a few in a row drop them.
            if (++runs_missed_ >= 3 && (!runs_.empty() || !starting_.empty())) {
                std::erase_if(starting_, [](const Starting& x) { return x.answered; });
                ApplyRuns({}, std::nullopt);
                if (host_) host_->RequestRepaint();
            }
            return;
        }
        runs_missed_ = 0;
        std::vector<ClipAddonRun> runs;
        for (const ombra::JsonValue& r : arr->arr) {
            const ombra::JsonValue* addon = r.Find("addon");
            const ombra::JsonValue* path  = r.Find("path");
            if (!addon || addon->type != ombra::JsonValue::Type::String || !path || path->type != ombra::JsonValue::Type::String)
                continue;
            ClipAddonRun run;
            run.addon = addon->str;
            run.path  = ombra::WideFromUtf8(path->str);
            if (const ombra::JsonValue* v = r.Find("name"); v && v->type == ombra::JsonValue::Type::String)
                run.name = ombra::WideFromUtf8(v->str);
            if (const ombra::JsonValue* v = r.Find("action"); v && v->type == ombra::JsonValue::Type::String)
                run.action = v->str;
            if (const ombra::JsonValue* v = r.Find("text"); v && v->type == ombra::JsonValue::Type::String)
                run.text = ombra::WideFromUtf8(v->str);
            if (const ombra::JsonValue* v = r.Find("fraction"); v && v->type == ombra::JsonValue::Type::Number)
                run.fraction = std::clamp(v->num, 0.0, 1.0);
            if (const ombra::JsonValue* v = r.Find("waiting"); v && v->type == ombra::JsonValue::Type::Number)
                run.more_wait = v->num > 0;
            runs.push_back(std::move(run));
        }
        addon_failures_.clear();
        if (const ombra::JsonValue* list = resp->Find("failures"); list && list->type == ombra::JsonValue::Type::Array)
            for (const ombra::JsonValue& f : list->arr) {
                const auto str = [&f](const char* key) {
                    const ombra::JsonValue* v = f.Find(key);
                    return v && v->type == ombra::JsonValue::Type::String ? v->str : std::string();
                };
                addon_failures_.push_back({str("addon"), str("action"), ombra::WideFromUtf8(str("path")), ombra::WideFromUtf8(str("reason"))});
            }
        std::optional<uint64_t> ended;
        if (const ombra::JsonValue* v = resp->Find("ended"); v && v->type == ombra::JsonValue::Type::Number)
            ended = static_cast<uint64_t>(v->num);
        // This list knows of every start answered before it was asked for.
        if (!again) std::erase_if(starting_, [](const Starting& x) { return x.answered; });
        ApplyRuns(std::move(runs), ended);
        Reopen();
        if (host_) host_->RequestRepaint();
    });
}

void ClipsScreen::ApplyRuns(std::vector<ClipAddonRun> runs, std::optional<uint64_t> ended) {
    // A run ended since the last answer, however short: what it made is a new clip beside its
    // source. The first answer after entering only sets the mark (Open listed already).
    const bool relist = ended && runs_ended_ && *ended != *runs_ended_;
    if (ended) runs_ended_ = ended;
    runs_ = std::move(runs);
    std::erase_if(cancelling_, [&](const RunKey& k) {
        return std::none_of(runs_.begin(), runs_.end(), [&](const ClipAddonRun& r) { return KeyOf(r) == k; });
    });
    while (run_cancel_btns_.size() < runs_.size()) {
        auto b = std::make_unique<IconButtonControl>();
        b->glyph = IconButtonControl::Glyph::Icon;
        b->icon = IconType::Close;
        b->tooltip = Tr(L"Cancel");
        run_cancel_btns_.push_back(std::move(b));
    }
    run_cancel_btns_.resize(runs_.size());
    for (size_t i = 0; i < runs_.size(); ++i) {
        IconButtonControl& b = *run_cancel_btns_[i];
        b.visible = false;  // until Draw places it on a tile
        // Off while its cancel is on the way: an add-on can take a moment to go.
        b.enabled = !Cancelling(runs_[i]);
        b.on_click = [this, run = runs_[i]] { AskCancelRun(run); };
    }
    if (relist && !root_.empty()) LoadList();
    if (relist) RequestAddonActions();  // three crashes turn an add-on off
}

const ClipAddonRun* ClipsScreen::RunOn(const std::wstring& path) const {
    for (const ClipAddonRun& r : runs_)
        if (_wcsicmp(r.path.c_str(), path.c_str()) == 0) return &r;
    return nullptr;
}

// An add-on only reads the clip and writes a new one beside it, so watching meanwhile is safe. A
// trim may be about to replace the file: opening it would hold it against that.
bool ClipsScreen::CanOpen(const std::wstring& path) const {
    return !ombra::ClipBusy(path) || RunOn(path) || (export_.active && export_.src == path);
}

bool ClipsScreen::Cancelling(const ClipAddonRun& run) const {
    return std::find(cancelling_.begin(), cancelling_.end(), KeyOf(run)) != cancelling_.end();
}

void ClipsScreen::AskCancelRun(const ClipAddonRun& asked) {
    const ClipAddonRun run = asked;
    if (!host_ || Cancelling(run)) return;
    const std::wstring text = Tr(L"Stopping it now throws away what it was making, not your clip.");
    std::wstring note;
    if (run.more_wait) note = Tr(L"It also skips the other saved clips waiting for it.");
    host_->ShowModal(TrF(L"{0} is working on this clip", {run.name}), text, false, [this, run] {
        // It may have finished while the question was open. If it went on to a clip that waited for
        // it, that one stops: the question said those are skipped.
        const auto it = std::find_if(runs_.begin(), runs_.end(), [&](const ClipAddonRun& r) {
            return r.addon == run.addon && (run.more_wait || r.path == run.path);
        });
        if (it == runs_.end()) return;
        const ClipAddonRun now = *it;
        run_cancel_btns_[static_cast<size_t>(it - runs_.begin())]->enabled = false;
        cancelling_.push_back(KeyOf(now));
        // A clip saved while the question was open waits unmentioned: it keeps its run, also when
        // the add-on has gone on to it since the last answer.
        CancelRun(now, !run.more_wait);
        host_->RequestRepaint();
    }, nullptr, ModalButtons{N_(L"Stop it"), N_(L"Let it finish")}, note);
}

void ClipsScreen::CancelRun(const ClipAddonRun& run, bool only_this) {
    if (!host_) return;
    ombra::JsonValue req = ombra::JsonValue::MakeObject();
    req.Set("type", ombra::JsonValue::MakeStr("addon_cancel"));
    req.Set("addon", ombra::JsonValue::MakeStr(run.addon));
    if (only_this) req.Set("path", ombra::JsonValue::MakeStr(ombra::NarrowUtf8(run.path)));
    host_->RequestAsync(std::move(req), 3000, [this, key = KeyOf(run)](std::optional<ombra::JsonValue> resp) {
        // Refused or unanswered: its ✕ comes back with the next answer that still lists the run.
        const ombra::JsonValue* ok = resp ? resp->Find("ok") : nullptr;
        if (!ok || ok->type != ombra::JsonValue::Type::Bool || !ok->b) std::erase(cancelling_, key);
        RequestRuns();
    });
}

void ClipsScreen::RequestAddonActions() {
    if (actions_pending_ || !host_) return;
    actions_pending_ = true;
    ombra::JsonValue req = ombra::JsonValue::MakeObject();
    req.Set("type", ombra::JsonValue::MakeStr("addon_clip_actions"));
    host_->RequestAsync(std::move(req), 3000, [this](std::optional<ombra::JsonValue> resp) {
        actions_pending_ = false;
        const ombra::JsonValue* arr = resp ? resp->Find("addons") : nullptr;
        if (!arr || arr->type != ombra::JsonValue::Type::Array) return;  // keeps what it had
        const auto str = [](const ombra::JsonValue& v, const char* key) -> const std::string* {
            const ombra::JsonValue* f = v.Find(key);
            return f && f->type == ombra::JsonValue::Type::String ? &f->str : nullptr;
        };
        std::vector<ClipAddonActions> list;
        std::vector<std::wstring>     load;  // pictures that are new or have changed
        for (const ombra::JsonValue& a : arr->arr) {
            const std::string*      id      = str(a, "addon");
            const std::string*      name    = str(a, "name");
            const ombra::JsonValue* actions = a.Find("actions");
            if (!id || !name || !actions || actions->type != ombra::JsonValue::Type::Array) continue;
            ClipAddonActions entry;
            entry.addon = *id;
            entry.name  = ombra::WideFromUtf8(*name);
            if (const std::string* state = str(a, "state")) entry.state = *state;
            for (const ombra::JsonValue& c : actions->arr) {
                const std::string* aid   = str(c, "id");
                const std::string* title = str(c, "title");
                if (aid && title) entry.actions.emplace_back(*aid, ombra::WideFromUtf8(*title));
            }
            if (entry.actions.empty()) continue;
            if (const std::string* icon = str(a, "icon"); icon && !icon->empty()) {
                entry.icon = ombra::WideFromUtf8(*icon);
                const ombra::JsonValue* t = a.Find("icon_time");
                const double time = t && t->type == ombra::JsonValue::Type::Number ? t->num : 0;
                AddonPicture& have = addon_pictures_[entry.icon];
                if (!have.image || have.time != time) load.push_back(entry.icon);
                have.time = time;
            }
            list.push_back(std::move(entry));
        }
        addon_actions_ = std::move(list);
        if (host_) host_->RequestRepaint();
        if (load.empty()) return;
        std::map<std::wstring, double> times;
        for (const std::wstring& path : load) times[path] = addon_pictures_[path].time;
        // 48 px: the menu's icon size up to 300%, scaled down as it is drawn.
        host_->RequestFileIconsAsync(std::move(load), 48, [this, times](std::vector<FileIcon> icons) {
            for (FileIcon& icon : icons) {
                const auto it = addon_pictures_.find(icon.path);
                const auto asked = times.find(icon.path);
                // Changed again since: the reply that said so asked for the new one.
                if (it == addon_pictures_.end() || asked == times.end() || it->second.time != asked->second) continue;
                it->second.image = std::make_shared<const FileIcon>(std::move(icon));
            }
            if (host_) host_->RequestRepaint();
        });
    });
}

void ClipsScreen::StartAddonAction(const std::string& addon, const std::string& action, const std::wstring& path) {
    if (!host_) return;
    starting_.push_back({addon});
    ombra::JsonValue req = ombra::JsonValue::MakeObject();
    req.Set("type", ombra::JsonValue::MakeStr("addon_run"));
    req.Set("addon", ombra::JsonValue::MakeStr(addon));
    req.Set("action", ombra::JsonValue::MakeStr(action));
    req.Set("path", ombra::JsonValue::MakeStr(ombra::NarrowUtf8(path)));
    // Starting hashes the add-on's entry and reads the clip: a slow drive takes a moment.
    host_->RequestAsync(std::move(req), 15000, [this, addon](std::optional<ombra::JsonValue> resp) {
        const auto mine = std::find_if(starting_.begin(), starting_.end(), [&](const Starting& x) { return x.addon == addon; });
        if (mine != starting_.end()) mine->answered = true;  // gone with the next list of runs, which shows it
        // No answer in time says nothing about whether it started: the runs poll below tells.
        const ombra::JsonValue* ok = resp ? resp->Find("ok") : nullptr;
        if (resp && (!ok || ok->type != ombra::JsonValue::Type::Bool || !ok->b)) {
            // The menu offered only what would start, so this is a change since it opened (the
            // clip gone, the add-on changed on disk). The engine's reason is English: logged.
            const ombra::JsonValue* why = resp ? resp->Find("error") : nullptr;
            ombra::Log::Warn("clips: %s didn't start: %s", addon.c_str(),
                             why && why->type == ombra::JsonValue::Type::String ? why->str.c_str() : "no reason given");
            if (mine != starting_.end()) starting_.erase(mine);
            SetStatus(Tr(L"Couldn't start the add-on"));
            RequestAddonActions();
        }
        RequestRuns();  // its tile and the column show the run at once
    });
}

bool ClipsScreen::IsStarting(const std::string& addon) const {
    return std::any_of(starting_.begin(), starting_.end(), [&](const Starting& x) { return x.addon == addon; });
}

// Why addon_run would refuse this add-on now; empty when it wouldn't.
std::wstring AddonWhy(const std::string& state) {
    if (state == "ready") return {};
    if (state == "off") return Tr(L"Turned off");
    if (state == "crashed") return Tr(L"Turned off after crashing");
    if (state == "outdated") return Tr(L"Needs an update");
    if (state == "not_allowed") return Tr(L"Not allowed");
    if (state == "needs_setting") return Tr(L"Needs a setting");
    return Tr(L"Unavailable");
}

std::shared_ptr<const FileIcon> ClipsScreen::AddonImage(const ClipAddonActions& a) const {
    const auto it = addon_pictures_.find(a.icon);
    return it != addon_pictures_.end() && it->second.image && !it->second.image->bgra.empty() ? it->second.image : nullptr;
}

bool ClipsScreen::CanStart(const ClipAddonActions& a) const {
    return selected_ >= 0 && a.state == "ready" && !busy_ && !export_.active && !IsStarting(a.addon) &&
           !RunOn(clips_[selected_].path) &&
           std::none_of(runs_.begin(), runs_.end(), [&](const ClipAddonRun& r) { return r.addon == a.addon; });
}

// Over the clip's picture, as the duration badge is: a dark scrim and white text in either theme.
void ClipsScreen::DrawRun(Canvas& canvas, const Theme& theme, const D2D1_RECT_F& thumb, const ClipAddonRun& run,
                          size_t slot) {
    ID2D1DeviceContext* const dc = canvas.native();
    const float s = s_;
    const paint::Paint p{dc, theme, s};
    const Sizes& z = theme.size;
    const float ir = z.radius_control() * s;
    p.Fill(thumb, ir, D2D1::ColorF(0, 0, 0, 0.72f));  // the duration badge's, readable over a busy frame
    std::wstring head = run.name;
    if (run.fraction >= 0) head += L"  " + std::to_wstring(static_cast<int>(run.fraction * 100.0 + 0.5)) + L"%";
    const float lb = LineHeight(TypeRole::Label) * s, cb = LineHeight(TypeRole::Caption) * s;
    const float pad = z.space_sm() * s;
    const float top = paint::Cy(thumb) - (lb + (run.text.empty() ? 0.0f : cb)) * 0.5f;
    p.Text(head, TypeRole::Label, D2D1::RectF(thumb.left + pad, top, thumb.right - pad, top + lb), D2D1::ColorF(1, 1, 1, 1),
           {TextAlign::Center, false, true});
    if (!run.text.empty())
        p.Text(run.text, TypeRole::Caption, D2D1::RectF(thumb.left + pad, top + lb, thumb.right - pad, top + lb + cb),
               D2D1::ColorF(1, 1, 1, 0.75f), {TextAlign::Center, false, true});
    // The strip along the picture's foot: the fraction done, or only its track when the add-on gives none.
    const float sh = z.space_xxs() * s, inset = ir;
    const D2D1_RECT_F track = D2D1::RectF(thumb.left + inset, thumb.bottom - pad - sh, thumb.right - inset, thumb.bottom - pad);
    p.Fill(track, sh * 0.5f, D2D1::ColorF(1, 1, 1, 0.25f));
    if (run.fraction > 0)
        p.Fill(D2D1::RectF(track.left, track.top, track.left + (track.right - track.left) * static_cast<float>(run.fraction), track.bottom),
               sh * 0.5f, theme.color.accent);
    if (slot < run_cancel_btns_.size()) {
        IconButtonControl& b = *run_cancel_btns_[slot];
        const LayoutContext ctx{s, &theme};
        const D2D1_SIZE_F bs = b.Measure(LayoutConstraints{}, ctx);
        const float m = z.space_xs() * s;
        b.bounds = D2D1::RectF(thumb.right - m - bs.width, thumb.top + m, thumb.right - m, thumb.top + m + bs.height);
        // Only where it can be seen: a tile scrolled under the grid's edge keeps no live button.
        b.visible = b.bounds.top >= grid_rect_.top && b.bounds.bottom <= grid_rect_.bottom;
        if (b.visible) b.Draw(canvas, theme, s);
    }
}

std::optional<ombra::LeftClip> ClipsScreen::Left() const {
    if (selected_ < 0) return std::nullopt;
    const std::wstring& path = clips_[selected_].path;
    // The size is a choice for one save: the one being made has used it.
    const bool saving = export_.active && export_.src == path;
    return ombra::LeftClip{path, player_ && PlayerReady() ? player_->Position() : left_at_, saving ? 0 : static_cast<int>(size_goal_)};
}

void ClipsScreen::Leave() {
    pointer_.reset();
    reopen_.clear();
    resume_.reset();
    CloseClip();
    if (host_) host_->SetFrameTimer(false);
}

void ClipsScreen::ReleaseDeviceResources() {
    if (player_) player_->Close();
    DropStripPictures();  // no wait for a picture being read: only a change to the file needs that
    player_.reset();
    player_failed_init_ = false;
    frame_bitmap_.Reset();
    addon_rows_.clear();  // their pictures
    for (auto& c : clips_) c.thumb.Reset();  // bound to the D2D device; rebuilt from bytes below
    clips_.clear();
    selected_ = -1;
}

void ClipsScreen::WaitForWrites(DWORD timeout_ms) {
    const ULONGLONG until = GetTickCount64() + timeout_ms;
    while (writes_->load() > 0 && GetTickCount64() < until) Sleep(20);
}

namespace {
// The folders whose clips are listed: the output folder, then those a save goes to when it can't
// take one (a missing drive, a full disk; save.cpp PickClipPath).
std::vector<std::wstring> ListedRoots(const std::wstring& root) {
    std::vector<std::wstring> roots{root};
    const auto add = [&roots](const std::wstring& dir) {
        if (!dir.empty() && std::none_of(roots.begin(), roots.end(),
                                         [&](const std::wstring& r) { return _wcsicmp(r.c_str(), dir.c_str()) == 0; }))
            roots.push_back(dir);
    };
    add(ombra::FallbackClipsDir());
    for (const std::wstring& dir : ombra::UsedLastResortDirs()) add(dir);
    return roots;
}

// A clip or recording the engine still writes: no player could open it yet. Its writer shares only
// reading, so an open that doesn't share writing is refused.
bool StillWritten(const std::wstring& path) {
    const HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                                 OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_SHARING_VIOLATION;
    CloseHandle(h);
    return false;
}
}  // namespace

void ClipsScreen::LoadList() {
    const uint64_t gen = ++generation_;
    loading_ = true;
    const std::vector<std::wstring> roots = ListedRoots(root_);
    host_->RunAsync([this, gen, roots, post = host_->UiPoster()] {
        std::vector<ClipEntry> found;
        namespace fs = std::filesystem;
        for (const std::wstring& root : roots) {
            std::error_code ec;
            for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
                 !ec && it != end; it.increment(ec)) {
                if (it.depth() > 1) { it.disable_recursion_pending(); continue; }
                if (!it->is_regular_file(ec)) continue;
                std::wstring ext = it->path().extension().wstring();
                for (auto& ch : ext) ch = static_cast<wchar_t>(std::towlower(ch));
                if (ext != L".mp4") continue;
                // One root inside the other lists a clip once.
                if (std::any_of(found.begin(), found.end(), [&](const ClipEntry& c) {
                        return _wcsicmp(c.path.c_str(), it->path().c_str()) == 0;
                    })) continue;
                WIN32_FILE_ATTRIBUTE_DATA a{};
                if (!GetFileAttributesExW(it->path().c_str(), GetFileExInfoStandard, &a)) continue;
                if (StillWritten(it->path().wstring())) continue;
                ClipEntry e;
                e.path = it->path().wstring();
                e.game = GameOf(it->path(), root);
                e.written = a.ftLastWriteTime;
                e.bytes = (uint64_t{a.nFileSizeHigh} << 32) | a.nFileSizeLow;
                found.push_back(std::move(e));
            }
        }
        std::sort(found.begin(), found.end(), [](const ClipEntry& a, const ClipEntry& b) {
            return CompareFileTime(&a.written, &b.written) > 0;
        });
        auto shared = std::make_shared<std::vector<ClipEntry>>(std::move(found));
        post([this, gen, shared] {
            if (gen != generation_) return;
            ApplyList(std::move(*shared));
            loading_ = false;
            RebuildGames();
            std::vector<std::wstring> paths;
            for (const auto& c : clips_) paths.push_back(c.path);
            LoadDetails(gen, std::move(paths));
            Reopen();
            host_->RequestRepaint();
        });
    });
}

void ClipsScreen::Reopen() {
    if (reopen_.empty() || loading_) return;
    const auto it = std::find_if(clips_.begin(), clips_.end(), [&](const ClipEntry& c) { return _wcsicmp(c.path.c_str(), reopen_.c_str()) == 0; });
    const bool wanted = selected_ < 0 && it != clips_.end();
    // Busy with an add-on it opens, once that run is known. With anything else the grid stays, unasked.
    if (wanted && !runs_known_ && !CanOpen(it->path)) return;
    reopen_.clear();
    const std::optional<ombra::LeftClip> resume = std::exchange(resume_, std::nullopt);
    if (!wanted || !CanOpen(it->path)) return;
    OpenClip(static_cast<int>(it - clips_.begin()));
    if (!resume || selected_ < 0) return;
    size_goal_ = static_cast<SizeGoal>(resume->size);
    if (JoinRefused(edit_)) size_goal_ = SizeGoal::Full;
    left_at_ = (std::min)(resume->at_s, clips_[selected_].duration_s);
    if (player_) player_->Seek(left_at_);
}

// Keeps the chosen chip by its game, wherever it lands now; gone, the filter shows all.
void ClipsScreen::RebuildGames() {
    const bool had = filter_ >= 0 && filter_ < static_cast<int>(games_.size());
    const std::wstring chosen = had ? games_[filter_] : std::wstring();
    games_.clear();
    for (const auto& c : clips_) {
        if (std::find(games_.begin(), games_.end(), c.game) == games_.end()) games_.push_back(c.game);
    }
    const auto it = std::find(games_.begin(), games_.end(), chosen);
    filter_ = had && it != games_.end() ? static_cast<int>(it - games_.begin()) : -1;
}

// A tile from before this refresh can be open by now: follow it to its new position (keeping its
// loaded details), or close the player if the file is gone, so selected_ never outlives its entry.
void ClipsScreen::ApplyList(std::vector<ClipEntry> next) {
    int follow = -1;
    if (selected_ >= 0) {
        for (int i = 0; i < static_cast<int>(next.size()); ++i) {
            if (next[i].path == clips_[selected_].path) {
                next[i] = std::move(clips_[selected_]);
                follow = i;
                break;
            }
        }
        if (follow < 0) CloseClip();
    }
    clips_ = std::move(next);
    for (ClipEntry& c : clips_) MarkEdited(c);
    selected_ = follow;
    UpdatePlace();
}

// Duration, keyframes and a thumbnail per clip, posted back in small batches so the grid fills in
// as it goes rather than after the slowest file.
void ClipsScreen::LoadDetails(uint64_t gen, std::vector<std::wstring> paths) {
    const UINT thumb_w = static_cast<UINT>(std::lround(320.0f * s_)), thumb_h = static_cast<UINT>(std::lround(180.0f * s_));
    host_->RunAsync([this, gen, paths = std::move(paths), thumb_w, thumb_h, post = host_->UiPoster()] {
        ombra::ComInit com;
        struct Detail {
            std::wstring path;
            ombra::ClipInfo info;
            bool info_ok = false;
            std::vector<uint8_t> bgra;
            UINT w = 0, h = 0;
        };
        auto batch = std::make_shared<std::vector<Detail>>();
        auto flush = [&] {
            if (batch->empty()) return;
            post([this, gen, batch] {
                if (gen != generation_) return;
                for (auto& d : *batch) {
                    for (auto& c : clips_) {
                        if (c.path != d.path) continue;
                        c.info_loaded = true;
                        if (d.info_ok) {
                            // Opened before its details came: the end it was given was 0.
                            if (selected_ >= 0 && &c == &clips_[selected_] && edit_.out <= 0.0)
                                edit_.out = committed_.out = d.info.duration_s;
                            c.duration_s = d.info.duration_s;
                            c.keyframes_s = std::move(d.info.keyframes_s);
                            c.markers = MarkersOf(d.info);
                        }
                        c.thumb_bgra = std::move(d.bgra);
                        c.thumb_w = d.w;
                        c.thumb_h = d.h;
                    }
                }
                UpdatePlace();  // Longest sorts by the lengths that just came
                host_->RequestRepaint();
            });
            batch = std::make_shared<std::vector<Detail>>();
        };
        for (const auto& p : paths) {
            Detail d;
            d.path = p;
            d.info_ok = ombra::ReadClipInfo(p, d.info);
            ShellThumbnail(p, thumb_w, thumb_h, d.bgra, d.w, d.h);
            batch->push_back(std::move(d));
            if (batch->size() >= 6) flush();
        }
        flush();
    });
}

std::vector<int> ClipsScreen::Visible() const {
    std::vector<int> out;
    for (int i = 0; i < static_cast<int>(clips_.size()); ++i) {
        if (filter_ < 0 || clips_[i].game == games_[filter_]) out.push_back(i);
    }
    // clips_ is newest first and stays that way (selected_ indexes it); ties keep newest first.
    const auto by = [&](auto before) {
        std::stable_sort(out.begin(), out.end(), [&](int a, int b) { return before(clips_[a], clips_[b]); });
    };
    switch (sort_) {
        case Sort::Newest: break;
        case Sort::Oldest: std::reverse(out.begin(), out.end()); break;
        case Sort::Largest: by([](const ClipEntry& a, const ClipEntry& b) { return a.bytes > b.bytes; }); break;
        // A duration not read yet is 0: those clips wait at the end.
        case Sort::Longest: by([](const ClipEntry& a, const ClipEntry& b) { return a.duration_s > b.duration_s; }); break;
        case Sort::Game: by([](const ClipEntry& a, const ClipEntry& b) { return _wcsicmp(a.game.c_str(), b.game.c_str()) < 0; }); break;
    }
    return out;
}

std::vector<std::wstring> ClipsScreen::GridNamesForTest(int sort) {
    sort_ = static_cast<Sort>(sort);
    std::vector<std::wstring> names;
    for (int i : Visible()) names.push_back(std::filesystem::path(clips_[i].path).filename().wstring());
    return names;
}

bool ClipsScreen::QueryHoverTooltip(std::wstring* text, D2D1_POINT_2F* anchor) {
    for (Control* b : Buttons())
        if (b->QueryTooltip(text, anchor)) return true;
    for (Control* b : SidebarControls())
        if (b->QueryTooltip(text, anchor)) return true;
    if (selected_ >= 0 && drag_ == Drag::None && marker_hover_ >= 0 && marker_hover_ < static_cast<int>(marker_groups_.size())) {
        const MarkerGroup& g = marker_groups_[marker_hover_];
        if (text) *text = MarkerTooltip(g);
        if (anchor) *anchor = D2D1::Point2F(g.x, g.icon.top);
        return true;
    }
    return false;
}

// ---- player --------------------------------------------------------------------------------

void ClipsScreen::UpdatePlace() {
    place_ = {};
    if (selected_ < 0) return;
    const std::vector<int> vis = Visible();
    const auto it = std::find(vis.begin(), vis.end(), selected_);
    if (it != vis.end()) place_ = {static_cast<int>(it - vis.begin()), static_cast<int>(vis.size())};
}

void ClipsScreen::StepClip(int dir) {
    if (selected_ < 0 || drag_ != Drag::None) return;
    const std::vector<int> vis = Visible();
    const auto it = std::find(vis.begin(), vis.end(), selected_);
    if (it == vis.end()) return;
    int at = static_cast<int>(it - vis.begin()) + dir;
    // A clip that can't open is passed over: trying would only bring up a message. One being
    // replaced from here would be held open against that.
    const auto closed = [&](const std::wstring& path) {
        return !CanOpen(path) || (export_.active && export_.replace && export_.src == path);
    };
    while (at >= 0 && at < static_cast<int>(vis.size()) && closed(clips_[vis[at]].path)) at += dir;
    if (at < 0 || at >= static_cast<int>(vis.size())) return;
    const bool full = full_screen_, playing = player_ && player_->Playing();
    video_press_ms_ = -1e9;  // a press on the last clip is no half of a double-click on this one
    OpenClip(vis[at]);
    reveal_ = true;
    // One that needs a codec says so, with its button, in the panel.
    full_screen_ = full && player_ && !needs_extension_;
    if (playing && !needs_extension_) player_->Play();
    WakeBar();
}

void ClipsScreen::OpenClip(int index) {
    if (index < 0 || index >= static_cast<int>(clips_.size())) return;
    // An export started from an earlier overlay is still working on it, or an add-on that started
    // since runs_ was asked for (the next answer lets it open).
    if (!CanOpen(clips_[index].path)) {
        if (host_) host_->ShowModal(Tr(L"This clip is in use"), Tr(L"A trim or an add-on is working on it. It opens again when that's done."), false,
                                    nullptr, nullptr, ModalButtons{N_(L"OK"), L""});
        return;
    }
    ReleaseSidebar(index != selected_);  // the same one again: its file was replaced, the edit is spent
    full_screen_ = bar_hidden_ = pressed_ = false;
    selected_ = index;
    UpdatePlace();
    status_.clear();
    drag_ = Drag::None;
    size_goal_ = SizeGoal::Full;  // a choice for one save, not an edit
    left_at_ = 0.0;
    save_as_.selected = 0;
    marker_groups_.clear();
    marker_hover_ = -1;
    ClipEntry& c = clips_[index];
    needs_extension_.reset();

    if (!player_ && !player_failed_init_) {
        player_ = std::make_unique<CutPlayer>();
        if (!player_->Init(host_ ? host_->VideoDevice() : nullptr)) {
            player_.reset();
            player_failed_init_ = true;
        } else {
            // --drive and tests never play sound on the user's speakers.
            if (ombra::Instance().isolated) player_->SetMuted(true);
        }
    }
    info_ = {};
    ombra::ClipInfo& info = info_;
    const bool info_ok = ombra::ReadClipInfo(c.path, info);
    fps_ = info_ok ? info.fps : 0.0;
    clip_w_ = info.picture_width ? info.picture_width : info.width;
    clip_h_ = info.picture_height ? info.picture_height : info.height;
    step_frame_ = -1;
    track_names_.clear();
    for (const auto& n : info.audio_track_names) {  // hdlr names are UTF-8
        std::wstring w(n.size(), L'\0');
        w.resize(static_cast<size_t>(MultiByteToWideChar(CP_UTF8, 0, n.data(), static_cast<int>(n.size()), w.data(), static_cast<int>(w.size()))));
        track_names_.push_back(w.empty() ? N_(L"Audio") : w);
    }
    if (info_ok && c.duration_s <= 0.0) {  // opened before its details came
        c.duration_s = info.duration_s;
        c.keyframes_s = info.keyframes_s;
        c.markers = MarkersOf(info);
    }
    audio_joinable_ = info.audio_joinable;
    edit_ = WholeClip();
    if (const std::optional<ombra::ClipEdit> kept = info_ok ? edits_.Find(c.path) : std::nullopt;
        kept && kept->tracks.size() == edit_.tracks.size() && kept->in >= 0.0 && kept->in < kept->out &&
        kept->out <= c.duration_s + 0.01 && (kept->splits.empty() || kept->splits.back() < c.duration_s) &&
        !kept->Kept(c.duration_s, kMinPartS).empty()) {
        edit_ = *kept;
        edit_.out = (std::min)(kept->out, c.duration_s);
        if (edit_.crop.On()) edit_.crop = ombra::FitCrop(edit_.crop, clip_w_, clip_h_);
    }
    committed_ = edit_;
    undo_.clear();
    redo_.clear();
    DropStripPictures();  // another clip's, also when this one can't be played
    if (player_) {
        const bool av1 = info.codec == ombra::VideoCodec::AV1, hevc = info.codec == ombra::VideoCodec::HEVC;
        if (info_ok && (av1 || hevc) && !ClipPlayer::HasDecoder(av1 ? MFVideoFormat_AV1 : MFVideoFormat_HEVC)) {
            needs_extension_ = info.codec;
            store_btn_.label = Tr(hevc ? L"Get the HEVC Video Extensions" : L"Get the AV1 Video Extension");
            player_->Close();
        } else {
            LoadPlayer();
        }
    }
    if (host_) {
        host_->SetFrameTimer(player_ != nullptr && !needs_extension_);
        host_->RequestRepaint();
    }
}

ombra::ClipEdit ClipsScreen::WholeClip() const {
    ombra::ClipEdit e;
    e.out = selected_ >= 0 ? clips_[selected_].duration_s : 0.0;
    e.tracks.assign(track_names_.size(), true);
    return e;
}

std::vector<ombra::ClipRange> ClipsScreen::Kept() const {
    return selected_ >= 0 ? edit_.Kept(clips_[selected_].duration_s, kMinPartS) : std::vector<ombra::ClipRange>{};
}

void ClipsScreen::KeepEdit() {
    if (selected_ < 0) return;
    if (edit_ != committed_) {
        if (undo_.size() >= kMaxUndo) undo_.erase(undo_.begin());
        undo_.push_back(std::move(committed_));
        redo_.clear();
        committed_ = edit_;
    }
    StoreEdit();
}

void ClipsScreen::StoreEdit() {
    const std::wstring& path = clips_[selected_].path;
    if (Edited()) edits_.Keep(path, edit_);
    else edits_.Drop(path);
    MarkEdited(clips_[selected_]);
}

void ClipsScreen::ApplyEdit() {
    if (!player_) return;
    player_->SetKept(Cut() ? Kept() : std::vector<ombra::ClipRange>{});
    for (size_t i = 0; i < edit_.tracks.size(); ++i) player_->SetTrackGain(i, edit_.Heard(i));
}

// The playhead stays: what changed is where the user is looking.
void ClipsScreen::StepHistory(std::vector<ombra::ClipEdit>& from, std::vector<ombra::ClipEdit>& to) {
    if (selected_ < 0 || drag_ != Drag::None || from.empty()) return;
    to.push_back(std::move(edit_));
    edit_ = committed_ = std::move(from.back());
    from.pop_back();
    ApplyEdit();
    StoreEdit();
    if (host_) host_->RequestRepaint();
}

void ClipsScreen::Undo() { StepHistory(undo_, redo_); }
void ClipsScreen::Redo() { StepHistory(redo_, undo_); }

// The whole clip with every track again; undo takes that back.
void ClipsScreen::ResetEdits() {
    if (selected_ < 0 || busy_ || export_.active || drag_ != Drag::None || !Edited()) return;
    edit_ = WholeClip();
    ApplyEdit();
    KeepEdit();
    if (host_) host_->RequestRepaint();
}

double ClipsScreen::PlayheadFrameS() const {
    return fps_ > 0.0 ? CurrentFrame() / fps_ : player_ ? player_->Position() : 0.0;
}

void ClipsScreen::SplitAt(double at) {
    if (selected_ < 0 || drag_ != Drag::None) return;
    if (std::find(edit_.splits.begin(), edit_.splits.end(), at) != edit_.splits.end()) return;  // a held key
    if (!edit_.SplitAt(at, kMinPartS)) {
        SetStatus(Tr(L"Too close to an end or another split"));
        return;
    }
    ApplyEdit();
    KeepEdit();
    if (host_) host_->RequestRepaint();
}

void ClipsScreen::SetPartRemoved(size_t part, bool remove) {
    if (selected_ < 0 || drag_ != Drag::None || part >= edit_.Parts() || edit_.Removed(part) == remove) return;
    if (edit_.splits.empty()) {
        SetStatus(Tr(L"Split the clip first, then delete the part you don't want"));
        return;
    }
    ombra::ClipEdit to = edit_;
    if (!to.SetRemoved(part, remove, clips_[selected_].duration_s, kMinPartS)) {
        SetStatus(Tr(L"There would be nothing left"));
        return;
    }
    if (JoinRefused(to)) return;
    edit_ = std::move(to);
    ApplyEdit();
    KeepEdit();
    if (host_) host_->RequestRepaint();
}

bool ClipsScreen::JoinRefused(const ombra::ClipEdit& edit) {
    if (selected_ < 0) return false;
    const size_t parts = edit.Kept(clips_[selected_].duration_s, kMinPartS).size(), tracks = edit.tracks.size();
    const ombra::AudioLevels levels{edit.gains, size_goal_ != SizeGoal::Full};
    for (size_t i = 0; i < tracks && i < audio_joinable_.size(); ++i) {
        if (audio_joinable_[i] || !ombra::AudioDecoded(i, tracks, parts, &edit.tracks, levels)) continue;
        SetStatus(TrF(L"The {0} track's audio can only be copied as it is. Leave the track out first.", {Tr(track_names_[i])}));
        return true;
    }
    return false;
}

void ClipsScreen::LoadPlayer() {
    if (!player_ || selected_ < 0) return;
    DropStripPictures();  // the file may be another one now
    if (export_.active && export_.replace && export_.src == clips_[selected_].path) {  // held open, it couldn't be replaced
        player_->Close();
        return;  // SaveFinished loads it
    }
    player_->Open(clips_[selected_].path);
    ApplyEdit();
    if (Cut()) player_->Seek(Kept().front().start_s);
}

// The clip goes away under a held slider: its level is kept, and it doesn't go on moving the next clip's.
void ClipsScreen::ReleaseSidebar(bool keep) {
    bool held = false;
    for (Control* b : SidebarControls()) held |= b->OnMouseUp(D2D1::Point2F(-1e6f, -1e6f));
    if (held && keep && drag_ == Drag::None && edit_ != committed_) KeepEdit();
}

void ClipsScreen::CloseClip() {
    restore_hover_ = -1;
    ReleaseSidebar(true);
    if ((drag_ == Drag::In || drag_ == Drag::Out || drag_ == Drag::Crop) && !JoinRefused(edit_)) KeepEdit();  // closed mid-drag
    full_screen_ = bar_hidden_ = pressed_ = false;
    video_press_ms_ = -1e9;
    if (player_) player_->Close();
    DropStripPictures();
    frame_bitmap_.Reset();
    if (selected_ >= 0) last_open_ = clips_[selected_].path;
    selected_ = -1;
    drag_ = Drag::None;
    marker_groups_.clear();
    marker_hover_ = -1;
    if (host_) {
        host_->SetFrameTimer(false);
        host_->RequestRepaint();
    }
}

void ClipsScreen::SetStatus(const std::wstring& text) {
    status_ = text;
    status_until_ = motion::NowMs() + 5000;
    if (host_) host_->RequestRepaint();
}

void ClipsScreen::SetFullScreen(bool on) {
    if (on == full_screen_ || drag_ != Drag::None || (on && (selected_ < 0 || !PlayerReady()))) return;
    // The controls that go with this layout keep no hover for when it comes back.
    // One still held would take the move as a drag, so it only loses its hover.
    for (Control* b : Buttons()) {
        if (pressed_) b->hovered = false;
        else b->OnMouseMove(D2D1::Point2F(-1e6f, -1e6f));
    }
    marker_hover_ = -1;
    full_screen_ = on;
    WakeBar();
    if (host_) host_->RequestRepaint();
}

bool ClipsScreen::BarPinned() const {
    // A copy's progress and result are read here; the volume's slider opens above the bar.
    if (export_.active || busy_ || motion::NowMs() < status_until_ || volume_.Shown()) return true;
    return !PlayingNow() || pressed_ || drag_ != Drag::None || (pointer_ && PointIn(bar_rect_, *pointer_)) ||
           (host_ && host_->Covered());
}

bool ClipsScreen::WakeBar() {
    bar_since_ = motion::NowMs();
    const bool was = bar_hidden_;
    bar_hidden_ = false;
    return was;
}

bool ClipsScreen::RestBar() {
    constexpr double kRestMs = 2000.0;  // hides, never waited on: long enough to reach for a control, short enough to clear the picture
    if (!full_screen_) return false;
    if (BarPinned()) return WakeBar();
    if (bar_hidden_ || motion::NowMs() - bar_since_ < kRestMs) return false;
    bar_hidden_ = true;
    marker_hover_ = -1;
    return true;
}

void ClipsScreen::TogglePlay() {
    if (playing_for_test_) playing_for_test_ = !*playing_for_test_;
    if (!player_) return;
    step_frame_ = -1;
    if (player_->Playing()) player_->Pause();
    else player_->Play();  // from a kept part, if the playhead sits outside them
    if (host_) host_->RequestRepaint();
}

void ClipsScreen::SeekTo(double seconds) {
    step_frame_ = -1;
    if (player_) player_->Seek(seconds);
}

// Deleted parts don't count, as in playback; what the ends trim off stays in reach.
void ClipsScreen::SeekBy(double seconds) {
    if (!player_ || selected_ < 0) return;
    ombra::ClipEdit all = edit_;
    all.in = 0.0;
    all.out = clips_[selected_].duration_s;
    const std::vector<ombra::ClipRange> parts = all.Kept(all.out, kMinPartS);
    const double at = player_->Position();
    SeekTo(parts.size() < 2 && !edit_.Removed(0) && !edit_.Removed(edit_.Parts() - 1)
               ? at + seconds
               : ombra::OutputToSource(parts, (std::max)(0.0, ombra::SourceToOutput(parts, at) + seconds)));
}

void ClipsScreen::RunAction(ClipAction a) {
    switch (a) {
        case ClipAction::PlayPause: TogglePlay(); break;
        case ClipAction::Back5: SeekBy(-5.0); break;
        case ClipAction::Forward5: SeekBy(5.0); break;
        case ClipAction::PrevFrame: StepFrame(-1); break;
        case ClipAction::NextFrame: StepFrame(+1); break;
        case ClipAction::PrevMarker: JumpMarker(-1); break;
        case ClipAction::NextMarker: JumpMarker(+1); break;
        case ClipAction::StartHere: SetStartHere(); break;
        case ClipAction::EndHere: SetEndHere(); break;
        case ClipAction::Split: if (PlayerReady()) SplitAt(PlayheadFrameS()); break;
        case ClipAction::DeletePart: if (PlayerReady()) SetPartRemoved(PartAtPlayhead(), true); break;
        case ClipAction::Undo: Undo(); break;
        case ClipAction::Redo: Redo(); break;
        case ClipAction::FullScreen: SetFullScreen(!full_screen_); break;
        case ClipAction::PrevClip: StepClip(-1); break;
        case ClipAction::NextClip: StepClip(+1); break;
        case ClipAction::Close:  // one step back
            if (full_screen_) SetFullScreen(false);
            else CloseClip();
            return;
    }
    if (host_) host_->RequestRepaint();
}

int64_t ClipsScreen::CurrentFrame() const {
    if (!player_ || fps_ <= 0.0) return 0;
    if (step_frame_ >= 0) return step_frame_;  // a step's seek may not have shown its frame yet
    // The clock, not the decoded frame's timestamp: after a seek the clock is the target at once,
    // and an exact seek shows the frame under it. (Frame timestamps from OnVideoStreamTick read 0
    // after a paused seek on an H.264 clip, 2026-11-06.)
    return FrameAt(player_->Position(), fps_);
}

// One frame from the frame on screen, counted as an index so repeated keys never round onto the
// same frame or skip one while an earlier seek is still decoding.
void ClipsScreen::StepFrame(int dir) {
    if (!player_ || player_->GetState() != ClipPlayer::State::Ready || fps_ <= 0.0 || selected_ < 0) return;
    player_->Pause();
    const int64_t last = std::max<int64_t>(0, FrameAt(clips_[selected_].duration_s, fps_) - 1);
    const int64_t target = std::clamp<int64_t>(CurrentFrame() + dir, 0, last);
    player_->Seek(FrameSeekTime(target, fps_));
    step_frame_ = target;
}

void ClipsScreen::SeekToMarker(int i) {
    if (!player_ || selected_ < 0 || i < 0 || i >= static_cast<int>(clips_[selected_].markers.size())) return;
    const double at = clips_[selected_].markers[i].at_s;
    if (fps_ <= 0.0) { SeekTo(at); return; }  // a click still works without the grid
    const int64_t target = FrameAt(at, fps_);
    player_->Seek(FrameSeekTime(target, fps_));
    // Paused, the clock may not show the target yet; playing, it moves on (and Play resets this).
    step_frame_ = player_->Playing() ? -1 : target;
}

void ClipsScreen::JumpMarker(int dir) {
    // As a frame step, it needs the frame grid.
    if (!player_ || player_->GetState() != ClipPlayer::State::Ready || fps_ <= 0.0 || selected_ < 0) return;
    SeekToMarker(AdjacentMarker(clips_[selected_].markers, CurrentFrame(), fps_, dir));
}

// Start at the playhead, on the frame on screen (a start between keyframes re-encodes on save).
void ClipsScreen::StartRangeAt(double at) {
    const double dur = clips_[selected_].duration_s;
    ombra::ClipEdit to = edit_;
    // At the clip's very end there would be nothing left to keep.
    to.in = (std::max)(0.0, (std::min)(at, dur - 0.5));
    if (to.in > to.out - 0.5) to.out = dur;
    SetEnds(to);
}

void ClipsScreen::SetEnds(const ombra::ClipEdit& to) {
    if (to.Kept(clips_[selected_].duration_s, kMinPartS).empty()) {  // only deleted parts between them
        SetStatus(Tr(L"There would be nothing left"));
        return;
    }
    if (JoinRefused(to)) return;
    edit_ = to;
    ApplyEdit();
    KeepEdit();
}

void ClipsScreen::SetStartHere() {
    if (!player_ || player_->GetState() != ClipPlayer::State::Ready || selected_ < 0 || drag_ != Drag::None) return;
    StartRangeAt(PlayheadFrameS());
}

// End at the playhead, keeping the frame on screen: a trim keeps the frames that start before its
// end time (TrimClip), so the end is that frame's end.
void ClipsScreen::SetEndHere() {
    if (!player_ || player_->GetState() != ClipPlayer::State::Ready || selected_ < 0 || drag_ != Drag::None) return;
    const double dur = clips_[selected_].duration_s;
    const double end = fps_ > 0.0 ? (CurrentFrame() + 1) / fps_ : player_->Position();
    EndRangeAt((std::min)(end, dur));
}

void ClipsScreen::EndRangeAt(double end) {
    ombra::ClipEdit to = edit_;
    to.out = (std::min)((std::max)(end, to.in + 0.5), clips_[selected_].duration_s);
    SetEnds(to);
}

void ClipsScreen::ReplaceOriginal() {
    if (selected_ < 0 || busy_ || export_.active || !SaveChanges() || !host_) return;
    if (ClipHeld(clips_[selected_])) {  // an add-on reads it
        SetStatus(Tr(L"The clip is in use"));
        return;
    }
    const std::wstring name = std::filesystem::path(clips_[selected_].path).filename().wstring();
    host_->ShowModal(Tr(L"Replace the original?"),
                     TrF(L"The edited clip takes the name {0}. The original goes to the Recycle Bin.", {name}), true,
                     [this] { SaveTrimmed(SaveMode::Replace); }, nullptr, ModalButtons{N_(L"Replace"), N_(L"Cancel")});
}

// The kept range can only start on a keyframe: that is where a cut without re-encoding starts.
double ClipsScreen::SnapToKeyframe(double seconds) const {
    if (selected_ < 0) return seconds;
    const auto& keys = clips_[selected_].keyframes_s;
    if (keys.empty()) return 0.0;
    double best = keys.front();
    for (double k : keys) {
        if (std::abs(k - seconds) < std::abs(best - seconds)) best = k;
    }
    return best;
}

bool ClipsScreen::Cut() const {
    const std::vector<ombra::ClipRange> kept = Kept();
    if (kept.empty()) return false;  // the length isn't known yet
    return kept.size() > 1 || kept[0].start_s > 0.01 || kept[0].end_s < clips_[selected_].duration_s - 0.01;
}

bool ClipsScreen::Changed() const { return Cut() || TracksOff() || edit_.LevelsChanged() || Cropped(); }

bool ClipsScreen::Edited() const { return Changed() || !edit_.splits.empty(); }

bool ClipsScreen::TracksOff() const {
    return std::find(edit_.tracks.begin(), edit_.tracks.end(), false) != edit_.tracks.end();
}

std::wstring ClipsScreen::OffTrackNames() const {
    std::wstring out;
    for (size_t i = 0; i < edit_.tracks.size() && i < track_names_.size(); ++i) {
        if (edit_.tracks[i]) continue;
        if (!out.empty()) out += L", ";
        out += Tr(track_names_[i]);  // "Desktop", "Mic", "Game" are Ombra's; an app's own name stays
    }
    return out;
}

ClipsScreen::SaveDone ClipsScreen::Planned() const {
    SaveDone d;
    if (selected_ < 0) return d;
    d.src = clips_[selected_].path;
    d.edit = edit_;
    d.ranges = Kept();
    d.max_bytes = MaxBytes();
    if (d.max_bytes && SizeCodec() != info_.codec) d.codec = SizeCodec();
    return d;
}

bool ClipsScreen::LastSaveStands() const {
    if (!SaveChanges() || last_save_.src.empty()) return false;
    const SaveDone now = Planned();
    if (now.src != last_save_.src || now.ranges != last_save_.ranges || now.edit.tracks != last_save_.edit.tracks ||
        now.max_bytes != last_save_.max_bytes || now.codec != last_save_.codec || now.edit.crop != last_save_.edit.crop)
        return false;
    for (size_t i = 0; i < now.edit.tracks.size(); ++i)
        if (now.edit.Heard(i) != last_save_.edit.Heard(i)) return false;
    return GetFileAttributesW(last_save_.dst.c_str()) != INVALID_FILE_ATTRIBUTES;
}

void ClipsScreen::SaveTrimmed(SaveMode mode) {
    if (selected_ < 0 || busy_ || export_.active || !SaveChanges() || SizeRefused() || JoinRefused(edit_)) return;
    const bool then_copy = mode == SaveMode::CopyThenClipboard;
    const bool replace = mode == SaveMode::Replace;
    const std::wstring src = clips_[selected_].path;
    if (replace && ClipHeld(clips_[selected_])) {  // since the question came up
        SetStatus(Tr(L"The clip is in use"));
        return;
    }
    // Replace writes beside the original too: the original goes only once the new file is whole.
    const std::wstring dst = EditedPath(src, Cut() ? L"trim" : L"edit");
    if (dst.empty()) return;
    // What the timeline shows now, for Copy to compare with later. The timeline stays editable
    // during the write, so the completion below must not read it again.
    SaveDone d = Planned();
    d.dst = dst;
    d.then_copy = then_copy;
    d.replace = replace;
    if (NeedsReencode() || edit_.LevelsChanged() || d.max_bytes) {
        StartExport(d);
        return;
    }
    const double a = Cut() ? d.ranges[0].start_s : 0.0, b = Cut() ? d.ranges[0].end_s : 1e9;  // uncut: to the end
    busy_ = true;
    SetStatus(Tr(replace ? L"Replacing the original…" : L"Saving a copy…"));
    writes_->fetch_add(1);
    host_->RunAsync([this, d, a, b, post = host_->UiPoster(), writes = writes_]() mutable {
        d.r = ombra::TrimClip(d.src, d.dst, a, b, &d.edit.tracks);
        if (d.r.ok && d.replace) {
            ombra::ClipInfo check;  // never trade the original for a file that doesn't read back
            std::string err;
            if (!ombra::ReadClipInfo(d.dst, check, &err) || check.duration_s <= 0.0) {
                DeleteFileW(d.dst.c_str());
                d.r.ok = false;
                d.r.error = "the trimmed file doesn't read back: " + err;
            }
        }
        writes->fetch_sub(1);
        post([this, d] { SaveFinished(d); });
    });
}

// A save's result, on the UI thread: the stream copy's (which still has to replace the original)
// or the export child's (which replaced it already, `replaced` >= 0).
void ClipsScreen::SaveFinished(const SaveDone& d) {
    busy_ = false;
    const ombra::TrimResult& r = d.r;
    if (!r.ok) {
        ombra::Log::Warn("clips: trim failed: %s", r.error.c_str());
        if (r.error == "cancelled") SetStatus(Tr(L"Cancelled"));
        else if (r.error == "over the file size") SetStatus(Tr(L"Couldn't get it down to that size"));
        else SetStatus(Tr(d.replace ? L"Couldn't replace the original" : L"Couldn't save the copy"));
        if (d.replace && selected_ >= 0 && clips_[selected_].path == d.src)
            LoadPlayer();  // closed for the export
        return;
    }
    const std::wstring name = std::filesystem::path(d.dst).filename().wstring();
    const std::wstring length = FormatClipLength(d.ranges.size() > 1 ? ombra::RangesLength(d.ranges) : r.end_s - r.start_s);
    // Before anything looks at the list: recycling can pump messages, and one may change it.
    const bool replaced = d.replace && (d.replaced >= 0 ? d.replaced == 1 : ReplaceWithTrim(d.src, d.dst));
    if (loading_) LoadList();  // the one on its way may have looked at the folder before this ended
    const bool on_src = selected_ >= 0 && clips_[selected_].path == d.src;
    // The clip it was made from: maybe not the open one any more, and the list may be a newer one.
    const auto listed = [&](const std::wstring& path) {
        return std::find_if(clips_.begin(), clips_.end(), [&](const ClipEntry& c) { return c.path == path; });
    };
    const auto src = listed(d.src);
    if (d.replace) {
        if (replaced) {
            last_save_ = {};
            edits_.Drop(d.src);
            if (src != clips_.end()) {
                ClipEntry& c = *src;
                c.edited = false;
                WIN32_FILE_ATTRIBUTE_DATA attr{};
                if (GetFileAttributesExW(d.src.c_str(), GetFileExInfoStandard, &attr)) {
                    c.bytes = (uint64_t{attr.nFileSizeHigh} << 32) | attr.nFileSizeLow;
                    c.written = attr.ftLastWriteTime;
                }
                ombra::ClipInfo info;
                if (ombra::ReadClipInfo(d.src, info)) {
                    c.duration_s = info.duration_s;
                    c.keyframes_s = std::move(info.keyframes_s);
                    c.markers = MarkersOf(info);
                } else {
                    c.markers.clear();  // the old ones point into footage the file no longer has
                }
                c.thumb.Reset();
                LoadDetails(generation_, {d.src});
                if (on_src) OpenClip(selected_);
                else if (selected_ >= 0) UpdatePlace();  // the grid can be sorted by size or length
            }
            SetStatus(TrF(L"Replaced the original ({0}); the old one is in the Recycle Bin", {length}));
            return;
        }
        // Both files stay when the original couldn't go: the trim under its own name.
        if (on_src) LoadPlayer();
        SetStatus(TrF(L"Saved as {0}: the original couldn't go to the Recycle Bin, so it's kept", {name}));
    } else {
        last_save_ = d;
        // Saved, so no longer kept, unless it was changed while the save ran.
        if (edits_.Find(d.src) == d.edit) edits_.Drop(d.src);
        if (src != clips_.end()) MarkEdited(*src);
        if (d.then_copy) CopyToClipboard(d.dst);
        else SetStatus(TrF(L"Saved {0} ({1})", {name, length}));
    }
    // List it, keeping the player on the open clip.
    if (src != clips_.end() && listed(d.dst) == clips_.end()) {
        ClipEntry e;
        e.path = d.dst;
        e.game = src->game;
        GetSystemTimeAsFileTime(&e.written);
        WIN32_FILE_ATTRIBUTE_DATA attr{};
        if (GetFileAttributesExW(d.dst.c_str(), GetFileExInfoStandard, &attr))
            e.bytes = (uint64_t{attr.nFileSizeHigh} << 32) | attr.nFileSizeLow;
        clips_.insert(clips_.begin(), std::move(e));
        if (selected_ >= 0) {
            ++selected_;
            UpdatePlace();
        }
        LoadDetails(generation_, {d.dst});
    }
}

// `ombra.exe export` beside this exe, its stdout read on a worker: progress lines while it runs,
// then "done START END OUTCOME" or "error MESSAGE" (engine.cpp RunExport). It is windowless and
// runs in the same OMBRA_HOME, so --drive exercises it for real; it inherits only its stdout pipe
// and the cancel event. When the overlay closes the child carries on: the reader just dies with
// this process, and a reopened overlay finds the source busy (ombra::ClipBusy).
void ClipsScreen::StartExport(const SaveDone& d) {
    wchar_t self[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring exe(self, n);
    exe = exe.substr(0, exe.find_last_of(L"\\/") + 1) + L"" OMBRA_ENGINE_EXE;

    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    HANDLE cancel = CreateEventW(&sa, TRUE, FALSE, nullptr);
    // This process, so the child can tell the overlay closed and toast the result itself.
    HANDLE self_proc = OpenProcess(SYNCHRONIZE, TRUE, GetCurrentProcessId());
    if (!cancel || !self_proc || !CreatePipe(&rd, &wr, &sa, 0)) {
        if (cancel) CloseHandle(cancel);
        if (self_proc) CloseHandle(self_proc);
        SetStatus(Tr(L"Couldn't start the trim"));
        return;
    }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

    std::wstring tracks;
    for (bool on : d.edit.tracks) tracks += on ? L'1' : L'0';
    wchar_t times[96];
    if (d.ranges.empty()) return;
    const double start_s = d.ranges.front().start_s, end_s = Cut() ? d.ranges.back().end_s : 1e9;  // uncut: to the end
    swprintf_s(times, L" %.6f %.6f", start_s, end_s);
    std::wstring parts;
    if (d.ranges.size() > 1) {
        for (const ombra::ClipRange& r : d.ranges) {
            wchar_t part[64];
            swprintf_s(part, L"%ls%.6f:%.6f", parts.empty() ? L" --parts " : L",", r.start_s, r.end_s);
            parts += part;
        }
    }
    std::wstring cmd = L"\"" + exe + L"\" export \"" + d.src + L"\" \"" + d.dst + L"\"" + times + L" --cancel " +
                       std::to_wstring(reinterpret_cast<uintptr_t>(cancel)) + L" --overlay " +
                       std::to_wstring(reinterpret_cast<uintptr_t>(self_proc));
    cmd += parts;
    if (!tracks.empty()) cmd += L" --tracks " + tracks;
    if (d.edit.LevelsChanged()) {
        for (size_t i = 0; i < d.edit.tracks.size(); ++i) {
            wchar_t gain[32];
            swprintf_s(gain, L"%ls%.2f", i ? L"," : L" --gains ", d.edit.Gain(i));
            cmd += gain;
        }
    }
    if (const ombra::ClipCrop& c = d.edit.crop; Cropped()) {
        wchar_t crop[64];
        swprintf_s(crop, L" --crop %u,%u,%u,%u", c.x, c.y, c.w, c.h);
        cmd += crop;
    }
    if (d.max_bytes) cmd += L" --max-bytes " + std::to_wstring(d.max_bytes);
    if (d.codec) cmd += *d.codec == ombra::VideoCodec::AV1 ? L" --codec av1" : L" --codec h264";
    if (!NeedsReencode()) cmd += L" --copy-video";
    if (d.replace) cmd += L" --replace";

    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::vector<uint8_t> attr_buf(attr_size);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    HANDLE inherit[3] = {wr, cancel, self_proc};
    bool ok = InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size) &&
              UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit), nullptr, nullptr);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdOutput = wr;
    si.StartupInfo.hStdError = wr;
    si.lpAttributeList = attrs;
    PROCESS_INFORMATION pi{};
    // Replace: the player must not hold the original open when the child recycles it.
    if (d.replace) CloseFiles();
    ok = ok && CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                              EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr,
                              nullptr, &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(attrs);
    CloseHandle(wr);
    CloseHandle(self_proc);
    if (!ok) {
        ombra::Log::Warn("clips: could not start %ls (%lu)", exe.c_str(), GetLastError());
        CloseHandle(rd);
        CloseHandle(cancel);
        if (d.replace) LoadPlayer();
        SetStatus(Tr(L"Couldn't start the trim"));
        return;
    }
    CloseHandle(pi.hThread);
    ombra::Log::Info("clips: export %ls %.3f-%.3f s, %zu part(s)%s", d.src.c_str(), start_s, end_s, d.ranges.size(), d.replace ? " (replace)" : "");

    export_ = {};
    export_.active = true;
    export_.replace = d.replace;
    export_.src = d.src;
    export_.dst = d.dst;
    export_.cancel = cancel;
    export_.id = ++export_ids_;
    const uint64_t id = export_.id;
    host_->RunAsync([this, d = SaveDone(d), id, rd, process = pi.hProcess, post = host_->UiPoster()]() mutable {
        std::string pending, line;
        char buf[512];
        DWORD got = 0;
        bool finished = false;
        while (ReadFile(rd, buf, sizeof(buf), &got, nullptr) && got > 0) {
            pending.append(buf, got);
            size_t nl;
            while ((nl = pending.find('\n')) != std::string::npos) {
                line = pending.substr(0, nl);
                pending.erase(0, nl + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                unsigned done = 0, total = 0;
                double s0 = 0, s1 = 0;
                char outcome[16] = {};
                if (sscanf_s(line.c_str(), "progress %u %u", &done, &total) == 2) {
                    post([this, id, done, total] {
                        if (export_.id != id) return;
                        export_.done = done;
                        export_.total = total;
                    });
                } else if (line == "phase finish") {
                    post([this, id] { if (export_.id == id) export_.finishing = true; });
                } else if (sscanf_s(line.c_str(), "done %lf %lf %15s", &s0, &s1, outcome, static_cast<unsigned>(sizeof(outcome))) >= 2) {
                    finished = true;
                    d.r.ok = true;
                    d.r.start_s = s0;
                    d.r.end_s = s1;
                    const std::string o = outcome;
                    d.replaced = !d.replace ? -1 : (o == "replaced" ? 1 : 0);
                } else if (line.rfind("error ", 0) == 0) {
                    finished = true;
                    d.r.ok = false;
                    d.r.error = line.substr(6);
                }
            }
        }
        CloseHandle(rd);
        if (!finished) {
            DWORD code = 0;
            WaitForSingleObject(process, 5000);
            GetExitCodeProcess(process, &code);
            d.r.ok = false;
            d.r.error = "the export stopped (exit code " + std::to_string(code) + ")";
        }
        CloseHandle(process);
        post([this, d, id] {
            if (export_.id == id) {
                if (export_.cancel) CloseHandle(export_.cancel);
                export_ = {};
            }
            SaveFinished(d);
        });
    });
    SetStatus(Tr(d.replace ? L"Replacing the original…" : L"Saving a copy…"));
}

void ClipsScreen::CancelExport() {
    if (!export_.active || export_.finishing || !export_.cancel) return;
    SetEvent(export_.cancel);
}

bool ClipsScreen::NeedsReencode() const {
    const std::vector<ombra::ClipRange> kept = Kept();
    if (kept.size() > 1 || Cropped()) return true;
    if (kept.empty() || !Cut() || kept[0].start_s <= 0.0) return false;
    const double eps = fps_ > 0.0 ? 0.5 / fps_ : 0.01;
    for (double k : clips_[selected_].keyframes_s)
        if (std::abs(k - kept[0].start_s) <= eps) return false;
    return true;
}

void ClipsScreen::SetExportForTest(uint32_t done, uint32_t total) {
    if (selected_ < 0) return;
    export_ = {};
    export_.active = true;
    export_.done = done;
    export_.total = total;
    export_.src = clips_[selected_].path;
}

// The original to the Recycle Bin, then the trim under its name with its times (so it keeps its
// place in the grid and in Explorer). False with both files where they were if the original
// couldn't be recycled. The player must not hold `src` open.
bool ClipsScreen::ReplaceWithTrim(const std::wstring& src, const std::wstring& trim) {
    if (selected_ >= 0 && clips_[selected_].path == src) CloseFiles();
    else thumbs_.Release();  // one just closed may still be read
    NativeWindowBlocked(L"Recycle Bin: " + src);  // --drive reports it; an isolated instance deletes
    return ombra::ReplaceWithEdited(src, trim);
}

void ClipsScreen::CopyToClipboard(const std::wstring& path) {
    if (NativeWindowBlocked(L"clipboard: " + path)) {
        SetStatus(Tr(L"Copied"));
        return;
    }
    // CF_HDROP: the file itself, which Discord, Explorer and chat apps paste as an attachment.
    const size_t chars = path.size() + 2;  // double-null-terminated list of one
    HGLOBAL drop = GlobalAlloc(GHND, sizeof(DROPFILES) + chars * sizeof(wchar_t));
    HGLOBAL effect = GlobalAlloc(GHND, sizeof(DWORD));
    bool ok = false;
    if (drop && effect) {
        auto* df = static_cast<DROPFILES*>(GlobalLock(drop));
        df->pFiles = sizeof(DROPFILES);
        df->fWide = TRUE;
        memcpy(reinterpret_cast<uint8_t*>(df) + sizeof(DROPFILES), path.c_str(), path.size() * sizeof(wchar_t));
        GlobalUnlock(drop);
        *static_cast<DWORD*>(GlobalLock(effect)) = DROPEFFECT_COPY;
        GlobalUnlock(effect);
        if (OpenClipboard(host_ ? host_->OwnerWindow() : nullptr)) {
            EmptyClipboard();
            ok = SetClipboardData(CF_HDROP, drop) != nullptr;
            if (ok) drop = nullptr;  // the clipboard owns it now
            if (SetClipboardData(RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT), effect)) effect = nullptr;
            CloseClipboard();
        }
    }
    if (drop) GlobalFree(drop);
    if (effect) GlobalFree(effect);
    SetStatus(ok ? TrF(L"Copied {0}: paste it into Discord or a folder", {std::filesystem::path(path).filename().wstring()})
                 : std::wstring(Tr(L"Couldn't copy to the clipboard")));
}

void ClipsScreen::ShowInFolder(const std::wstring& path) {
    ShowFileInExplorer(path);
    if (host_) host_->CloseOverlay();
}

void ClipsScreen::DeleteClip(const std::wstring& path) {
    if (!host_) return;
    const std::wstring name = std::filesystem::path(path).filename().wstring();
    host_->ShowModal(Tr(L"Delete this clip?"), TrF(L"{0} goes to the Recycle Bin.", {name}), true, [this, path] {
        if (RunOn(path) || ombra::ClipBusy(path)) {  // since the question came up
            SetStatus(Tr(L"The clip is in use"));
            return;
        }
        // From the player or a grid tile's menu: only the player holds the file open.
        const bool open = selected_ >= 0 && clips_[selected_].path == path;
        if (open) CloseFiles();
        else thumbs_.Release();  // one just closed may still be read
        NativeWindowBlocked(L"Recycle Bin: " + path);  // --drive reports it; an isolated instance deletes
        const bool ok = ombra::RecycleClip(path, host_->OwnerWindow());
        if (!ok) {
            if (open) LoadPlayer();
            SetStatus(Tr(L"Couldn't delete the clip"));
            return;
        }
        if (open) CloseClip();
        edits_.Drop(path);
        for (size_t i = 0; i < clips_.size(); ++i) {
            if (clips_[i].path != path) continue;
            clips_.erase(clips_.begin() + static_cast<ptrdiff_t>(i));
            if (selected_ > static_cast<int>(i)) --selected_;
            break;
        }
        UpdatePlace();
        hover_tile_ = -1;
        host_->RequestRepaint();
    }, nullptr, ModalButtons{N_(L"Delete"), N_(L"Cancel")});
}

bool ClipsScreen::ClipHeld(const ClipEntry& clip) const {
    return RunOn(clip.path) != nullptr || ombra::ClipBusy(clip.path);
}

void ClipsScreen::OpenRenamePrompt(const std::wstring& path, D2D1_POINT_2F at) {
    if (!host_) return;
    auto prompt = std::make_unique<TextPromptPopup>();
    prompt->caption = Tr(L"Rename");
    prompt->grow = true;  // a clip's name is often longer than the prompt's usual width
    prompt->outside_commits = false;  // a rename is on disk at once: only Enter does it
    prompt->Field().max_length = 200;  // ClipRenameTarget has the last word, with the folder's length
    prompt->SetText(std::filesystem::path(path).stem().wstring());
    prompt->validate = [path](const std::wstring& text) -> std::wstring {
        std::wstring why;
        if (ombra::ClipRenameTarget(path, text, &why).empty()) return Tr(why);
        return {};
    };
    prompt->on_commit = [this, path](const std::wstring& text) { RenameClip(path, text); };
    host_->ShowPopup(std::move(prompt), D2D1::RectF(at.x, at.y, at.x, at.y));
}

// In place, keeping its details and thumbnail: only the name and, for a clip named after its game
// at the top of the clips folder, its game change.
void ClipsScreen::RenameClip(const std::wstring& path, const std::wstring& name) {
    int index = -1;
    for (size_t i = 0; i < clips_.size() && index < 0; ++i)
        if (clips_[i].path == path) index = static_cast<int>(i);
    if (index < 0 || selected_ >= 0) return;
    // The prompt may have stayed open while an add-on or an export took the clip.
    if (ClipHeld(clips_[index])) {
        SetStatus(Tr(L"The clip is in use"));
        return;
    }
    std::wstring why;
    const std::wstring target = ombra::ClipRenameTarget(path, name, &why);
    thumbs_.Release();  // the clip just closed may still be read
    if (target.empty() || !ombra::RenameClip(path, target, &why)) {
        SetStatus(Tr(why));
        return;
    }
    if (target == path) return;
    ClipEntry& c = clips_[index];
    c.path = target;
    edits_.Move(path, target);
    // At the top of a listed folder (any spelling of it), the game comes from the name.
    const std::filesystem::path parent = std::filesystem::path(target).parent_path();
    for (const std::wstring& root : ListedRoots(root_)) {
        std::error_code ec;
        if (!root.empty() && std::filesystem::equivalent(parent, root, ec)) {
            c.game = GameOf(target, parent);
            break;
        }
    }
    RebuildGames();
    // Details still on their way under the old name would never land: ask again under the new one.
    if (!c.info_loaded) LoadDetails(generation_, {target});
    if (host_) host_->RequestRepaint();
}

// What the buttons do at the playhead, at the point pressed (or the playhead, from the keyboard).
bool ClipsScreen::OnTimelineMenu(std::optional<D2D1_POINT_2F> pt) {
    if (full_screen_ || !PlayerReady() || drag_ != Drag::None || clips_[selected_].duration_s <= 0.0) return false;
    const bool keyboard = !pt;
    if (keyboard) pt = D2D1::Point2F(TimelineX(player_ ? player_->Position() : 0.0), strip_rect_.top);
    if (!keyboard) {
        const Hit h = HitAt(*pt);
        if (h.kind != Hit::Timeline && h.kind != Hit::InHandle && h.kind != Hit::OutHandle && h.kind != Hit::Marker && h.kind != Hit::Restore) return false;
    }
    const double dur = clips_[selected_].duration_s;
    double at = keyboard ? PlayheadFrameS() : TimelineTime(pt->x);
    int64_t frame = 0;
    if (fps_ > 0.0) {
        const int64_t last = std::max<int64_t>(0, FrameAt(dur, fps_) - 1);
        frame = (std::min)(keyboard ? CurrentFrame() : FrameAt(at, fps_), last);
        at = frame / fps_;
    }
    const double end = fps_ > 0.0 ? (frame + 1) / fps_ : at;
    const size_t part = edit_.PartAt(at);
    const bool gone = edit_.Removed(part);

    std::vector<MenuItem> items(5);
    items[0].label = Tr(L"Split here");
    items[0].icon = IconType::Scissors;
    items[1].label = gone ? Tr(L"Restore part") : Tr(L"Delete part");
    items[1].icon = gone ? IconType::Replay : IconType::Trash;
    items[1].enabled = edit_.Parts() > 1;
    items[2].kind = MenuItem::Kind::Separator;
    items[3].label = Tr(L"Start here");
    items[3].icon = IconType::TrimStart;
    items[4].label = Tr(L"End here");
    items[4].icon = IconType::TrimEnd;
    host_->ShowMenu(D2D1::RectF(pt->x, pt->y, pt->x, pt->y), std::move(items),
                    [this, path = clips_[selected_].path, at, end, part, gone](int row, int) {
        if (selected_ < 0 || clips_[selected_].path != path || drag_ != Drag::None) return;
        switch (row) {
            case 0: SplitAt(at); break;
            case 1: SetPartRemoved(part, !gone); break;
            case 3: StartRangeAt(at); break;
            case 4: EndRangeAt(end); break;
            default: break;
        }
        if (host_) host_->RequestRepaint();
    });
    return true;
}

bool ClipsScreen::OnContextMenu(std::optional<D2D1_POINT_2F> pt) {
    if (!host_) return false;
    if (selected_ >= 0) return OnTimelineMenu(pt);
    // The grid has no selection, so the keyboard's menu is the tile under the pointer, opened at
    // the pointer (the tile under it now: a scroll or a filter may have moved it).
    const bool keyboard = !pt;
    if (keyboard) pt = pointer_;
    if (!pt) return false;
    const Hit h = HitAt(*pt);
    const std::vector<int> vis = Visible();
    if (h.kind != Hit::Tile || h.index < 0 || h.index >= static_cast<int>(vis.size())) return false;
    const D2D1_POINT_2F at = *pt;
    const ClipEntry& clip = clips_[vis[h.index]];
    // Neither a clip an add-on is working on nor one a trim is reading (ClipBusy, maybe from an
    // earlier overlay) is deleted under it. Play on the latter explains itself (OpenClip).
    auto held = [this](const ClipEntry& c) { return ClipHeld(c); };

    enum Act { None, Play, Copy, Show, Rename, AddOns, Delete };
    std::vector<MenuItem> items;
    std::vector<Act> acts;  // per row
    auto add = [&](Act a, const wchar_t* label, IconType icon, bool enabled, bool danger) {
        MenuItem m;
        m.label = Tr(label);
        m.icon = icon;
        m.enabled = enabled;
        m.danger = danger;
        items.push_back(std::move(m));
        acts.push_back(a);
    };
    auto separator = [&] {
        MenuItem m;
        m.kind = MenuItem::Kind::Separator;
        items.push_back(std::move(m));
        acts.push_back(None);
    };
    add(Play, N_(L"Play"), IconType::Play, true, false);
    add(Copy, N_(L"Copy"), IconType::Copy, true, false);
    add(Show, N_(L"Show in folder"), IconType::Folder, true, false);
    add(Rename, N_(L"Rename"), IconType::Pencil, !held(clip), false);
    // One row whose submenu groups each add-on's actions under its name. An action that wouldn't
    // start stays listed, off, saying why; a running add-on's shows its progress on its own clip.
    std::vector<std::pair<std::string, std::string>> child_acts;  // per submenu row: add-on, action
    if (!addon_actions_.empty()) {
        add(AddOns, N_(L"Add-ons"), IconType::Puzzle, true, false);
        std::vector<MenuItem>& children = items.back().children;
        const auto picture = [this](const ClipAddonActions& a) { return AddonImage(a); };
        // Once one add-on has a picture, the others get the puzzle, so the names line up.
        const bool pictures = std::any_of(addon_actions_.begin(), addon_actions_.end(), picture);
        for (const ClipAddonActions& a : addon_actions_) {
            MenuItem heading;
            heading.kind = MenuItem::Kind::Heading;
            heading.label = a.name;
            heading.enabled = a.state == "ready" || a.state == "needs_setting";
            if (pictures) heading.picture.emplace(picture(a), IconType::Puzzle, AddonTint(a.addon));
            children.push_back(std::move(heading));
            child_acts.emplace_back();
            const ClipAddonRun* run = nullptr;
            for (const ClipAddonRun& r : runs_)
                if (r.addon == a.addon) run = &r;
            const bool starting = IsStarting(a.addon);
            const std::wstring why = AddonWhy(a.state);
            for (const auto& [id, title] : a.actions) {
                MenuItem m;
                m.label = title;
                m.enabled = why.empty() && !run && !starting && !held(clip);
                if (!why.empty()) m.detail = why;
                else if (run && run->action == id && _wcsicmp(run->path.c_str(), clip.path.c_str()) == 0 && run->fraction >= 0)
                    m.detail = std::to_wstring(static_cast<int>(run->fraction * 100.0 + 0.5)) + L"%";
                else if ((run && run->action == id) || starting) m.detail = Tr(L"Running");
                // An off row names nothing to start, should a pick reach it anyway.
                if (m.enabled) child_acts.emplace_back(a.addon, id);
                else child_acts.emplace_back();
                children.push_back(std::move(m));
            }
        }
    }
    separator();
    add(Delete, N_(L"Delete"), IconType::Trash, !held(clip), true);

    // By path, not index: a refresh may reorder or drop clips while the menu is open.
    host_->ShowMenu(D2D1::RectF(at.x, at.y, at.x, at.y), std::move(items),
                    [this, path = clip.path, at, acts, child_acts, held](int row, int child) {
        if (row < 0 || row >= static_cast<int>(acts.size()) || selected_ >= 0) return;
        int index = -1;
        for (size_t i = 0; i < clips_.size() && index < 0; ++i)
            if (clips_[i].path == path) index = static_cast<int>(i);
        if (index < 0) return;
        switch (acts[row]) {
            case Play: OpenClip(index); break;
            case Copy: CopyToClipboard(path); break;
            case Show: ShowInFolder(path); break;
            case Rename: if (!held(clips_[index])) OpenRenamePrompt(path, at); break;
            case AddOns:
                if (child >= 0 && child < static_cast<int>(child_acts.size()) && !child_acts[child].first.empty() &&
                    !held(clips_[index]))
                    StartAddonAction(child_acts[child].first, child_acts[child].second, path);
                break;
            case Delete: if (!held(clips_[index])) DeleteClip(path); break;
            case None: break;
        }
        if (host_) host_->RequestRepaint();
    });
    return true;
}

// ---- layout and drawing ------------------------------------------------------------------

float ClipsScreen::PanelHeightFor(float width, const Theme& theme, float dpi_scale) {
    const Sizes& z = theme.size;
    const float pad = z.card_padding() * dpi_scale;
    const float chrome = (TitleBlockDip(z) + PlayerBelowDip(z)) * dpi_scale + 2.0f * pad;
    return (width - 2.0f * pad) * 9.0f / 16.0f + chrome;
}

void ClipsScreen::MeasureRow(const LayoutContext& ctx) {
    const Theme& t = *ctx.theme;
    const double known = clips_[selected_].duration_s, dur = known > 0 ? known : (player_ ? player_->Duration() : 0.0);
    // Its widest form for this clip, so a short one doesn't reserve room for an hour. Every digit
    // becomes 0: digit widths differ. Length not known yet: assume long.
    std::wstring readout = dur > 0 ? FormatPrecise(dur) + L" / " + FormatClipLength(dur) : std::wstring(L"00:00.00 / 00:00");
    for (wchar_t& ch : readout)
        if (ch >= L'0' && ch <= L'9') ch = L'0';
    // The readout's own width stands for the font and the scale.
    const float readout_w = t.MeasureText(t.Font(TypeRole::Body), readout).width;
    std::wstring key = std::to_wstring(readout_w) + L"|" + std::to_wstring(ctx.dpi_scale) + L"|" + std::to_wstring(place_.count);
    if (key == row_widths_.key) return;
    row_widths_ = {key, readout_w, 0.0f};

    const std::wstring widest(std::to_wstring(place_.count).size(), L'0');
    row_widths_.place = std::ceil(t.MeasureText(t.Font(TypeRole::Body), TrF(L"{0} of {1}", {widest, widest})).width);
}

float ClipsScreen::LayoutPlace(float right, float y, float h, const Sizes& z) {
    prev_clip_btn_.visible = next_clip_btn_.visible = place_.count > 1;
    if (place_.count < 2) return right;
    const float gap = z.space_xs() * s_;
    next_clip_btn_.bounds = D2D1::RectF(right - h, y, right, y + h);
    const float text_r = next_clip_btn_.bounds.left - gap;
    prev_clip_btn_.bounds = D2D1::RectF(text_r - row_widths_.place - gap - h, y, text_r - row_widths_.place - gap, y + h);
    return prev_clip_btn_.bounds.left;
}

void ClipsScreen::DrawPlace(Canvas& canvas, const Theme& theme) {
    ID2D1DeviceContext* const dc = canvas.native();
    if (place_.count < 2) return;
    prev_clip_btn_.enabled = place_.at > 0;
    next_clip_btn_.enabled = place_.at + 1 < place_.count;
    const paint::Paint p{dc, theme, s_};
    p.Text(TrF(L"{0} of {1}", {std::to_wstring(place_.at + 1), std::to_wstring(place_.count)}), TypeRole::Body,
           D2D1::RectF(prev_clip_btn_.bounds.right, prev_clip_btn_.bounds.top, next_clip_btn_.bounds.left, prev_clip_btn_.bounds.bottom),
           theme.color.text2, {TextAlign::Center});
    prev_clip_btn_.Draw(canvas, theme, s_);
    next_clip_btn_.Draw(canvas, theme, s_);
}

void ClipsScreen::Layout(const D2D1_RECT_F& outer, float dpi_scale) {
    // One panel around everything, as Settings': the screen reads over a game either way,
    // floating or attached.
    const Theme& t = host_ ? host_->GetTheme() : DefaultTheme();
    const Sizes& z = t.size;
    const float s = dpi_scale;
    card_rect_ = outer;
    const float pad = z.card_padding() * s;
    D2D1_RECT_F bounds = D2D1::RectF(outer.left + pad, outer.top + pad, outer.right - pad, outer.bottom - pad);
    bounds_ = bounds;
    main_right_ = bounds.right;
    s_ = dpi_scale;
    float W = bounds.right - bounds.left;
    for (Control* b : Buttons()) b->focused = b->focus_visible = false;
    for (Control* b : SidebarControls()) b->focused = b->focus_visible = false;
    side_card_ = addon_view_ = {};
    addon_bar_.Place(0, 0, 0, 0, 0, 0);
    LayoutContext ctx;
    ctx.dpi_scale = s;
    ctx.theme = &t;

    if (selected_ < 0) {
        // Header: title and count left, Open folder right; chips under it when there's more than one game.
        const D2D1_SIZE_F of = open_folder_btn_.Measure(LayoutConstraints{}, ctx);
        const float text_h = (LineHeight(TypeRole::Title) + LineHeight(TypeRole::Caption)) * s;
        const float oy = bounds.top + (text_h - of.height) * 0.5f;
        open_folder_btn_.bounds = D2D1::RectF(bounds.right - of.width, oy, bounds.right, oy + of.height);
        sort_select_.visible = clips_.size() > 1;
        {
            const D2D1_SIZE_F m = sort_select_.Measure(LayoutConstraints{}, ctx);
            const float sr = open_folder_btn_.bounds.left - z.space_sm() * s;
            sort_select_.bounds = D2D1::RectF(sr - m.width, oy, sr, oy + of.height);
        }
        float y = bounds.top + HeaderDip(z) * s;
        filter_chips_.visible = games_.size() > 1;
        if (filter_chips_.visible) {
            filter_chips_.options = {Tr(L"All")};
            filter_chips_.options.insert(filter_chips_.options.end(), games_.begin(), games_.end());
            filter_chips_.selected = filter_ + 1;
            const D2D1_SIZE_F m = filter_chips_.Measure(LayoutConstraints{}, ctx);
            filter_chips_.bounds = D2D1::RectF(bounds.left, y, (std::min)(bounds.right, bounds.left + m.width), y + m.height);
            y += m.height + z.space_md() * s;
        }
        grid_rect_ = D2D1::RectF(bounds.left, y, bounds.right, bounds.bottom);

        const float gap = z.space_lg() * s;
        const float tpad = z.space_sm() * s;
        const int cols = (std::max)(1, static_cast<int>((W + gap) / (kTileMinWidthDip * s + gap)));
        const float tile_w = (W - gap * (cols - 1)) / cols;
        const float tile_h = tpad + (tile_w - 2.0f * tpad) * 9.0f / 16.0f + TileMetaDip(z) * s;
        const std::vector<int> vis = Visible();
        tile_rects_.clear();
        for (size_t i = 0; i < vis.size(); ++i) {
            const int r = static_cast<int>(i) / cols, c = static_cast<int>(i) % cols;
            const float x = bounds.left + c * (tile_w + gap);
            const float ty = grid_rect_.top + r * (tile_h + gap);
            tile_rects_.push_back(D2D1::RectF(x, ty, x + tile_w, ty + tile_h));
        }
        const int rows = (static_cast<int>(vis.size()) + cols - 1) / cols;
        content_h_ = rows > 0 ? rows * tile_h + (rows - 1) * gap : 0.0f;
        if (reveal_) {  // back from another clip than the one that was clicked: that one is in view
            const auto it = std::find_if(vis.begin(), vis.end(), [&](int i) { return clips_[i].path == last_open_; });
            if (it != vis.end()) {
                const D2D1_RECT_F& r = tile_rects_[static_cast<size_t>(it - vis.begin())];
                scroll_y_ = std::clamp(scroll_y_, (std::min)(r.bottom - grid_rect_.bottom, r.top - grid_rect_.top), r.top - grid_rect_.top);
            }
            reveal_ = false;
        }
        scroll_y_ = std::clamp(scroll_y_, 0.0f, (std::max)(0.0f, content_h_ - (grid_rect_.bottom - grid_rect_.top)));
        return;
    }

    full_btn_.icon = full_screen_ ? IconType::Minimize : IconType::Maximize;
    full_btn_.tooltip = WithKey(full_screen_ ? Tr(L"Leave full screen") : Tr(L"Full screen"), ClipAction::FullScreen);
    MeasureRow(ctx);
    if (full_screen_) {
        LayoutFullScreen(ctx);
        return;
    }

    // Player: title row, video, timeline, transport + actions, status line.
    const float title_h = TitleBlockDip(z) * s;
    const D2D1_SIZE_F cb = close_btn_.Measure(LayoutConstraints{}, ctx);
    const float text_h = (LineHeight(TypeRole::Label) + LineHeight(TypeRole::Caption)) * s;
    const float close_y = bounds.top + (text_h - cb.height) * 0.5f;
    close_btn_.bounds = D2D1::RectF(bounds.right - cb.width, close_y, bounds.right, close_y + cb.height);
    {  // What concerns the file is up here, Delete farthest from Close.
        const float hh = z.control() * s, hy = bounds.top + (text_h - hh) * 0.5f;
        float hx = close_btn_.bounds.left - z.space_sm() * s;
        for (Control* b : std::initializer_list<Control*>{&show_btn_, &delete_btn_}) {
            const float w = b->Measure(LayoutConstraints{}, ctx).width;
            b->bounds = D2D1::RectF(hx - w, hy, hx, hy + hh);
            hx -= w + z.space_sm() * s;
        }
        title_right_ = LayoutPlace(hx - z.space_sm() * s, hy, hh, z) - z.space_md() * s;
    }
    const float col = SidebarColumn(outer.right - outer.left, t, s), VW = W - col;
    // Beside the video: the sidebar. Under both, the full width: transport and speed left, the frame
    // and trim tools centred with Reset's place beside them.
    const float bh = z.control() * s, sm = z.space_sm() * s, md = z.space_md() * s, xs = z.space_xs() * s;
    const float vol_w = volume_.Measure(LayoutConstraints{}, ctx).width;
    const float speed_w = speed_select_.Measure(LayoutConstraints{}, ctx).width;
    const float reset_w = reset_btn_.Measure(LayoutConstraints{}, ctx).width;
    const float inner = z.space_xxs() * s, tool_h = bh - 2.0f * inner, tool_w = bh + xs;
    float split_w = tool_w;
    const float divider = 2.0f * xs;
    float tools_w = 2.0f * inner + 8.0f * tool_w + 3.0f * divider;
    const float left_w = bh + xs + vol_w + md + row_widths_.readout + md + speed_w;
    split_btn_.label.clear();
    // Its name goes first where even a row of their own is too narrow.
    const Theme& th = *ctx.theme;
    const float named_w = (z.icon() + z.space_xs() + 2.0f * z.space_sm()) * s + th.MeasureText(th.Font(TypeRole::Body), Tr(L"Split")).width * s;
    if (left_w + md + tools_w - tool_w + named_w + sm + reset_w <= W) {
        split_btn_.label = Tr(L"Split");
        split_w = named_w;
        tools_w += named_w - tool_w;
    }
    const float below = PlayerBelowDip(z) * s;
    float avail_h = (bounds.bottom - bounds.top) - title_h - below;
    // In a low window the strip gives way before the video does.
    const float strip_gives = std::clamp(std::ceil(VW * 9.0f / 16.0f - avail_h), 0.0f, (kStripDip - kStripMinDip) * s);
    avail_h += strip_gives;
    float vw = VW, vh = VW * 9.0f / 16.0f;
    if (vh > avail_h) { vh = avail_h; vw = vh * 16.0f / 9.0f; }
    const float vx = bounds.left + (VW - vw) * 0.5f;
    video_rect_ = D2D1::RectF(vx, bounds.top + title_h, vx + vw, bounds.top + title_h + vh);
    {
        const float b = z.control() * s, in = (z.space_sm() + z.space_xs()) * s;  // its box's padding, then the gap
        full_btn_.bounds = D2D1::RectF(video_rect_.right - in - b, video_rect_.bottom - in - b, video_rect_.right - in, video_rect_.bottom - in);
        full_btn_.visible = PlayerReady();
    }

    LayoutSidebar(D2D1::RectF(bounds.right - col + md, video_rect_.top, bounds.right, video_rect_.bottom), ctx);

    const float cy = video_rect_.bottom + sm + (ControlsDip(z) * s - bh) * 0.5f;
    const float tl = video_rect_.bottom + sm + ControlsDip(z) * s;
    // The handles stand outside what they keep, so the strip leaves each of them its width.
    strip_rect_ = D2D1::RectF(bounds.left + sm, tl + MarkerBandDip(z) * s, bounds.right - sm, tl + (MarkerBandDip(z) + kStripDip) * s - strip_gives);
    timeline_rect_ = D2D1::RectF(strip_rect_.left, tl, strip_rect_.right, strip_rect_.bottom + TimesDip(z) * s);

    float x = bounds.left;
    play_btn_.bounds = D2D1::RectF(x, cy, x + bh, cy + bh);
    x += bh + xs;
    volume_.bounds = D2D1::RectF(x, cy, x + vol_w, cy + bh);
    x += vol_w + md + row_widths_.readout + md;
    speed_select_.bounds = D2D1::RectF(x, cy, x + speed_w, cy + bh);
    const float last = bounds.right - reset_w - sm - tools_w;  // the furthest right the tools can start
    // Speed, only the preview's, gives way if even its own row is too narrow.
    speed_select_.visible = x + speed_w + md <= last;
    if (speed_select_.visible) x += speed_w + md;
    const double rate = player_ ? player_->Rate() : 1.0;
    for (int i = 0; i < static_cast<int>(std::size(kPreviewRates)); ++i)
        if (kPreviewRates[i] == rate) speed_select_.selected = i;

    x = std::round((std::max)(x, (std::min)((bounds.left + bounds.right - tools_w) * 0.5f, last)));
    tools_box_ = D2D1::RectF(x, cy, x + tools_w, cy + bh);
    x += inner;
    tool_dividers_.clear();
    for (IconButtonControl* b : {&undo_btn_, &redo_btn_, &step_back_btn_, &step_fwd_btn_, &start_btn_, &end_btn_, &split_btn_, &part_btn_}) {
        if (b == &step_back_btn_ || b == &start_btn_ || b == &split_btn_) {
            tool_dividers_.push_back(std::round(x + divider * 0.5f));
            x += divider;
        }
        const float w = b == &split_btn_ ? split_w : tool_w;
        b->visible = b->ring_inside = true;
        b->bounds = D2D1::RectF(x, cy + inner, x + w, cy + inner + tool_h);
        x += w;
    }
    const bool gone = edit_.Removed(PartAtPlayhead());
    part_btn_.icon = gone ? IconType::Replay : IconType::Trash;
    part_btn_.tooltip = gone ? std::wstring(Tr(L"Restore part")) : WithKey(Tr(L"Delete part"), ClipAction::DeletePart);
    // Only while there is something to reset; its place is kept.
    reset_btn_.visible = Edited();
    reset_btn_.bounds = D2D1::RectF(tools_box_.right + sm, cy, tools_box_.right + sm + reset_w, cy + bh);

    store_btn_.visible = needs_extension_.has_value();
    const D2D1_SIZE_F sb = store_btn_.Measure(LayoutConstraints{}, ctx);
    const float scx = (video_rect_.left + video_rect_.right) * 0.5f;
    const float scy = (video_rect_.top + video_rect_.bottom) * 0.5f + LineHeight(TypeRole::Body) * s + z.space_md() * s;
    store_btn_.bounds = D2D1::RectF(scx - sb.width * 0.5f, scy, scx + sb.width * 0.5f, scy + sb.height);
}

// The video is the whole view; its controls sit on one panel near the bottom.
void ClipsScreen::LayoutFullScreen(const LayoutContext& ctx) {
    const Sizes& z = ctx.theme->size;
    const float s = ctx.dpi_scale;
    video_rect_ = card_rect_;
    strip_rect_ = {};
    restore_btns_.clear();
    const float bh = z.control() * s, pad = z.space_lg() * s, gap = z.space_xs() * s;
    const float view_w = card_rect_.right - card_rect_.left;
    const float w = (std::min)(1200.0f * s, view_w - 2.0f * z.space_xl() * s);
    const float h = z.space_sm() * s + bh + z.space_xs() * s + bh + z.space_md() * s;
    const float left = std::round(card_rect_.left + (view_w - w) * 0.5f), bottom = card_rect_.bottom - z.space_xl() * s;
    bar_rect_ = D2D1::RectF(left, bottom - h, left + w, bottom);
    timeline_rect_ = D2D1::RectF(left + pad + gap, bar_rect_.top + z.space_sm() * s, bar_rect_.right - pad - gap, bar_rect_.top + z.space_sm() * s + bh);

    const float cy = timeline_rect_.bottom + z.space_xs() * s;
    float x = left + pad - gap;
    const auto place = [&](Control& c, float cw) {
        c.visible = true;
        c.bounds = D2D1::RectF(x, cy, x + cw, cy + bh);
        x += cw + gap;
    };
    place(play_btn_, bh);
    place(volume_, volume_.Measure(LayoutConstraints{}, ctx).width);
    // Room for the hundredths it shows paused, so nothing moves on play and pause.
    x += z.space_sm() * s + row_widths_.readout + z.space_md() * s;
    place(speed_select_, speed_select_.Measure(LayoutConstraints{}, ctx).width);
    const double rate = player_ ? player_->Rate() : 1.0;
    for (int i = 0; i < static_cast<int>(std::size(kPreviewRates)); ++i)
        if (kPreviewRates[i] == rate) speed_select_.selected = i;
    step_back_btn_.ring_inside = step_fwd_btn_.ring_inside = false;
    place(step_back_btn_, bh);
    place(step_fwd_btn_, bh);

    float r = bar_rect_.right - pad + gap;
    full_btn_.visible = true;
    full_btn_.bounds = D2D1::RectF(r - bh, cy, r, cy + bh);
    r -= bh + z.space_sm() * s;
    copy_btn_.visible = true;
    copy_btn_.bounds = D2D1::RectF(r - copy_btn_.Measure(LayoutConstraints{}, ctx).width, cy, r, cy + bh);
    note_right_ = LayoutPlace(copy_btn_.bounds.left - z.space_md() * s, cy, bh, z) - z.space_md() * s;
}

void ClipsScreen::DrawFullScreen(Canvas& canvas, const Theme& theme) {
    ID2D1DeviceContext* const dc = canvas.native();
    const float s = s_;
    const paint::Paint p{dc, theme, s};
    const ColorRoles& c = theme.color;
    const Sizes& z = theme.size;
    DrawVideo(canvas, theme, 0.0f);
    if (bar_hidden_) return;

    const float r = z.radius_panel() * s;
    p.Fill(bar_rect_, r, c.panel);
    p.CardEdge(bar_rect_, r);

    const double dur = clips_[selected_].duration_s;
    const float tcy = paint::Cy(timeline_rect_), th = 2.0f * s;
    const D2D1_RECT_F track = D2D1::RectF(timeline_rect_.left, tcy - th, timeline_rect_.right, tcy + th);
    p.Fill(track, th, c.line_strong);
    if (dur > 0.0) {
        // Only the kept parts play: it shows which they are, but they aren't edited here.
        const bool cut = Cut();
        const float px = TimelineX(player_ ? player_->Position() : 0.0);
        for (const ombra::ClipRange& part : Kept()) {
            const float x0 = cut ? TimelineX(part.start_s) : track.left, x1 = TimelineX(part.end_s);
            if (cut) p.Fill(D2D1::RectF(x0, track.top, x1, track.bottom), 0.0f, c.accent_line);
            if (px > x0) p.Fill(D2D1::RectF(x0, track.top, (std::min)(px, x1), track.bottom), cut ? 0.0f : th, c.text);
        }
        DrawMarkers(dc, theme, track);
        p.Circle(px, tcy, 6.0f * s, c.text);
    }

    const bool ready = PlayerReady();
    play_btn_.icon = PlayingNow() ? IconType::Pause : IconType::Play;
    volume_.value = player_ ? player_->Volume() : 1.0;
    volume_.muted = player_ && player_->Muted();
    copy_btn_.enabled = !busy_ && !export_.active && !SizeRefused();
    full_btn_.enabled = true;
    for (Control* b : std::initializer_list<Control*>{&play_btn_, &volume_, &speed_select_, &step_back_btn_, &step_fwd_btn_}) b->enabled = ready;
    p.Text(Readout(), TypeRole::Body,
           D2D1::RectF(volume_.bounds.right + z.space_md() * s, play_btn_.bounds.top, speed_select_.bounds.left, play_btn_.bounds.bottom), c.text);
    DrawPlace(canvas, theme);
    for (Control* b : Buttons())
        if (b != &prev_clip_btn_ && b != &next_clip_btn_) b->Draw(canvas, theme, s);

    // What Copy is doing, or did.
    std::wstring note;
    if (export_.active) {
        note = export_.finishing ? std::wstring(Tr(L"Finishing…"))
                                 : TrF(L"Saving {0}%", {std::to_wstring(export_.total ? export_.done * 100 / export_.total : 0)});
    } else if (motion::NowMs() < status_until_) {
        note = status_;
    }
    if (!note.empty())
        p.Text(note, TypeRole::Caption, D2D1::RectF(step_fwd_btn_.bounds.right + z.space_md() * s, copy_btn_.bounds.top,
                                                    note_right_, copy_btn_.bounds.bottom),
               c.text2, {TextAlign::Trailing, false, true});
}

std::wstring ClipsScreen::Readout() const {
    const double known = selected_ >= 0 ? clips_[selected_].duration_s : 0.0;
    const double dur = known > 0 ? known : (player_ ? player_->Duration() : 0.0);
    // Paused, it shows hundredths: a frame step has to visibly move it.
    const bool paused = player_ && !player_->Playing() && fps_ > 0.0;
    const double pos = paused ? CurrentFrame() / fps_ : (player_ ? player_->Position() : 0.0);
    return (paused ? FormatPrecise(pos) : FormatClipLength(pos)) + L" / " + FormatClipLength(dur);
}

void ClipsScreen::Draw(Canvas& canvas, const Theme& theme, float dpi_scale) {
    ID2D1DeviceContext* const dc = canvas.native();
    if (full_screen_ && selected_ >= 0) {
        DrawFullScreen(canvas, theme);
        return;
    }
    const float s = dpi_scale;
    const paint::Paint p{dc, theme, s};
    const ColorRoles& c = theme.color;
    const Sizes& z = theme.size;
    {
        const float r = z.radius_panel() * s;
        p.Fill(card_rect_, r, c.panel);
        p.CardEdge(card_rect_, r);
    }

    if (selected_ < 0) {
        const std::vector<int> vis = Visible();
        uint64_t total = 0;
        for (const auto& clip : clips_) total += clip.bytes;
        const float text_r = (sort_select_.visible ? sort_select_.bounds.left : open_folder_btn_.bounds.left) - z.space_sm() * s;
        const float title_b = bounds_.top + LineHeight(TypeRole::Title) * s;
        p.Text(Tr(L"Clips"), TypeRole::Title, D2D1::RectF(bounds_.left, bounds_.top, text_r, title_b), c.text);
        // A tile menu's result (Copied, Couldn't delete) stands in for the count while it lasts.
        const bool status = !status_.empty() && motion::NowMs() < status_until_;
        const std::wstring sub = status ? status_
                                 : loading_ && clips_.empty()
                                     ? std::wstring(Tr(L"Looking for clips…"))
                                     : ombra::TrNF(clips_.size(), L"{0} clip · {1}", L"{0} clips · {1}",
                                                   {std::to_wstring(clips_.size()), FormatClipBytes(total)});
        p.Text(sub, TypeRole::Caption, D2D1::RectF(bounds_.left, title_b, text_r, title_b + LineHeight(TypeRole::Caption) * s),
               status ? c.text2 : c.text3);
        open_folder_btn_.Draw(canvas, theme, s);
        sort_select_.Draw(canvas, theme, s);

        filter_chips_.Draw(canvas, theme, s);

        if (clips_.empty() && !loading_) {
            const float cy = paint::Cy(grid_rect_);
            const float icon = z.space_xxl() * s;
            DrawIcon(dc, theme, IconType::Film, (bounds_.left + bounds_.right) * 0.5f, cy - icon, icon, p.B(c.text3).Get());
            const float lb = LineHeight(TypeRole::Label) * s;
            p.Text(Tr(L"No clips yet"), TypeRole::Label, D2D1::RectF(bounds_.left, cy, bounds_.right, cy + lb), c.text, {TextAlign::Center});
            p.Text(Tr(L"Saved replays show up here."), TypeRole::Caption,
                   D2D1::RectF(bounds_.left, cy + lb, bounds_.right, cy + lb + LineHeight(TypeRole::Caption) * s), c.text3,
                   {TextAlign::Center});
            bar_.Place(0, 0, 0, 0, 0, 0);  // no grid, no bar
            return;
        }

        // Tiles as the Capture page's: raised, a hairline edge, the hover layer; the picture inset.
        const float tpad = z.space_sm() * s;
        for (const auto& b : run_cancel_btns_) b->visible = false;  // DrawRun shows those it places
        dc->PushAxisAlignedClip(grid_rect_, D2D1_ANTIALIAS_MODE_ALIASED);
        for (size_t i = 0; i < vis.size() && i < tile_rects_.size(); ++i) {
            D2D1_RECT_F r = tile_rects_[i];
            r.top -= scroll_y_;
            r.bottom -= scroll_y_;
            if (r.bottom < grid_rect_.top || r.top > grid_rect_.bottom) continue;
            ClipEntry& clip = clips_[vis[i]];
            const float rad = z.radius_card() * s;
            p.Fill(r, rad, c.raised);
            if (static_cast<int>(i) == hover_tile_) p.Fill(r, rad, c.HoverLayer());
            p.Stroke(r, rad, c.line_strong);

            const D2D1_RECT_F thumb = D2D1::RectF(r.left + tpad, r.top + tpad, r.right - tpad,
                                                  r.top + tpad + (r.right - r.left - 2.0f * tpad) * 9.0f / 16.0f);
            const float ir = z.radius_control() * s;
            p.Fill(thumb, ir, c.panel);
            if (!clip.thumb && !clip.thumb_bgra.empty()) {
                const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
                    D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
                dc->CreateBitmap(D2D1::SizeU(clip.thumb_w, clip.thumb_h), clip.thumb_bgra.data(), clip.thumb_w * 4, &props, &clip.thumb);
                clip.thumb_bgra.clear();
                clip.thumb_bgra.shrink_to_fit();
            }
            if (clip.thumb) {
                // Cover the 16:9 box (crop, never letterbox): a thumbnail of another shape still fills it.
                const D2D1_SIZE_F bs = clip.thumb->GetSize();
                const float bw = thumb.right - thumb.left, bh = thumb.bottom - thumb.top;
                const float k = (std::max)(bw / bs.width, bh / bs.height);
                const float dw = bs.width * k, dh = bs.height * k;
                const D2D1_RECT_F dst = D2D1::RectF(thumb.left + (bw - dw) * 0.5f, thumb.top + (bh - dh) * 0.5f,
                                                    thumb.left + (bw + dw) * 0.5f, thumb.top + (bh + dh) * 0.5f);
                ComPtr<ID2D1RoundedRectangleGeometry> clip_geo;
                ComPtr<ID2D1Factory> factory;
                dc->GetFactory(&factory);
                factory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(thumb, ir, ir), &clip_geo);
                ComPtr<ID2D1Layer> layer;
                dc->CreateLayer(&layer);
                dc->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), clip_geo.Get()), layer.Get());
                dc->DrawBitmap(clip.thumb.Get(), dst, 1.0f, D2D1_INTERPOLATION_MODE_LINEAR);
                dc->PopLayer();
            } else if (!RunOn(clip.path)) {  // a run's text takes the middle
                DrawIcon(dc, theme, IconType::Film, (thumb.left + thumb.right) * 0.5f, paint::Cy(thumb), z.space_xl() * s, p.B(c.text3).Get());
            }
            if (const ClipAddonRun* run = RunOn(clip.path)) {
                DrawRun(canvas, theme, thumb, *run, static_cast<size_t>(run - runs_.data()));
            } else if (clip.duration_s > 0.0) {
                // Over the picture in either theme: a dark scrim with white text, not a theme colour.
                const std::wstring d = FormatClipLength(clip.duration_s);
                const float bw = p.TextW(d, TypeRole::Caption) + 2.0f * z.space_xs() * s;
                const float bh = LineHeight(TypeRole::Caption) * s + z.space_xxs() * s;
                const float m = z.space_xs() * s;
                const D2D1_RECT_F badge = D2D1::RectF(thumb.right - m - bw, thumb.bottom - m - bh, thumb.right - m, thumb.bottom - m);
                p.Fill(badge, z.radius_inner() * s, D2D1::ColorF(0, 0, 0, 0.72f));
                p.Text(d, TypeRole::Caption, badge, D2D1::ColorF(1, 1, 1, 1), {TextAlign::Center});
            }
            const float tx = r.left + tpad, my = thumb.bottom + z.space_sm() * s;
            const float lb = LineHeight(TypeRole::Label) * s;
            p.Text(TitleOf(clip), TypeRole::Label, D2D1::RectF(tx, my, r.right - tpad, my + lb), c.text, {TextAlign::Leading, false, true});
            const std::wstring edited = clip.edited ? std::wstring(Tr(L"Unsaved edits")) + L"  ·  " : std::wstring();
            p.Text(edited + CaptionOf(clip, FormatWhen(clip.written) + L"  ·  " + FormatClipBytes(clip.bytes)), TypeRole::Caption,
                   D2D1::RectF(tx, my + lb, r.right - tpad, my + lb + LineHeight(TypeRole::Caption) * s), c.text3,
                   {TextAlign::Leading, false, true});
        }
        dc->PopAxisAlignedClip();

        // Scrollbar when the grid overflows, centred in the card padding beside it; that strip
        // takes presses.
        const float half = z.card_padding() * s * 0.5f;
        p.ScrollThumb(grid_rect_.right + half, grid_rect_.top, grid_rect_.bottom - grid_rect_.top, content_h_, scroll_y_);
        bar_.Place(grid_rect_.right + half, grid_rect_.top, grid_rect_.bottom - grid_rect_.top, content_h_,
                   z.control_xs() * s, half);
        return;
    }

    // ---- player
    const ClipEntry& clip = clips_[selected_];
    const float lb = LineHeight(TypeRole::Label) * s;
    const D2D1_RECT_F title_r = D2D1::RectF(bounds_.left, bounds_.top, title_right_, bounds_.top + lb);
    p.Text(TitleOf(clip), TypeRole::Label, title_r, c.text, {TextAlign::Leading, false, true});
    std::wstring length = FormatClipLength(clip.duration_s);
    if (Cut()) length = TrF(L"{0}, {1} after cuts", {length, FormatClipLength(ombra::RangesLength(Kept()))});
    p.Text(CaptionOf(clip, FormatWhen(clip.written) + L"  ·  " + length + L"  ·  " + FormatClipBytes(clip.bytes) + L"  ·  " +
                               std::filesystem::path(clip.path).filename().wstring()),
           TypeRole::Caption, D2D1::RectF(title_r.left, title_r.bottom, title_r.right, title_r.bottom + LineHeight(TypeRole::Caption) * s),
           c.text3, {TextAlign::Leading, false, true});
    DrawPlace(canvas, theme);
    close_btn_.Draw(canvas, theme, s);

    DrawSidebar(canvas, theme);

    DrawVideo(canvas, theme, z.radius_card() * s);
    const ClipPlayer::State st = player_ ? player_->GetState() : ClipPlayer::State::Failed;
    if (full_btn_.visible) {  // on its own box, as the header's buttons: the video under it can be any colour
        const float pad = z.space_xs() * s, r = z.control_radius(z.control() * s, s) + pad;
        const D2D1_RECT_F& b = full_btn_.bounds;
        full_box_ = D2D1::RectF(b.left - pad, b.top - pad, b.right + pad, b.bottom + pad);
        p.Fill(full_box_, r, c.card);
        p.Stroke(full_box_, r, c.line);
        full_btn_.Draw(canvas, theme, s);
    }

    DrawStrip(canvas, theme, clip.duration_s > 0 ? clip.duration_s : (player_ ? player_->Duration() : 0.0));

    // Transport and actions.
    play_btn_.icon = player_ && player_->Playing() ? IconType::Pause : IconType::Play;
    play_btn_.enabled = player_ && st == ClipPlayer::State::Ready;
    play_btn_.Draw(canvas, theme, s);

    // Volume: one level for every track (the engine has no per-track volume).
    volume_.value = player_ ? player_->Volume() : 1.0;
    volume_.muted = player_ && player_->Muted();
    volume_.enabled = play_btn_.enabled;
    volume_.Draw(canvas, theme, s);

    p.Text(Readout(), TypeRole::Body,
           D2D1::RectF(volume_.bounds.right + z.space_md() * s, play_btn_.bounds.top, speed_select_.visible ? speed_select_.bounds.left : tools_box_.left,
                       play_btn_.bounds.bottom),
           c.text);

    speed_select_.enabled = play_btn_.enabled;
    speed_select_.Draw(canvas, theme, s);

    {
        const float r = z.control_radius(tools_box_.bottom - tools_box_.top, s);
        p.Fill(tools_box_, r, c.raised);
        p.Stroke(tools_box_, r, c.line_strong);
        const float in = z.space_sm() * s;
        for (float dx : tool_dividers_) p.Line(dx, tools_box_.top + in, dx, tools_box_.bottom - in, c.line_strong, 1.0f);
        for (IconButtonControl* b : {&undo_btn_, &redo_btn_, &step_back_btn_, &step_fwd_btn_, &start_btn_, &end_btn_, &split_btn_, &part_btn_}) {
            b->enabled = b == &undo_btn_ ? !undo_.empty() : b == &redo_btn_ ? !redo_.empty() : play_btn_.enabled;
            b->Draw(canvas, theme, s);
        }
    }

    const bool exporting = export_.active;
    reset_btn_.enabled = Edited() && !busy_ && !exporting;
    delete_btn_.enabled = !exporting && !RunOn(clip.path);
    for (ButtonControl* b : {&reset_btn_, &show_btn_, &delete_btn_}) b->Draw(canvas, theme, s);
}

void ClipsScreen::DropStripPictures() {
    thumbs_.Drop();
    thumbs_for_.clear();
    strip_pics_.clear();
    strip_bitmaps_.clear();
}

void ClipsScreen::CloseFiles() {
    if (player_) player_->Close();
    thumbs_.Release();
    DropStripPictures();
}

// As many pictures as fit side by side, each from the middle of the time it covers.
void ClipsScreen::LoadStripPictures(double dur) {
    const float w = strip_rect_.right - strip_rect_.left, h = strip_rect_.bottom - strip_rect_.top;
    if (dur <= 0.0 || w <= 0.0f || h <= 0.0f || !player_ || !PlayerReady()) return;
    const int n = std::clamp(static_cast<int>(std::ceil(w / (h * 16.0f / 9.0f))), 1, 64);
    const std::wstring want = clips_[selected_].path + L"|" + std::to_wstring(n) + L"|" + std::to_wstring(std::lround(h)) + L"|" + std::to_wstring(dur);
    if (want == thumbs_for_) return;
    DropStripPictures();
    thumbs_for_ = want;
    strip_pics_.resize(n);
    strip_bitmaps_.resize(n);
    std::vector<double> times;
    for (int i = 0; i < n; ++i) times.push_back(dur * (i + 0.5) / n);
    thumbs_.Load(clips_[selected_].path, std::move(times), static_cast<uint32_t>(std::ceil(w / n)), static_cast<uint32_t>(std::ceil(h)), clips_[selected_].keyframes_s);
}

// The clip as pictures over its length: deleted parts and what the ends trim off are dark, the
// part Delete would take is outlined.
void ClipsScreen::DrawStrip(Canvas& canvas, const Theme& theme, double dur) {
    ID2D1DeviceContext* const dc = canvas.native();
    const float s = s_;
    const paint::Paint p{dc, theme, s};
    const ColorRoles& c = theme.color;
    const Sizes& z = theme.size;
    const D2D1_RECT_F& r = strip_rect_;
    const float rad = z.radius_inner() * s;
    restore_btns_.clear();
    if (dur <= 0.0) {
        p.Fill(r, rad, c.raised);
        return;
    }
    LoadStripPictures(dur);
    for (size_t i = 0; i < strip_pics_.size(); ++i) {
        if (thumbs_.Take(i, strip_pics_[i])) strip_bitmaps_[i].Reset();
        const StripThumbs::Picture& pic = strip_pics_[i];
        if (strip_bitmaps_[i] || pic.bgra.empty()) continue;
        const D2D1_BITMAP_PROPERTIES1 props =
            D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
        dc->CreateBitmap(D2D1::SizeU(pic.w, pic.h), pic.bgra.data(), pic.w * 4, &props, &strip_bitmaps_[i]);
    }

    const auto shade = [&](float x0, float x1) {
        if (x1 <= x0) return;
        D2D1_COLOR_F dark = c.panel;
        dark.a = 0.78f;
        p.Fill(D2D1::RectF(x0, r.top, x1, r.bottom), 0.0f, dark);
    };
    const float gap = edit_.Parts() > 1 ? z.space_xxs() * 0.5f * s : 0.0f;
    const float x_in = TimelineX(edit_.in), x_out = TimelineX(edit_.out);
    const float slot = strip_pics_.empty() ? 0.0f : (r.right - r.left) / strip_pics_.size();
    const auto part_rect = [&](size_t part) {
        const ombra::ClipRange t = edit_.Part(part, dur);
        return D2D1::RectF(TimelineX(t.start_s) + (part ? gap : 0.0f), r.top, TimelineX(t.end_s) - (part + 1 < edit_.Parts() ? gap : 0.0f), r.bottom);
    };
    ComPtr<ID2D1Factory> factory;
    dc->GetFactory(&factory);
    for (size_t part = 0; part < edit_.Parts(); ++part) {
        const D2D1_RECT_F b = part_rect(part);
        if (b.right <= b.left) continue;
        p.Fill(b, rad, c.raised);
        ComPtr<ID2D1RoundedRectangleGeometry> shape;
        factory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(b, rad, rad), &shape);
        dc->PushLayer(D2D1::LayerParameters1(b, shape.Get()), nullptr);
        for (size_t i = 0; i < strip_bitmaps_.size(); ++i) {
            const float x0 = r.left + slot * i;
            if (!strip_bitmaps_[i] || x0 >= b.right || x0 + slot <= b.left) continue;
            // Covers its place, cropped evenly.
            const D2D1_SIZE_F bs = strip_bitmaps_[i]->GetSize();
            const float k = (std::max)(slot / bs.width, (r.bottom - r.top) / bs.height);
            const float sw = slot / k, sh = (r.bottom - r.top) / k;
            const D2D1_RECT_F from = D2D1::RectF((bs.width - sw) * 0.5f, (bs.height - sh) * 0.5f, (bs.width + sw) * 0.5f, (bs.height + sh) * 0.5f);
            dc->DrawBitmap(strip_bitmaps_[i].Get(), D2D1::RectF(x0, r.top, x0 + slot, r.bottom), 1.0f, D2D1_INTERPOLATION_MODE_LINEAR, &from);
        }
        if (edit_.Removed(part)) {
            shade(b.left, b.right);
        } else {
            shade(b.left, (std::min)(b.right, x_in));
            shade((std::max)(b.left, x_out), b.right);
        }
        dc->PopLayer();
    }

    const float inset = 1.0f * s;
    if (const size_t part = PartAtPlayhead(); edit_.Parts() > 1 && PlayerReady()) {
        D2D1_RECT_F b = part_rect(part);
        if (!edit_.Removed(part)) {
            b.left = (std::max)(b.left, x_in);
            b.right = (std::min)(b.right, x_out);
        }
        if (b.right - b.left > 2.0f * inset)
            p.Stroke(D2D1::RectF(b.left + inset, b.top + inset, b.right - inset, b.bottom - inset), rad, edit_.Removed(part) ? c.text3 : c.text, 2.0f * s);
    }

    // Restore, on each deleted part with room for it; a narrower one has the button above and its menu.
    const std::wstring restore = Tr(L"Restore");
    const float icon = z.icon() * s, xs = z.space_xs() * s, pad = z.space_sm() * s;
    const float bw = pad + icon + xs + p.TextW(restore, TypeRole::Body) + 1.0f + pad;
    const float bh = (std::min)(z.control_sm() * s, r.bottom - r.top - 2.0f * xs);
    for (size_t part = 0; part < edit_.Parts(); ++part) {
        const D2D1_RECT_F b = part_rect(part);
        if (!edit_.Removed(part) || b.right <= x_in || b.left >= x_out || b.right - b.left < bw + 2.0f * xs) continue;
        const float x = std::round((b.left + b.right - bw) * 0.5f), y = std::round(paint::Cy(b) - bh * 0.5f);
        const D2D1_RECT_F box = D2D1::RectF(x, y, x + bw, y + bh);
        const float br = z.control_radius(bh, s);
        p.Fill(box, br, c.card);
        if (restore_hover_ == static_cast<int>(restore_btns_.size())) p.Fill(box, br, c.HoverLayer());
        p.Stroke(box, br, c.line_strong);
        DrawIcon(dc, theme, IconType::Replay, x + pad + icon * 0.5f, paint::Cy(box), icon, p.B(c.text).Get());
        p.Text(restore, TypeRole::Body, D2D1::RectF(x + pad + icon + xs, box.top, box.right, box.bottom), c.text);
        restore_btns_.push_back({box, part});
    }

    DrawMarkers(dc, theme, r);

    // The handles, just outside what they keep.
    const float hw = z.space_sm() * s, grip = z.space_md() * s * 0.5f;
    for (const bool start : {true, false}) {
        const float x = start ? x_in - hw : x_out;
        const D2D1_RECT_F h = D2D1::RectF(x, r.top, x + hw, r.bottom);
        p.Fill(h, rad, c.accent);
        p.Line(x + hw * 0.5f, paint::Cy(h) - grip, x + hw * 0.5f, paint::Cy(h) + grip, c.on_accent, 1.0f);
    }

    // Times, at the closest round step with room between them.
    const float lh = LineHeight(TypeRole::Caption) * s, ty = r.bottom + z.space_sm() * s;
    const float room = p.TextW(FormatClipLength(dur), TypeRole::Caption) + 2.0f * z.space_xxl() * s;
    double step = 1.0;
    for (const double t : {1.0, 2.0, 5.0, 10.0, 15.0, 30.0, 60.0, 120.0, 300.0, 600.0, 1800.0, 3600.0}) {
        step = t;
        if (TimelineX(t) - r.left >= room) break;
    }
    // The last action's result, over the later times while it shows.
    float times_r = main_right_;
    if (!status_.empty() && motion::NowMs() < status_until_) {
        const float w = (std::min)(p.TextW(status_, TypeRole::Caption) + 1.0f, main_right_ - bounds_.left);
        p.Text(status_, TypeRole::Caption, D2D1::RectF(main_right_ - w, ty, main_right_, ty + lh), c.text, {TextAlign::Leading, false, true});
        times_r -= w + z.space_lg() * s;
    }
    for (double t = 0.0; t <= dur; t += step) {
        const std::wstring text = FormatClipLength(t);
        const float w = p.TextW(text, TypeRole::Caption) + 1.0f, x = t > 0.0 ? TimelineX(t) - w * 0.5f : bounds_.left;
        if (x + w > times_r) break;
        p.Text(text, TypeRole::Caption, D2D1::RectF(x, ty, x + w, ty + lh), c.text3);
    }

    // The playhead, edged so it shows on any picture.
    const float px = std::round(TimelineX(player_ ? player_->Position() : 0.0)), over = z.space_xxs() * s, dot = z.space_xs() * s;
    D2D1_COLOR_F edge = c.card;
    edge.a = 0.6f;
    p.Line(px, r.top, px, r.bottom, edge, 4.0f * s);
    p.Line(px, r.top - over, px, r.bottom + dot, c.text, 2.0f * s);
    p.Circle(px, r.bottom + dot, dot, c.text);
}

static D2D1_RECT_F Letterboxed(const D2D1_RECT_F& box, float w, float h) {
    const float bw = box.right - box.left, bh = box.bottom - box.top;
    const float k = (std::min)(bw / w, bh / h), dw = w * k, dh = h * k;
    return D2D1::RectF(box.left + (bw - dw) * 0.5f, box.top + (bh - dh) * 0.5f, box.left + (bw + dw) * 0.5f, box.top + (bh + dh) * 0.5f);
}

D2D1_RECT_F ClipsScreen::PictureRect() const {
    return clip_w_ && clip_h_ ? Letterboxed(video_rect_, static_cast<float>(clip_w_), static_cast<float>(clip_h_)) : D2D1_RECT_F{};
}

D2D1_RECT_F ClipsScreen::CropRect() const {
    const ombra::ClipCrop& c = edit_.crop;
    if (selected_ < 0 || !c.On() || !clip_w_ || !clip_h_ || !PlayerReady()) return {};
    const D2D1_RECT_F pic = PictureRect();
    const float k = (pic.right - pic.left) / clip_w_;
    return D2D1::RectF(std::round(pic.left + c.x * k), std::round(pic.top + c.y * k), std::round(pic.left + (c.x + c.w) * k), std::round(pic.top + (c.y + c.h) * k));
}

// What the crop leaves out is dimmed; on the player also its frame, with a grip wherever it can be
// taken. White on black: over a video, in either theme.
void ClipsScreen::DrawCrop(ID2D1DeviceContext* dc, const Theme& theme) {
    const D2D1_RECT_F r = CropRect(), pic = PictureRect();
    if (r.right <= r.left) return;
    const float s = s_;
    const paint::Paint p{dc, theme, s};
    const D2D1_COLOR_F out = D2D1::ColorF(0, 0, 0, 0.65f), white = D2D1::ColorF(1, 1, 1, 1), dark = D2D1::ColorF(0, 0, 0, 0.5f);
    for (const D2D1_RECT_F& o : {D2D1::RectF(pic.left, pic.top, pic.right, r.top), D2D1::RectF(pic.left, r.bottom, pic.right, pic.bottom),
                                 D2D1::RectF(pic.left, r.top, r.left, r.bottom), D2D1::RectF(r.right, r.top, pic.right, r.bottom)})
        if (o.right > o.left && o.bottom > o.top) p.Fill(o, 0.0f, out);
    if (full_screen_) return;
    // Everything inside the frame's own edge, so it shows where that is the video's edge too.
    const float line = (std::max)(1.0f, std::round(1.5f * s)), thick = std::round(4.0f * s);
    const float arm = std::round((std::min)(22.0f * s, (std::min)(r.right - r.left, r.bottom - r.top) * 0.25f));
    const auto bar = [&](float x0, float y0, float x1, float y1) { p.Fill(D2D1::RectF(x0, y0, x1, y1), 0.0f, white); };
    const auto edge = [&](float in, float w, const D2D1_COLOR_F& c) {
        p.Fill(D2D1::RectF(r.left + in, r.top + in, r.right - in, r.top + in + w), 0.0f, c);
        p.Fill(D2D1::RectF(r.left + in, r.bottom - in - w, r.right - in, r.bottom - in), 0.0f, c);
        p.Fill(D2D1::RectF(r.left + in, r.top + in + w, r.left + in + w, r.bottom - in - w), 0.0f, c);
        p.Fill(D2D1::RectF(r.right - in - w, r.top + in + w, r.right - in, r.bottom - in - w), 0.0f, c);
    };
    if (drag_ == Drag::Crop && crop_drag_.moved) {  // thirds, to place the subject
        D2D1_COLOR_F thin = white;
        thin.a = 0.35f;
        for (int i = 1; i < 3; ++i) {
            const float x = std::round(r.left + (r.right - r.left) * i / 3.0f), y = std::round(r.top + (r.bottom - r.top) * i / 3.0f);
            p.Fill(D2D1::RectF(x, r.top, x + 1.0f, r.bottom), 0.0f, thin);
            p.Fill(D2D1::RectF(r.left, y, r.right, y + 1.0f), 0.0f, thin);
        }
    }
    edge(line, 1.0f, dark);
    edge(0.0f, line, white);
    for (const bool right : {false, true})
        for (const bool bottom : {false, true}) {
            const float x = right ? r.right : r.left, y = bottom ? r.bottom : r.top, sx = right ? -1.0f : 1.0f, sy = bottom ? -1.0f : 1.0f;
            bar((std::min)(x, x + sx * arm), (std::min)(y, y + sy * thick), (std::max)(x, x + sx * arm), (std::max)(y, y + sy * thick));
            bar((std::min)(x, x + sx * thick), (std::min)(y, y + sy * arm), (std::max)(x, x + sx * thick), (std::max)(y, y + sy * arm));
        }
    if (edit_.crop.shape == ombra::CropShape::Free) {
        const float cx = std::round((r.left + r.right) * 0.5f), cy = std::round((r.top + r.bottom) * 0.5f), half = std::round(arm * 0.6f);
        bar(cx - half, r.top, cx + half, r.top + thick);
        bar(cx - half, r.bottom - thick, cx + half, r.bottom);
        bar(r.left, cy - half, r.left + thick, cy + half);
        bar(r.right - thick, cy - half, r.right, cy + half);
    }
}

void ClipsScreen::DrawVideo(Canvas& canvas, const Theme& theme, float radius) {
    ID2D1DeviceContext* const dc = canvas.native();
    const float s = s_;
    const paint::Paint p{dc, theme, s};
    const Sizes& z = theme.size;
    p.Fill(video_rect_, radius, D2D1::ColorF(0, 0, 0, 1));
    const ClipPlayer::State st = player_ ? player_->GetState() : ClipPlayer::State::Failed;
    if (player_ && player_->Frame() && st == ClipPlayer::State::Ready) {
        if (!frame_bitmap_ || frame_bitmap_generation_ != player_->FrameGeneration()) {
            frame_bitmap_.Reset();
            ComPtr<IDXGISurface> surface;
            if (SUCCEEDED(player_->Frame()->QueryInterface(IID_PPV_ARGS(&surface)))) {
                const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
                    D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
                dc->CreateBitmapFromDxgiSurface(surface.Get(), &props, &frame_bitmap_);
            }
            frame_bitmap_generation_ = player_->FrameGeneration();
        }
        if (frame_bitmap_) {
            const D2D1_SIZE_F bs = frame_bitmap_->GetSize();
            dc->DrawBitmap(frame_bitmap_.Get(), Letterboxed(video_rect_, bs.width, bs.height), 1.0f, D2D1_INTERPOLATION_MODE_LINEAR);
        }
    } else {
        // On the black video box in either theme: light text, not a theme colour.
        std::wstring msg;
        if (export_.active && export_.replace && export_.src == clips_[selected_].path) msg = Tr(L"Replacing the original…");
        else if (needs_extension_ == ombra::VideoCodec::HEVC)
            msg = Tr(L"This clip is HEVC. Windows plays it with Microsoft's HEVC Video Extensions.");
        else if (needs_extension_) msg = Tr(L"This clip is AV1. Windows plays it with Microsoft's free AV1 Video Extension.");
        else if (!player_) msg = Tr(L"Preview isn't available on this graphics device.");
        else if (st == ClipPlayer::State::Failed) {
            // clip_player.cpp's two: "Playback stopped with an error", "This clip can't be played (error N, 0x...)".
            const std::wstring& e = player_->Error();
            const std::wstring head = N_(L"This clip can't be played");
            msg = e.rfind(head, 0) == 0 ? Tr(head) + e.substr(head.size()) : Tr(e);
        } else msg = Tr(L"Loading…");
        const float cy = paint::Cy(video_rect_), m = z.space_lg() * s;
        p.Text(msg, TypeRole::Body, D2D1::RectF(video_rect_.left + m, cy - LineHeight(TypeRole::Body) * s, video_rect_.right - m, cy),
               D2D1::ColorF(1, 1, 1, 0.75f), {TextAlign::Center});
        if (needs_extension_) store_btn_.Draw(canvas, theme, s);
    }
    DrawCrop(dc, theme);
}

float ClipsScreen::TimelineX(double seconds) const {
    const double dur = selected_ >= 0 ? clips_[selected_].duration_s : 0.0;
    if (dur <= 0.0) return timeline_rect_.left;
    const double f = std::clamp(seconds / dur, 0.0, 1.0);
    return timeline_rect_.left + static_cast<float>(f) * (timeline_rect_.right - timeline_rect_.left);
}

double ClipsScreen::TimelineTime(float x) const {
    const double dur = selected_ >= 0 ? clips_[selected_].duration_s : 0.0;
    const float w = timeline_rect_.right - timeline_rect_.left;
    if (dur <= 0.0 || w <= 0.0f) return 0.0;
    return std::clamp(static_cast<double>((x - timeline_rect_.left) / w), 0.0, 1.0) * dur;
}

std::vector<ClipsScreen::MarkerGroup> ClipsScreen::GroupMarkers(float min_gap) const {
    std::vector<MarkerGroup> out;
    if (selected_ < 0) return out;
    const auto& ms = clips_[selected_].markers;
    float last_x = 0.0f;
    for (int i = 0; i < static_cast<int>(ms.size()); ++i) {
        const float x = TimelineX(ms[i].at_s);
        // A run of markers each close to the one before is one group, drawn where the run starts.
        if (out.empty() || x - last_x >= min_gap) {
            out.push_back({x, i, {i}});
        } else {
            MarkerGroup& g = out.back();
            g.members.push_back(i);
            if (MarkerRank(ms[i]) > MarkerRank(ms[g.lead])) g.lead = i;
        }
        last_x = x;
    }
    return out;
}

void ClipsScreen::DrawMarkers(ID2D1DeviceContext* dc, const Theme& theme, const D2D1_RECT_F& track) {
    const ClipEntry& clip = clips_[selected_];
    // Rebuilt each draw: the clip's markers can be replaced (a save over it) between draws.
    marker_groups_.clear();
    if (clip.markers.empty()) {
        marker_hover_ = -1;
        return;
    }
    const float s = s_;
    const paint::Paint p{dc, theme, s};
    const Sizes& z = theme.size;
    const auto& c = theme.color;
    const auto color_of = [&, kept = Kept()](const ombra::FileMarker& m) {
        // In no kept part: a save leaves it out.
        if (std::none_of(kept.begin(), kept.end(), [&](const ombra::ClipRange& r) { return m.at_s >= r.start_s - 1e-3 && m.at_s < r.end_s; }))
            return c.text_off;
        if (m.important) return c.accent_text;
        return ombra::IsOmbraMarkerType(m.type) ? c.text3 : c.text;
    };

    // Icons sit in the band between the timeline's top and the track, so the bar keeps its height.
    const float icon = (z.icon() - 2.0f) * s;
    const float cy = (timeline_rect_.top + track.top) * 0.5f - (full_screen_ ? 0.0f : z.space_xxs() * 0.5f * s);
    const float count_w = p.TextW(L"9", TypeRole::Caption);
    const float lh = LineHeight(TypeRole::Caption) * s;
    // The target is the icon (and its count), not the run it stands for: a hover there names
    // every member, a click goes to where it is drawn.
    const float half_h = (std::max)(icon, lh) * 0.5f;
    marker_groups_ = GroupMarkers(icon + count_w + z.space_xs() * s);
    if (marker_hover_ >= static_cast<int>(marker_groups_.size())) marker_hover_ = -1;
    for (size_t gi = 0; gi < marker_groups_.size(); ++gi) {
        MarkerGroup& g = marker_groups_[gi];
        const ombra::FileMarker& m = clip.markers[g.lead];
        const D2D1_COLOR_F col = color_of(m);
        const float size = m.important ? icon + z.space_xxs() * s : icon;  // Steam's "more prominent"
        std::wstring n;
        if (g.members.size() > 1) n = g.members.size() > 9 ? L"9+" : std::to_wstring(g.members.size());
        const float x0 = g.x + icon * 0.5f + 1.0f * s;
        const float right = n.empty() ? g.x + size * 0.5f : x0 + p.TextW(n, TypeRole::Caption) + 1.0f;
        const float pad = z.space_xxs() * s;
        g.icon = D2D1::RectF(g.x - size * 0.5f - pad, cy - half_h - pad, right + pad, cy + half_h + pad);
        if (static_cast<int>(gi) == marker_hover_) p.Fill(g.icon, z.radius_control() * s, c.HoverLayer());
        DrawIcon(dc, theme, MarkerIcon(m), g.x, cy, size, p.B(col).Get());
        if (!n.empty())
            p.Text(n, TypeRole::Caption, D2D1::RectF(x0, cy - lh * 0.5f, x0 + p.TextW(n, TypeRole::Caption) + 1.0f, cy + lh * 0.5f), c.text3);
    }
}

std::wstring ClipsScreen::MarkerTooltip(const MarkerGroup& g) const {
    const auto& ms = clips_[selected_].markers;
    constexpr size_t kMaxLines = 6;  // a crowded spot names the first few, then a count
    std::wstring out;
    for (size_t k = 0; k < g.members.size() && k < kMaxLines; ++k) {
        if (g.members[k] >= static_cast<int>(ms.size())) return {};  // drawn from a list since replaced
        const ombra::FileMarker& m = ms[g.members[k]];
        if (!out.empty()) out += L"\n";
        // A type's title is Ombra's ("Clip saved", "Kill"); a label is the app's own and stays as written.
        out += m.label.empty() ? Tr(ombra::WideFromUtf8(ombra::MarkerTypeTitle(m.type))) : ombra::WideFromUtf8(m.label);
        // Who placed it, except Ombra and the add-ons that come with it, as in MarkerChapterTitle.
        if (!m.app.empty() && !m.bundled && !ombra::IsOmbraMarkerType(m.type)) out += L"  ·  " + ombra::WideFromUtf8(m.app);
        out += L"  " + FormatPrecise(m.at_s);
    }
    if (g.members.size() > kMaxLines) out += L"\n" + ombra::TrNF(g.members.size() - kMaxLines, L"+{0} more", L"+{0} more",
                                                                          {std::to_wstring(g.members.size() - kMaxLines)});
    return out;
}

// ---- input ---------------------------------------------------------------------------------

ClipsScreen::Hit ClipsScreen::HitAt(D2D1_POINT_2F pt) const {
    Hit h;
    if (selected_ < 0) {
        if (!PointIn(grid_rect_, pt)) return h;
        const D2D1_POINT_2F p = D2D1::Point2F(pt.x, pt.y + scroll_y_);
        for (size_t i = 0; i < tile_rects_.size(); ++i) {
            if (PointIn(tile_rects_[i], p)) return {Hit::Tile, static_cast<int>(i)};
        }
        return h;
    }
    const float grab = 10.0f * s_;
    if (full_screen_ && bar_hidden_) return {Hit::Video, 0};
    if (pt.y >= timeline_rect_.top && pt.y <= timeline_rect_.bottom) {
        if (!full_screen_ && pt.y >= strip_rect_.top && pt.y <= strip_rect_.bottom) {
            for (size_t i = 0; i < restore_btns_.size(); ++i)
                if (PointIn(restore_btns_[i].box, pt)) return {Hit::Restore, static_cast<int>(i)};
            // Around the handles as drawn, each outside its end of what is kept.
            const float half = (host_ ? host_->GetTheme() : DefaultTheme()).size.space_sm() * s_ * 0.5f;
            if (std::abs(pt.x - (TimelineX(edit_.in) - half)) <= grab) return {Hit::InHandle, 0};
            if (std::abs(pt.x - (TimelineX(edit_.out) + half)) <= grab) return {Hit::OutHandle, 0};
        }
        for (size_t i = 0; i < marker_groups_.size(); ++i)
            if (PointIn(marker_groups_[i].icon, pt)) return {Hit::Marker, static_cast<int>(i)};
        if (pt.x >= timeline_rect_.left - grab && pt.x <= timeline_rect_.right + grab) return {Hit::Timeline, 0};
    }
    if (full_screen_ && PointIn(bar_rect_, pt)) return h;
    const D2D1_RECT_F crop = CropRect();
    if (crop.right > crop.left && !full_screen_) {
        const bool l = std::abs(pt.x - crop.left) <= grab, r = std::abs(pt.x - crop.right) <= grab;
        const bool t = std::abs(pt.y - crop.top) <= grab, b = std::abs(pt.y - crop.bottom) <= grab;
        const bool in_x = pt.x >= crop.left - grab && pt.x <= crop.right + grab, in_y = pt.y >= crop.top - grab && pt.y <= crop.bottom + grab;
        const int ex = l && in_y ? -1 : r && in_y ? 1 : 0, ey = t && in_x ? -1 : b && in_x ? 1 : 0;
        if ((ex && ey) || ((ex || ey) && edit_.crop.shape == ombra::CropShape::Free)) return {Hit::Crop, 0, ex, ey};
    }
    // The rim around the button is the button's, not a press on the video.
    if (!full_screen_ && full_btn_.visible && PointIn(full_box_, pt)) return h;
    if (!full_screen_ && PointIn(crop, pt)) return {Hit::Crop, 0};
    if (PointIn(video_rect_, pt)) return {Hit::Video, 0};
    return h;
}

bool ClipsScreen::OnMouseMove(D2D1_POINT_2F pt) {
    // Windows also sends moves without one (a window appearing, a repaint): they don't bring the bar back.
    const bool moved = !pointer_ || pointer_->x != pt.x || pointer_->y != pt.y;
    pointer_ = pt;
    bool rep = moved && WakeBar();
    for (Control* b : Buttons()) rep |= b->OnMouseMove(pt);
    for (Control* b : SidebarControls()) rep |= b->OnMouseMove(b->pressed || PointIn(addon_view_, pt) ? pt : D2D1::Point2F(-1e6f, -1e6f));
    if (selected_ >= 0 && addon_bar_.Drag(pt, addon_scroll_)) return true;
    if (selected_ < 0 && bar_.Drag(pt, scroll_y_)) {
        hover_tile_ = -1;
        return true;
    }
    if (selected_ >= 0 && drag_ == Drag::Crop) {
        const D2D1_RECT_F pic = PictureRect();
        const float dx = pt.x - crop_drag_.at.x, dy = pt.y - crop_drag_.at.y;
        if (!crop_drag_.moved && std::hypot(dx, dy) < 4.0f * s_) return rep;
        crop_drag_.moved = true;
        const double k = pic.right > pic.left ? clip_w_ / static_cast<double>(pic.right - pic.left) : 0.0;
        edit_.crop = ombra::DragCrop(crop_drag_.from, crop_drag_.ex, crop_drag_.ey, dx * k, dy * k, clip_w_, clip_h_);
        return true;
    }
    if (selected_ >= 0 && drag_ != Drag::None) {
        const float at_x = drag_ == Drag::Scrub ? pt.x : pt.x - drag_off_;
        const double t = TimelineTime(at_x);
        const double dur = clips_[selected_].duration_s;
        // An end can't pass the last kept part at its side: half a second of it stays, or all of a shorter one.
        const auto limit = [&](bool start) {
            ombra::ClipEdit e = edit_;
            (start ? e.in : e.out) = start ? 0.0 : dur;
            const std::vector<ombra::ClipRange> k = e.Kept(dur, kMinPartS);
            if (k.empty()) return start ? edit_.in : edit_.out;
            const ombra::ClipRange r = start ? k.back() : k.front();
            const double stays = (std::min)(0.5, r.end_s - r.start_s);
            return start ? r.end_s - stays : r.start_s + stays;
        };
        if (drag_ == Drag::Scrub) {
            SeekTo(t);
        } else if (drag_ == Drag::In) {
            // Any frame; a keyframe within a few pixels pulls the handle onto it, since a start
            // there saves as a stream copy instead of re-encoding.
            double k = fps_ > 0.0 ? std::floor(t * fps_ + 0.5) / fps_ : t;
            const double key = SnapToKeyframe(t);
            if (std::abs(TimelineX(key) - at_x) <= 6.0f * s_) k = key;
            k = std::clamp(k, 0.0, (std::max)(0.0, limit(true)));
            if (k != edit_.in) { edit_.in = k; SeekTo(k); }
        } else if (drag_ == Drag::Out) {
            edit_.out = std::clamp(t, (std::min)(limit(false), dur), dur);
            SeekTo(edit_.out);
        }
        ApplyEdit();
        return true;
    }
    const Hit h = HitAt(pt);
    const int tile = h.kind == Hit::Tile ? h.index : -1;
    rep |= tile != hover_tile_;
    hover_tile_ = tile;
    const int marker = h.kind == Hit::Marker ? h.index : -1;
    rep |= marker != marker_hover_;
    marker_hover_ = marker;
    const int restore = h.kind == Hit::Restore ? h.index : -1;
    rep |= restore != restore_hover_;
    restore_hover_ = restore;
    return rep;
}

CursorKind ClipsScreen::CursorAt(D2D1_POINT_2F pt) const {
    if (PointerHidden()) return CursorKind::Hidden;
    if (drag_ == Drag::In || drag_ == Drag::Out) return CursorKind::Move;
    const auto crop_cursor = [&](int ex, int ey) {
        return ex && ey ? (ex == ey ? CursorKind::SizeNwse : CursorKind::SizeNesw) : ex ? CursorKind::SizeWe : ey ? CursorKind::SizeNs : CursorKind::Move;
    };
    if (drag_ == Drag::Crop) return crop_cursor(crop_drag_.ex, crop_drag_.ey);
    for (Control* b : const_cast<ClipsScreen*>(this)->Buttons()) {
        if (b->visible && b->CursorAt(pt) != CursorKind::Arrow) return b->CursorAt(pt);
    }
    if (selected_ >= 0 && PointIn(addon_view_, pt)) {
        for (Control* b : const_cast<ClipsScreen*>(this)->SidebarControls())
            if (b->visible && b->CursorAt(pt) != CursorKind::Arrow) return b->CursorAt(pt);
        return CursorKind::Arrow;
    }
    const Hit h = HitAt(pt);
    switch (h.kind) {
        case Hit::Video: return full_screen_ ? CursorKind::Arrow : CursorKind::Hand;  // a hand over the whole screen is in the way
        case Hit::Tile: case Hit::Timeline: case Hit::Marker: case Hit::Restore:
            return CursorKind::Hand;
        case Hit::InHandle: case Hit::OutHandle: return CursorKind::Move;
        case Hit::Crop: return crop_cursor(h.ex, h.ey);
        default: return CursorKind::Arrow;
    }
}

void ClipsScreen::PressVideo(D2D1_POINT_2F pt) {
    // The first press acts at once; a second one undoes it, so a double-click only changes the size.
    const double now = motion::NowMs();
    const bool twice = now - video_press_ms_ <= GetDoubleClickTime() &&
                       std::abs(pt.x - video_press_at_.x) <= GetSystemMetrics(SM_CXDOUBLECLK) * 0.5f &&
                       std::abs(pt.y - video_press_at_.y) <= GetSystemMetrics(SM_CYDOUBLECLK) * 0.5f;
    video_press_ms_ = twice ? -1e9 : now;  // a third press starts over
    video_press_at_ = pt;
    TogglePlay();
    if (twice) SetFullScreen(!full_screen_);
}

bool ClipsScreen::OnMouseDown(D2D1_POINT_2F pt) {
    if (selected_ < 0) {
        for (Control* b : Buttons()) {
            if (b->OnMouseDown(pt)) return true;
        }
        if (bar_.Press(pt, scroll_y_)) return true;
        const Hit h = HitAt(pt);
        if (h.kind == Hit::Tile) {
            const std::vector<int> vis = Visible();
            if (h.index >= static_cast<int>(vis.size())) return true;
            OpenClip(vis[h.index]);
            return true;
        }
        return false;
    }
    pressed_ = true;
    for (Control* b : Buttons()) {
        if (PointerHidden()) break;  // none is drawn
        if (b->OnMouseDown(pt)) return true;
    }
    if (addon_bar_.Press(pt, addon_scroll_)) {  // first: it lies in the sidebar's margin
        if (host_) host_->RequestRepaint();
        return true;
    }
    if (PointIn(addon_view_, pt)) {
        for (Control* b : SidebarControls())
            if (b->OnMouseDown(pt)) return true;
        return false;
    }
    if (!PlayerReady()) return false;
    const Hit h = HitAt(pt);
    if (!player_ && (h.kind == Hit::Timeline || h.kind == Hit::Marker)) return false;
    switch (h.kind) {
        case Hit::InHandle: drag_ = Drag::In; drag_off_ = pt.x - TimelineX(edit_.in); break;
        case Hit::OutHandle: drag_ = Drag::Out; drag_off_ = pt.x - TimelineX(edit_.out); break;
        case Hit::Timeline:
            drag_ = Drag::Scrub;
            resume_after_scrub_ = player_->Playing();
            player_->Pause();
            SeekTo(TimelineTime(pt.x));
            break;
        case Hit::Restore: SetPartRemoved(restore_btns_[h.index].part, false); break;
        // A seek, no scrub: a pixel of jitter would move the playhead off the marker.
        case Hit::Marker: SeekToMarker(marker_groups_[h.index].members.front()); break;
        case Hit::Video: PressVideo(pt); return true;
        case Hit::Crop: drag_ = Drag::Crop; crop_drag_ = {edit_.crop, pt, h.ex, h.ey}; break;
        default: return false;
    }
    if (player_ && (drag_ == Drag::In || drag_ == Drag::Out)) player_->Pause();
    if (host_) host_->RequestRepaint();
    return true;
}

bool ClipsScreen::PointerLeft() {
    if (pressed_ || drag_ != Drag::None) return false;  // the release says where it went
    pointer_.reset();
    bool rep = restore_hover_ >= 0;
    restore_hover_ = -1;
    for (Control* b : Buttons()) rep |= b->OnMouseMove(D2D1::Point2F(-1e6f, -1e6f));
    for (Control* b : SidebarControls()) rep |= b->OnMouseMove(D2D1::Point2F(-1e6f, -1e6f));
    return rep;
}

bool ClipsScreen::OnMouseUp(D2D1_POINT_2F pt) {
    pressed_ = false;
    WakeBar();
    bool released = false;
    for (Control* b : Buttons()) released |= b->OnMouseUp(pt);
    for (Control* b : SidebarControls()) released |= b->OnMouseUp(pt);
    if (released && selected_ >= 0 && drag_ == Drag::None && edit_ != committed_) KeepEdit();  // a level's slider
    released |= bar_.Release();
    released |= addon_bar_.Release();
    if (drag_ == Drag::None) {
        if (released && host_) host_->RequestRepaint();
        return released;
    }
    if (drag_ == Drag::Scrub && resume_after_scrub_ && player_) player_->Play();
    if (drag_ == Drag::In || drag_ == Drag::Out) {
        if (JoinRefused(edit_)) {  // the end goes back
            edit_ = committed_;
            ApplyEdit();
        }
        if (const std::vector<ombra::ClipRange> kept = Kept(); player_ && !kept.empty()) SeekTo(kept.front().start_s);
        KeepEdit();
    }
    const bool crop = drag_ == Drag::Crop;
    drag_ = Drag::None;
    if (crop && crop_drag_.moved) KeepEdit();
    else if (crop && !crop_drag_.ex && !crop_drag_.ey) PressVideo(pt);
    if (host_) host_->RequestRepaint();
    return true;
}

bool ClipsScreen::OnKeyDown(UINT vk, bool ctrl, bool shift, bool held) {
    if (selected_ < 0) {
        if (vk == VK_ESCAPE) {
            if (host_) host_->CloseOverlay();
            return true;
        }
        return false;
    }
    if (ctrl && shift && vk == 'Z') {
        RunAction(ClipAction::Redo);
        return true;
    }
    for (const ClipShortcut& k : kClipShortcuts) {
        if (k.vk == vk && (k.ctrl == ctrl || vk == VK_ESCAPE)) {
            // One press, one clip: each opens a file.
            if (held && (k.action == ClipAction::Split || k.action == ClipAction::DeletePart || k.action == ClipAction::FullScreen ||
                         k.action == ClipAction::PrevClip || k.action == ClipAction::NextClip))
                return true;
            // Not under a held control: the switch would move it away mid-drag.
            if (pressed_ && (k.action == ClipAction::FullScreen || k.action == ClipAction::PrevClip || k.action == ClipAction::NextClip || (k.action == ClipAction::Close && full_screen_))) return true;
            WakeBar();
            RunAction(k.action);
            return true;
        }
    }
    return false;
}

void ClipsScreen::OnMouseWheel(float delta) {
    if (selected_ >= 0) {
        if (!pointer_ || !PointIn(addon_view_, *pointer_)) return;
        addon_scroll_ -= delta * 120.0f * s_;  // Layout keeps it in range
        if (host_) host_->RequestRepaint();
        return;
    }
    scroll_y_ -= delta * 120.0f * s_;  // `delta` is in notches: about half a tile row each
    const float view_h = grid_rect_.bottom - grid_rect_.top;
    scroll_y_ = std::clamp(scroll_y_, 0.0f, (std::max)(0.0f, content_h_ - view_h));
    if (host_) host_->RequestRepaint();
}

bool ClipsScreen::OnFrameTimer() {
    if (selected_ < 0) return false;
    const bool bar = RestBar();
    if (!player_) return bar;
    const UINT w = static_cast<UINT>(video_rect_.right - video_rect_.left);
    const UINT h = static_cast<UINT>(video_rect_.bottom - video_rect_.top);
    // Tick runs once per display refresh; repaint only for a new video frame (the time readout and
    // playhead move with it), not every refresh: 120 renders/s for a 30 fps clip on a 120 Hz panel.
    bool changed = player_->Tick(w, h) || bar;
    changed |= !full_screen_ && thumbs_.News();
    // It stopped (an error, a save replacing the file): the panel says so and has what to do next.
    if (full_screen_ && (player_->GetState() == ClipPlayer::State::Failed || player_->GetState() == ClipPlayer::State::Empty)) {
        SetFullScreen(false);
        changed = true;
    }
    if (player_->GetState() == ClipPlayer::State::Ready) {
        ClipEntry& c = clips_[selected_];
        // A clip whose details hadn't loaded yet when it was opened: take the engine's duration.
        if (c.duration_s <= 0.0 && player_->Duration() > 0.0) {
            c.duration_s = player_->Duration();
            edit_.out = committed_.out = c.duration_s;
            changed = true;
        }
    }
    if (!status_.empty() && motion::NowMs() >= status_until_) {
        status_.clear();
        changed = true;
    }
    return changed;
}

}  // namespace ombra_ui
