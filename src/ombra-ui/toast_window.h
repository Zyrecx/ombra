// Short-lived toast popup — spawned by ombra.exe as a brand-new `ombra-ui.exe --toast <event>`
// process per save/buffer-toggle event. Deliberately
// NOT OverlayHost: OverlayHost::RenderFrame is tightly coupled to the Home/Settings screens and the
// full-monitor scrim, neither of which a one-card popup needs. This is a standalone class with its
// own (duplicated, see the .cpp's header comment) D3D11/D2D/DComp init sequence instead.
//
// No pipe connection to the engine: the engine already knows what happened (it's the one spawning
// this), so everything needed crosses via argv (the event name) and a direct, local
// ombra::LoadConfig() disk read (for ui.accent) — never PipeClient/EnsureEngineRunningAndConnect.
#pragma once

#include "ombra-ui/toast_card.h"

#include <windows.h>

#include <string>
#include <vector>

namespace ombra_ui {

// Real entry point: creates a small, click-through, non-activating popup window near the corner of
// the foreground app's monitor, slides/fades it in, holds, slides/fades it out (at once without ui.toast_animate), and returns once the window is
// gone. `event` is one of ToastEventNames(); an unrecognized event logs and returns 1 without creating any window. "save" is spawned at the
// hotkey press with `save_waits` = inherited {ok, nothing_new, failed, engine process, elsewhere}
// handles: it shows "Saving clip…" until one is signalled, then the matching result. `save_info`
// maps the clip count and length (save_toast.h) for "Saved last 30 s". The toast plays its event's
// sound when its row's Sound is on (toast_sounds.h); `sound_only` plays only that, no window.
int RunToast(const std::wstring& event, std::vector<HANDLE> save_waits = {}, HANDLE save_info = nullptr,
             bool sound_only = false);

// The process of the live toast a panel at `panel` (on the desktop) makes way for
// (ui.toast_with_panel), one on the same display; 0: none.
DWORD ToastInPlaceOf(const RECT& panel);

// Headless verification: renders one frame of the toast card (fully opaque, mid-hold) to an
// offscreen D3D11 texture and saves it as a PNG, exactly like overlay_host.h's RunOverlayTest —
// no window is ever created or shown. Used by --toasttest so the visual can be reviewed from a PNG
// instead of ever putting a live popup on screen during automated verification.
// `compact`: ui.toast_style compact; `seconds` > 0 titles a save_ok as a clip of that length.
// `alpha`: no test backdrop, the card on transparency (straight-alpha PNG) for compositing.
// `scale`: the DPI scale to draw at (2 = 200%), so a zoomed-in demo shot stays sharp.
// `app`: the API app whose action it is (empty: the user's own); `clips` > 1 titles several clips.
// "save" with `seconds`: an app's clip with that much footage still to come (its countdown).
// `title`, when set, replaces the headline (wording trials); `game` names a save_ok's game.
// `reason` is the note wrapped under the lines; `detail`, when set, replaces the detail line.
// `picture` is an add-on's picture file. `spot` matters to a pill and to an `attached` card, which
// touches the PNG's own edges there.
// Drawn as the defaults are: the detail line and a time bar, `bar_fill` (0..1) of it left.
int RunToastTest(const std::wstring& out_png_path, const std::wstring& event, bool compact = false,
                 double seconds = 0, bool alpha = false, float scale = 1.0f,
                 const std::wstring& app = {}, uint32_t clips = 1, const std::wstring& title = {},
                 const std::wstring& game = {}, float bar_fill = 0.6f, const std::wstring& reason = {},
                 const std::wstring& detail = {}, const std::wstring& picture = {},
                 ToastSpot spot = ToastSpot::TopRight, bool attached = false);

}  // namespace ombra_ui
