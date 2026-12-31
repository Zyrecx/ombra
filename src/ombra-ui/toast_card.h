// What a toast says and where it stands, without its window (toast_window.h).
#pragma once

#include "ombra-ui/pixel_rect.h"
#include "ombra-ui/ui/containers.h"
#include "ombra/json.h"
#include "ombra/notice_log.h"
#include "ombra/save_toast.h"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace ombra_ui {

// An event's words and look.
struct ToastInfo {
    IconType         icon = IconType::None;
    ombra::ToastText text;
    ToastCard::Tone  tone  = ToastCard::Tone::Neutral;
    bool             brand = false;  // the brand mark instead of the icon: a save, pending and done
};

// The headline says what happened; the detail line why, or what follows. False for an unrecognized event.
bool LookupToastInfo(const std::wstring& event, ToastInfo* out);
// The event's words once what happened is filled in (a recording's length, where a file went, an
// add-on's own sentence as `note`): the popup and the Notifications panel word an event alike.
void ApplyEventParams(const std::wstring& event, const ombra::NoticeParams& params, ToastInfo* info, std::wstring* note);
// A file that went to a last-resort folder: the card says where, as a warning whatever its event.
void ShowLastResort(ToastInfo* info, const std::wstring& event, const ombra::LastResort& last_resort);

// `event`'s card as the popup draws it with `params` filled in: headline, detail, app, note, icon,
// tone; no geometry and no ui.* options. False for an unrecognized event. Settings' sample toast
// is a "save_ok"; the Notifications panel words its Earlier entries (notice_log.h) with it.
bool ToastCardFor(const std::wstring& event, const ombra::NoticeParams& params, ToastCard* out);
// A saved clip's, for showing where notifications go and how they look: styled by the `ui.toast_*`
// keys, and as long as `buffer.seconds`. `value`: a config key's value; null: its default.
ToastCard SampleToastCard(const std::function<const ombra::JsonValue*(const char* key)>& value);

// Every event the popup knows, for the test that each sits on a Settings row (ombra/toast_events.h).
std::vector<std::wstring> ToastEventNames();

// Where a toast's window goes, in physical pixels, and the card inside it. The window covers all the
// card ever draws at rest: a floating one's gap to the edge it slides from, an attached one's fillets.
struct ToastPlacement {
    int x = 0, y = 0, w = 0, h = 0;
    Rect card{};
};
// `area`: the part of the monitor the toast docks to. `radius`: ToastCard::EdgeRadius at scale `s`.
ToastPlacement PlaceToast(ToastSpot spot, bool attached, const PixelRect& area, int card_w, int card_h, float radius, float s);
// The same, clear of `panels` (on the desktop): a floating one goes past those in its way, away from
// its edge; an attached one has no place but the edge. Null: no room.
std::optional<ToastPlacement> PlaceToastPast(const std::vector<PixelRect>& panels, ToastSpot spot, bool attached, const PixelRect& area,
                                             int card_w, int card_h, float radius, float s);
// Is a panel at `panel` in the way of a toast whose window is `toast`, both on the desktop?
bool PanelInWay(const PixelRect& toast, const PixelRect& panel, float s);
struct ToastStand {
    ToastPlacement at;
    bool           attached = false;  // as it ends up, not as set
};
// Where one stands among `panels`: past them; an attached one whose edge has a panel floats; with no
// room, over them, as set. Attached docks to `edge_area`, floating to `work_area`. `card`: its size.
ToastStand StandToast(const std::vector<PixelRect>& panels, ToastSpot spot, bool attached, const PixelRect& edge_area,
                      const PixelRect& work_area, const std::function<PixelSize(bool attached)>& card, float radius, float s);

}  // namespace ombra_ui
