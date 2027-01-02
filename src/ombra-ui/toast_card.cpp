#include "ombra-ui/toast_card.h"

#include "ombra-ui/panel_stack.h"
#include "ombra/brand.h"
#include "ombra/displays_down.h"
#include "ombra/i18n.h"

#include <algorithm>
#include <cmath>
#include <iterator>

namespace ombra_ui {

namespace {

// DIPs, scaled by the toast monitor's own DPI. The card's own size is ToastCard::Width/Height.
constexpr float kMarginDip  = 24.0f;  // gap from the work-area's edge on the axis the card does NOT slide along
constexpr float kEdgeGapDip = 4.0f;   // gap from the work-area's edge on the slide axis -- deliberately tiny
                                      // (not kMarginDip): the card should
                                      // read as docked/sticking to the screen edge, not floating inset from it.
                                      // The gap is inside the window, which sits flush with the edge, so the
                                      // slide clips at the screen edge rather than 4 dip short of it.

// An event the engine names (engine.cpp's SpawnToast argv).
struct ToastEntry {
    const wchar_t*  event;
    IconType        icon;
    const wchar_t*  title;
    const wchar_t*  detail;
    ToastCard::Tone tone;
    bool            brand;
};
// Every event, each on one Settings row (ombra/toast_events.h kToastEventRows; a ui test checks both).
const ToastEntry* ToastEntries(size_t* count) {
    using I = IconType;
    using T = ToastCard::Tone;
    static const ToastEntry kEntries[] = {
        {L"save", I::None, N_(L"Saving clip…"), L"", T::Neutral, true},
        // A clip that starts being held; names its title (save_toast.h HeldClipText).
        {L"clip_held", I::None, N_(L"Clip saves by itself"), N_(L"No need to press anything"), T::Neutral, true},
        // Gains its length and game once the engine says (save_toast.h SavedToastText).
        {L"save_ok", I::None, N_(L"Clip saved"), L"", T::Success, true},
        // Clips a crash left fragmented, made plain at engine start (open_recording.h).
        {L"clip_recovered", I::None, N_(L"Clip recovered"), L"", T::Success, true},
        {L"save_failed", I::Alert, N_(L"Clip not saved"), N_(L"See the log"), T::Danger, false},
        // Some of its files were written; the title gains how many (save_toast.h PartlySavedText).
        {L"save_partly", I::Alert, N_(L"Clip not saved"), N_(L"See the log"), T::Warning, false},
        {L"save_nothing_new", I::Alert, N_(L"Nothing new to save"), N_(L"Already in the last clip"), T::Warning, false},
        // The output folder couldn't take the clip (a removed drive, a full disk); save.cpp's fallback.
        {L"save_elsewhere", I::Alert, N_(L"Clip saved to Videos\\" OMBRA_PRODUCT_NAME), N_(L"Output folder unavailable"),
         T::Warning, false},
        // A frame-exact trim that ended after the overlay closed (engine.cpp RunExport): nobody saw it.
        {L"trim_saved", I::None, N_(L"Trim saved"), L"", T::Success, true},
        {L"trim_replaced", I::None, N_(L"Trim saved"), N_(L"Replaced the original"), T::Success, true},
        {L"trim_kept", I::Alert, N_(L"Trim saved"), N_(L"Original kept"), T::Warning, false},
        {L"trim_failed", I::Alert, N_(L"Trim not saved"), N_(L"See the log"), T::Danger, false},
        // An add-on's clip action ended; the add-on's name leads the detail (SpawnAppToast).
        {L"addon_saved", I::Film, N_(L"New clip saved"), L"", T::Success, false},
        {L"addon_done", I::Check, N_(L"Add-on finished"), L"", T::Success, false},
        {L"addon_failed", I::Alert, N_(L"Add-on failed"), N_(L"See the log"), T::Danger, false},
        // A screenshot saved, failed, or written to the fallback folder (ScreenshotWorkerLoop).
        {L"shot_saved", I::Camera, N_(L"Screenshot saved"), L"", T::Success, false},
        {L"shot_failed", I::Alert, N_(L"Screenshot not saved"), N_(L"See the log"), T::Danger, false},
        {L"shot_elsewhere", I::Alert, N_(L"Screenshot saved to Videos\\" OMBRA_PRODUCT_NAME), N_(L"Output folder unavailable"),
         T::Warning, false},
        // The buffer's file became unusable (Ring::TakeStorageLost).
        {L"buffer_storage_lost", I::Alert, N_(L"Buffering to RAM"), N_(L"Buffer drive unavailable"), T::Warning, false},
        {L"buffer_on", I::Replay, N_(L"Buffer on"), L"", T::Success, false},
        {L"buffer_off", I::Replay, N_(L"Buffer off"), L"", T::Muted, false},
        // A game opened in Only in games; gains its name and the save hotkey (save_toast.h GameReadyText).
        {L"buffer_ready", I::Replay, N_(L"Ready to clip"), L"", T::Success, false},
        // A recording's start and end (recording.h RecordEndToast). Saved gains its length (save_toast.h).
        {L"record_started", I::Record, N_(L"Recording started"), L"", T::Success, false},
        // Started while the picture is gone (RecordFeedback::waiting); "Recording started" follows it.
        {L"record_waiting", I::Record, N_(L"Not recording yet"), N_(L"Starts when the picture is back"), T::Warning, false},
        {L"record_saved", I::Record, N_(L"Recording saved"), L"", T::Success, false},
        {L"record_nothing", I::Alert, N_(L"Nothing to record"), L"", T::Warning, false},
        {L"record_disk_low", I::Alert, N_(L"Recording saved"), N_(L"Disk nearly full"), T::Warning, false},
        {L"record_write_failed", I::Alert, N_(L"Recording cut short"), N_(L"See the log"), T::Danger, false},
        // An engine restart ended it (recording.h RestartCut).
        {L"record_ended_driver", I::Alert, N_(L"Recording saved"), N_(L"Ended early: AMD driver changed"), T::Warning, false},
        {L"record_ended_gpu", I::Alert, N_(L"Recording saved"), N_(L"Ended early: GPU stopped responding"), T::Warning, false},
        {L"record_ended_displays", I::Record, N_(L"Recording saved"), N_(L"Ended early: displays changed"), T::Warning, false},
        // Recordings a crash left fragmented, made plain at engine start (open_recording.h).
        {L"record_recovered", I::Record, N_(L"Recording recovered"), L"", T::Success, false},
        {L"record_failed", I::Alert, N_(L"Recording not saved"), N_(L"See the log"), T::Danger, false},
        // The bookmark hotkey (save.h PlaceBookmark).
        {L"bookmark_added", I::Check, N_(L"Bookmark added"), N_(L"Shows as a chapter when you save"), T::Success, false},
        // kNoFootage: Instant Replay off, in standby, or not holding this moment yet.
        {L"bookmark_nothing", I::Alert, N_(L"Nothing to mark"), N_(L"Nothing is being recorded"), T::Warning, false},
        {L"bookmark_full", I::Alert, N_(L"Bookmark not added"), N_(L"Too many markers in the buffer"), T::Warning, false},
        // The engine fell back to x264 because no GPU encoder would open (supervisor.h).
        {L"cpu_encoder", I::Alert, N_(L"Recording on the CPU"), N_(L"The GPU encoder failed"), T::Warning, false},
        {L"cpu_encoder_old_driver", I::Alert, N_(L"Recording on the CPU"), N_(L"NVIDIA driver too old"), T::Warning, false},
        {L"cpu_encoder_no_encoder", I::Alert, N_(L"Recording on the CPU"), N_(L"This GPU has no video encoder"), T::Warning, false},
        // The engine restarted to free encoders a hung GPU left behind (supervisor.h): the buffer is gone.
        {L"engine_restart_gpu_hang", I::Alert, N_(L"Buffer restarted"), N_(L"The GPU stopped responding"), T::Warning, false},
        // Recording is down and keeps failing to start again (ombra/conditions.h OutageNotices).
        {L"recording_down_gpu", I::Alert, N_(L"Not recording"), N_(L"The GPU stopped responding"), T::Danger, false},
        {L"recording_down", I::Alert, N_(L"Not recording"), N_(L"Capture keeps failing"), T::Danger, false},
        // Only some of the displays; the title gains which (displays_down.h).
        {L"recording_down_some_gpu", I::Alert, N_(L"Some displays aren't recording"), N_(L"The GPU stopped responding"),
         T::Warning, false},
        {L"recording_down_some", I::Alert, N_(L"Some displays aren't recording"), N_(L"Capture keeps failing"),
         T::Warning, false},
        // A save that found nothing because of it; gains for how long (save_toast.h SaveRecordingDownText).
        {L"save_recording_down", I::Alert, N_(L"Nothing to save"), L"", T::Danger, false},
    };
    *count = std::size(kEntries);
    return kEntries;
}

}  // namespace

bool LookupToastInfo(const std::wstring& event, ToastInfo* out) {
    size_t n = 0;
    const ToastEntry* entries = ToastEntries(&n);
    for (size_t i = 0; i < n; ++i) {
        const ToastEntry& e = entries[i];
        if (event != e.event) continue;
        *out = {e.icon, {ombra::Tr(e.title), ombra::Tr(e.detail), {}}, e.tone, e.brand};
        return true;
    }
    return false;
}

void ShowLastResort(ToastInfo* info, const std::wstring& event, const ombra::LastResort& last_resort) {
    if (!ombra::LastResortText(event, last_resort, &info->text)) return;
    info->icon  = IconType::Alert;
    info->tone  = ToastCard::Tone::Warning;
    info->brand = false;
}

void ApplyEventParams(const std::wstring& event, const ombra::NoticeParams& params, ToastInfo* info,
                      std::wstring* note) {
    if (event == L"buffer_ready") info->text = ombra::GameReadyText(params.game, params.hotkey);
    if (event == L"clip_held") info->text = ombra::HeldClipText(params.title);
    if (event == L"clip_recovered") info->text = ombra::ClipRecoveredText(params.title, params.seconds, params.count);
    if (event == L"record_saved") info->text = ombra::RecordingSavedText(params.seconds);
    if (event == L"record_recovered") info->text = ombra::RecordingRecoveredText(params.seconds, params.count);
    if (event == L"save_recording_down") info->text = ombra::SaveRecordingDownText(params.seconds);
    if (event == L"save_partly" && params.partly.Any()) info->text = ombra::PartlySavedText(params.partly);
    if (event.starts_with(L"recording_down_some") && params.displays_down.Partial())
        info->text.title = ombra::DisplaysNotRecordingText(params.displays_down);
    ShowLastResort(info, event, params.last_resort);
    // The add-on's own sentence, under its name (the card's app), never in place of it.
    if (event == L"addon_failed" && !params.reason.empty()) {
        info->text.detail.clear();
        *note = params.reason;
    }
}

std::vector<std::wstring> ToastEventNames() {
    size_t n = 0;
    const ToastEntry* entries = ToastEntries(&n);
    std::vector<std::wstring> names;
    for (size_t i = 0; i < n; ++i) names.emplace_back(entries[i].event);
    return names;
}

bool ToastCardFor(const std::wstring& event, const ombra::NoticeParams& params, ToastCard* out) {
    ToastInfo info{};
    if (!LookupToastInfo(event, &info)) return false;
    out->note.clear();  // every field the card words is set, so a reused card keeps nothing stale
    ApplyEventParams(event, params, &info, &out->note);
    out->app = params.app;
    out->title = info.text.title;
    out->detail = info.text.detail;
    out->stat = info.text.stat;
    out->icon = info.icon;
    out->tone = info.tone;
    out->brand = info.brand;
    out->picture = {};
    return true;
}

ToastCard SampleToastCard(const std::function<const ombra::JsonValue*(const char* key)>& value) {
    using Type = ombra::JsonValue::Type;
    const auto text = [&](const char* key, const char* fallback) {
        const auto* v = value(key);
        return v && v->type == Type::String ? v->str : std::string(fallback);
    };
    const auto on = [&](const char* key) {
        const auto* v = value(key);
        return v && v->type == Type::Bool ? v->b : true;
    };
    ToastCard card;
    ToastCardFor(L"save_ok", {}, &card);
    ombra::SaveToastInfo saved;
    saved.clips = 1;
    if (const auto* v = value("buffer.seconds"); v && v->type == Type::Number) saved.seconds = static_cast<float>(v->num);
    const ombra::ToastText words = ombra::SavedToastText(saved);
    card.title     = words.title;
    card.detail    = words.detail;
    card.stat      = words.stat;
    card.compact   = text("ui.toast_style", "card") == "compact";
    card.attached  = text("ui.toast_attach", "attached") == "attached";
    card.details   = on("ui.toast_details");
    card.time_bar  = on("ui.toast_time_bar");
    card.bar_fill  = 0.6f;  // a still from mid-hold, as --toasttest draws it
    return card;
}

ToastPlacement PlaceToast(ToastSpot spot, bool attached, const PixelRect& area, int card_w, int card_h, float radius, float s) {
    const bool centre = ToastSpotCenter(spot), right = ToastSpotRight(spot), top = ToastSpotTop(spot);
    const int fillet = attached ? static_cast<int>(std::ceil(radius)) : 0;
    // The window reaches the edge its card slides from, so the card isn't cut short of it: a centre
    // one's covers the margin a corner's leaves outside.
    const int gap = attached ? 0 : static_cast<int>((centre ? kMarginDip : kEdgeGapDip) * s);
    const int margin = attached || centre ? 0 : static_cast<int>(kMarginDip * s);
    ToastPlacement p;
    int left = 0, up = 0;  // the card in the window
    if (centre) {
        p.w = card_w + 2 * fillet;
        p.h = card_h + gap;
        p.x = area.left + (area.right - area.left - p.w) / 2;
        left = fillet;
        up = top ? gap : 0;
    } else {
        p.w = card_w + gap + fillet;
        p.h = card_h + fillet;
        p.x = right ? area.right - p.w : area.left;
        left = right ? fillet : gap;
        up = top ? 0 : fillet;
    }
    p.y = top ? area.top + margin : area.bottom - p.h - margin;
    p.card = Rect{static_cast<float>(left), static_cast<float>(up), static_cast<float>(left + card_w),
                  static_cast<float>(up + card_h)};
    return p;
}

bool PanelInWay(const PixelRect& toast, const PixelRect& panel, float s) {
    const int gap = static_cast<int>(std::lround(kPanelGapDip * s));
    return toast.left < panel.right + gap && panel.left < toast.right + gap && toast.top < panel.bottom + gap &&
           panel.top < toast.bottom + gap;
}

std::optional<ToastPlacement> PlaceToastPast(const std::vector<PixelRect>& panels, ToastSpot spot, bool attached, const PixelRect& area,
                                             int card_w, int card_h, float radius, float s) {
    ToastPlacement p   = PlaceToast(spot, attached, area, card_w, card_h, radius, s);
    const bool     top = ToastSpotTop(spot);
    const int      gap = static_cast<int>(std::lround(kPanelGapDip * s));
    // What is seen: an attached one's window, for its fillets; a floating one's card, without the
    // empty gap its window has.
    const auto seen = [&]() -> PixelRect {
        if (attached) return {p.x, p.y, p.x + p.w, p.y + p.h};
        return Moved(Rounded(p.card), p.x, p.y);
    };
    // Each step clears one panel for good, since it only ever moves away from the edge.
    for (size_t i = 0; i <= panels.size(); ++i) {
        const PixelRect c   = seen();
        const auto      hit = std::find_if(panels.begin(), panels.end(), [&](const PixelRect& o) { return PanelInWay(c, o, s); });
        if (hit == panels.end()) {
            const int  margin = static_cast<int>(kMarginDip * s);  // to the other edge, once moved
            const bool moved  = i > 0;
            if (moved && (c.top < area.top + margin || c.bottom > area.bottom - margin)) return std::nullopt;
            // A centre one slides up or down: its window ends at the panel, so it never crosses it.
            const int spare = ToastSpotCenter(spot) ? p.h - card_h - gap : 0;
            if (moved && spare > 0) {
                p.h -= spare;
                if (top) {
                    p.y += spare;
                    p.card.top -= static_cast<float>(spare);
                    p.card.bottom -= static_cast<float>(spare);
                }
            }
            return p;
        }
        if (attached) return std::nullopt;
        p.y += top ? hit->bottom + gap - c.top : hit->top - gap - c.bottom;
    }
    return std::nullopt;
}

ToastStand StandToast(const std::vector<PixelRect>& panels, ToastSpot spot, bool attached, const PixelRect& edge_area,
                      const PixelRect& work_area, const std::function<PixelSize(bool attached)>& card, float radius, float s) {
    const auto place = [&](bool at_edge, const std::vector<PixelRect>& past) {
        const PixelSize size = card(at_edge);
        return PlaceToastPast(past, spot, at_edge, at_edge ? edge_area : work_area, size.cx, size.cy, radius, s);
    };
    if (const auto clear = place(attached, panels)) return {*clear, attached};
    if (attached)
        if (const auto clear = place(false, panels)) return {*clear, false};
    return {place(attached, {}).value_or(ToastPlacement{}), attached};
}

}  // namespace ombra_ui
