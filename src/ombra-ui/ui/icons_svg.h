#pragma once

// Icon glyph sources for widget.cpp's DrawIcon.
//
// Provenance: lucide-static v1.38.0 (https://lucide.dev), ISC license -- permissive, GPL-
// compatible, no attribution requirement beyond this note. Fetched via
// https://cdn.jsdelivr.net/npm/lucide-static@latest/icons/<name>.svg and embedded verbatim below
// as raw string literals (not loaded from disk at runtime -- keeps the overlay a single
// self-contained binary, matching this project's "single-digit MB, no external asset dependency"
// posture, and sidesteps the cwd-relative-path class of bug already documented for
// out/snapshots).
//
// Each source has `stroke="currentColor"` replaced with a literal `#FFFFFF` placeholder --
// Direct2D's SVG 1.1-subset parser (ID2D1DeviceContext5::CreateSvgDocument) does not understand
// the `currentColor` keyword and CreateSvgDocument fails outright if it's present. The placeholder
// is never actually seen: canvas_d2d.cpp's GetOrCreateSvgIcon overwrites the root element's `stroke`
// attribute via ID2D1SvgElement::SetAttributeValue(..., D2D1_SVG_ATTRIBUTE_STRING_TYPE_SVG, ...)
// with the caller's real brush color on every draw, before the document is drawn. All ten icons
// share the same 24x24 viewBox, 2px stroke, round cap/join -- Lucide's default style, unmodified.

#include "ombra-ui/ui/widget.h"

namespace ombra_ui {

// IconType::Save -- literal floppy-disk glyph (e.g. a "Save Replay" button), distinct from Replay.
inline constexpr const char* kIconSvgSave =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M15.2 3a2 2 0 0 1 1.4.6l3.8 3.8a2 2 0 0 1 .6 1.4V19a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2V5a2 2 0 0 1 2-2z" /><path d="M17 21v-7a1 1 0 0 0-1-1H8a1 1 0 0 0-1 1v7" /><path d="M7 3v4a1 1 0 0 0 1 1h7" /></svg>)svg";

// IconType::Replay -- two opposing arrows (lucide-static's "refresh-cw" arcs) + a filled center
// dot, Home's Instant Replay tile. Two arrows (matching the
// reference crop), but each arrowhead is trimmed from Lucide's stock two-line chevron (an "L"-
// shaped corner: one arm pointing radially outward, one pointing inward toward center) down to
// just its outward arm -- a single short tick, not a full corner. Concretely: arrowhead 1 was
// `M21 3v5h-5` (outward vertical arm `21,3`->`21,8`, then an inward horizontal arm `21,8`->`16,8`
// that's now dropped); arrowhead 2 is its 180-degree mirror, same trim. Dot is r=4, matching
// kIconSvgRecord's dot size exactly (visual consistency between the two tiles' medallions) and is
// a separate element (explicit fill, stroke="none", not inherited from root) so widget.cpp's
// DrawIcon can retint it independently of the ring -- same "dot" convention as kIconSvgRecord below,
// unused here today but free to share code.
inline constexpr const char* kIconSvgReplay =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M3 12a9 9 0 0 1 9-9 9.75 9.75 0 0 1 6.74 2.74L21 8" /><path d="M21 3v5" /><path d="M21 12a9 9 0 0 1-9 9 9.75 9.75 0 0 1-6.74-2.74L3 16" /><path d="M3 16v5" /><circle id="dot" cx="12" cy="12" r="4" fill="#FFFFFF" stroke="none" /></svg>)svg";

// IconType::Camera
inline constexpr const char* kIconSvgCamera =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M13.997 4a2 2 0 0 1 1.76 1.05l.486.9A2 2 0 0 0 18.003 7H20a2 2 0 0 1 2 2v9a2 2 0 0 1-2 2H4a2 2 0 0 1-2-2V9a2 2 0 0 1 2-2h1.997a2 2 0 0 0 1.759-1.048l.489-.904A2 2 0 0 1 10.004 4z" /><circle cx="12" cy="13" r="3" /></svg>)svg";

// IconType::Folder -- folder with an up-arrow, matching reference_design.jpg's "Open recordings"
// glyph (lucide-static calls this "folder-up").
inline constexpr const char* kIconSvgFolder =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M20 20a2 2 0 0 0 2-2V8a2 2 0 0 0-2-2h-7.9a2 2 0 0 1-1.69-.9L9.6 3.9A2 2 0 0 0 7.93 3H4a2 2 0 0 0-2 2v13a2 2 0 0 0 2 2Z" /><path d="M12 10v6" /><path d="m9 13 3-3 3 3" /></svg>)svg";

// IconType::Settings -- gear
inline constexpr const char* kIconSvgSettings =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M9.671 4.136a2.34 2.34 0 0 1 4.659 0 2.34 2.34 0 0 0 3.319 1.915 2.34 2.34 0 0 1 2.33 4.033 2.34 2.34 0 0 0 0 3.831 2.34 2.34 0 0 1-2.33 4.033 2.34 2.34 0 0 0-3.319 1.915 2.34 2.34 0 0 1-4.659 0 2.34 2.34 0 0 0-3.32-1.915 2.34 2.34 0 0 1-2.33-4.033 2.34 2.34 0 0 0 0-3.831A2.34 2.34 0 0 1 6.35 6.051a2.34 2.34 0 0 0 3.319-1.915" /><circle cx="12" cy="12" r="3" /></svg>)svg";

// IconType::Close -- X
inline constexpr const char* kIconSvgClose =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M18 6 6 18" /><path d="m6 6 12 12" /></svg>)svg";

// IconType::Check
inline constexpr const char* kIconSvgCheck =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M20 6 9 17l-5-5" /></svg>)svg";

// IconType::Alert -- triangle-alert
inline constexpr const char* kIconSvgAlert =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="m21.73 18-8-14a2 2 0 0 0-3.48 0l-8 14A2 2 0 0 0 4 21h16a2 2 0 0 0 1.73-3" /><path d="M12 9v4" /><path d="M12 17h.01" /></svg>)svg";

// IconType::Back -- chevron-left
inline constexpr const char* kIconSvgBack =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="m15 18-6-6 6-6" /></svg>)svg";

// IconType::Forward -- chevron-right
inline constexpr const char* kIconSvgForward =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="m9 18 6-6-6-6" /></svg>)svg";

// IconType::Record -- hand-authored ring + filled center dot (not stock Lucide -- no Lucide icon
// has an independently-tintable dot). The `id="dot"` circle is what lets widget.cpp's DrawIcon
// recolor just the dot to theme.color.recording (red) when recording state is available.
// ActionTileControl::dot_active is always false today since Record has no backend yet.
inline constexpr const char* kIconSvgRecord =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><circle cx="12" cy="12" r="9" /><circle id="dot" cx="12" cy="12" r="4" fill="#FFFFFF" stroke="none" /></svg>)svg";

// IconType::Palette -- Settings rail's Appearance icon (lucide-static "palette").
inline constexpr const char* kIconSvgPalette =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M12 22a1 1 0 0 1 0-20 10 9 0 0 1 10 9 5 5 0 0 1-5 5h-2.25a1.75 1.75 0 0 0-1.4 2.8l.3.4a1.75 1.75 0 0 1-1.4 2.8z" /><circle cx="13.5" cy="6.5" r="0.5" fill="#FFFFFF" /><circle cx="17.5" cy="10.5" r="0.5" fill="#FFFFFF" /><circle cx="6.5" cy="12.5" r="0.5" fill="#FFFFFF" /><circle cx="8.5" cy="7.5" r="0.5" fill="#FFFFFF" /></svg>)svg";

// IconType::Keyboard -- Settings rail's Hotkeys icon (lucide-static "keyboard").
inline constexpr const char* kIconSvgKeyboard =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M10 8h.01" /><path d="M12 12h.01" /><path d="M14 8h.01" /><path d="M16 12h.01" /><path d="M18 8h.01" /><path d="M6 8h.01" /><path d="M7 16h10" /><path d="M8 12h.01" /><rect width="20" height="16" x="2" y="4" rx="2" /></svg>)svg";

// IconType::Sliders -- Settings rail's Advanced icon (lucide-static "sliders-horizontal").
inline constexpr const char* kIconSvgSliders =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><line x1="21" x2="14" y1="4" y2="4" /><line x1="10" x2="3" y1="4" y2="4" /><line x1="21" x2="12" y1="12" y2="12" /><line x1="8" x2="3" y1="12" y2="12" /><line x1="21" x2="16" y1="20" y2="20" /><line x1="12" x2="3" y1="20" y2="20" /><line x1="14" x2="14" y1="2" y2="6" /><line x1="8" x2="8" y1="10" y2="14" /><line x1="16" x2="16" y1="18" y2="22" /></svg>)svg";

// IconType::Toggle -- the permission to turn Instant Replay on and off (lucide-static "toggle-right").
inline constexpr const char* kIconSvgToggle =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><circle cx="15" cy="12" r="3" /><rect width="20" height="14" x="2" y="5" rx="7" /></svg>)svg";

// IconType::Plus (lucide-static "plus").
inline constexpr const char* kIconSvgPlus =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M5 12h14" /><path d="M12 5v14" /></svg>)svg";

// IconType::Bell -- Settings rail's Notifications icon (lucide-static "bell").
inline constexpr const char* kIconSvgBell =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M10.268 21a2 2 0 0 0 3.464 0" /><path d="M3.262 15.326A1 1 0 0 0 4 17h16a1 1 0 0 0 .74-1.673C19.41 13.956 18 12.499 18 8A6 6 0 0 0 6 8c0 4.499-1.411 5.956-2.738 7.326" /></svg>)svg";

// IconType::Zap -- Settings rail's Quick Settings icon (lucide-static "zap").
inline constexpr const char* kIconSvgZap =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M4 14a1 1 0 0 1-.78-1.63l9.9-10.2a.5.5 0 0 1 .86.46l-1.92 6.02A1 1 0 0 0 13 10h7a1 1 0 0 1 .78 1.63l-9.9 10.2a.5.5 0 0 1-.86-.46l1.92-6.02A1 1 0 0 0 11 14z" /></svg>)svg";

// IconType::Gauge -- row icon for the Quality group (lucide-static "gauge").
inline constexpr const char* kIconSvgGauge =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="m12 14 4-4" /><path d="M3.34 19a10 10 0 1 1 17.32 0" /></svg>)svg";

// IconType::Volume -- row icon for the Audio group (lucide-static "volume-2").
inline constexpr const char* kIconSvgVolume =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M11 4.702a.705.705 0 0 0-1.203-.498L6.413 7.587A1.4 1.4 0 0 1 5.416 8H3a1 1 0 0 0-1 1v6a1 1 0 0 0 1 1h2.416a1.4 1.4 0 0 1 .997.413l3.383 3.384A.705.705 0 0 0 11 19.298z" /><path d="M16 9a5 5 0 0 1 0 6" /><path d="M19.364 18.364a9 9 0 0 0 0-12.728" /></svg>)svg";

// IconType::Monitor -- Quick Settings' Capture-mode card, "Desktop" (lucide-static "monitor").
inline constexpr const char* kIconSvgMonitor =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><rect width="20" height="14" x="2" y="3" rx="2" /><line x1="8" x2="16" y1="21" y2="21" /><line x1="12" x2="12" y1="17" y2="21" /></svg>)svg";

// IconType::Gamepad2 -- Quick Settings' Capture-mode card, "Game" (lucide-static "gamepad-2").
inline constexpr const char* kIconSvgGamepad2 =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><line x1="6" x2="10" y1="11" y2="11" /><line x1="8" x2="8" y1="9" y2="13" /><line x1="15" x2="15.01" y1="12" y2="12" /><line x1="18" x2="18.01" y1="10" y2="10" /><path d="M17.32 5H6.68a4 4 0 0 0-3.978 3.59c-.006.052-.01.101-.017.152C2.604 9.416 2 14.456 2 16a3 3 0 0 0 3 3c1 0 1.5-.5 2-1l1.414-1.414A2 2 0 0 1 9.828 16h4.344a2 2 0 0 1 1.414.586L17 18c.5.5 1 1 2 1a3 3 0 0 0 3-3c0-1.545-.604-6.584-.685-7.258-.007-.05-.011-.1-.017-.151A4 4 0 0 0 17.32 5z" /></svg>)svg";

// IconType::Eye -- Monitors grid's per-tile "hide from this list" button (lucide-static "eye"),
// Monitors grid tile.
inline constexpr const char* kIconSvgEye =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M2.062 12.348a1 1 0 0 1 0-.696 10.75 10.75 0 0 1 19.876 0 1 1 0 0 1 0 .696 10.75 10.75 0 0 1-19.876 0" /><circle cx="12" cy="12" r="3" /></svg>)svg";

// IconType::EyeOff -- the header's HUD button while add-ons' panels are off (lucide-static "eye-off").
inline constexpr const char* kIconSvgEyeOff =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M10.733 5.076a10.744 10.744 0 0 1 11.205 6.575 1 1 0 0 1 0 .696 10.747 10.747 0 0 1-1.444 2.49" /><path d="M14.084 14.158a3 3 0 0 1-4.242-4.242" /><path d="M17.479 17.499a10.75 10.75 0 0 1-15.417-5.151 1 1 0 0 1 0-.696 10.75 10.75 0 0 1 4.446-5.143" /><path d="m2 2 20 20" /></svg>)svg";

// IconType::Layout -- the header's button to arrange the panels (lucide-static "layout-dashboard").
inline constexpr const char* kIconSvgLayout =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><rect width="7" height="9" x="3" y="3" rx="1" /><rect width="7" height="5" x="14" y="3" rx="1" /><rect width="7" height="9" x="14" y="12" rx="1" /><rect width="7" height="5" x="3" y="16" rx="1" /></svg>)svg";

// IconType::Mic -- Audio panel's Simple-mode Mic square tile (lucide-static "mic").
inline constexpr const char* kIconSvgMic =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M12 2a3 3 0 0 0-3 3v7a3 3 0 0 0 6 0V5a3 3 0 0 0-3-3Z" /><path d="M19 10v2a7 7 0 0 1-14 0v-2" /><line x1="12" x2="12" y1="19" y2="22" /></svg>)svg";

// IconType::Play -- Clips player: play (lucide-static "play").
inline constexpr const char* kIconSvgPlay =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"> <path d="M5 5a2 2 0 0 1 3.008-1.728l11.997 6.998a2 2 0 0 1 .003 3.458l-12 7A2 2 0 0 1 5 19z" /> </svg>)svg";

// IconType::Pause -- Clips player: pause (lucide-static "pause").
inline constexpr const char* kIconSvgPause =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"> <rect x="14" y="3" width="5" height="18" rx="1" /> <rect x="5" y="3" width="5" height="18" rx="1" /> </svg>)svg";

// IconType::SkipBack -- a panel's button: previous (lucide-static "skip-back").
inline constexpr const char* kIconSvgSkipBack =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M17.971 4.285A2 2 0 0 1 21 6v12a2 2 0 0 1-3.029 1.715l-9.997-5.998a2 2 0 0 1-.003-3.432z" /><path d="M3 20V4" /></svg>)svg";

// IconType::SkipForward -- a panel's button: next (lucide-static "skip-forward").
inline constexpr const char* kIconSvgSkipForward =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M21 4v16" /><path d="M6.029 4.285A2 2 0 0 0 3 6v12a2 2 0 0 0 3.029 1.715l9.997-5.998a2 2 0 0 0 .003-3.432z" /></svg>)svg";

// IconType::Music -- a panel's, for a song without a cover (lucide-static "music").
inline constexpr const char* kIconSvgMusic =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M21 16V3a1 1 0 0 0-1.28-.96l-10 2.917a1 1 0 0 0-.72.96V19" /><circle cx="18" cy="16" r="3" /><circle cx="6" cy="19" r="3" /></svg>)svg";

// IconType::Switch -- a panel's, to another of what it shows (lucide-static "chevrons-up-down"; arrows
// left and right look like shuffle).
inline constexpr const char* kIconSvgSwitch =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="m7 15 5 5 5-5" /><path d="m7 9 5-5 5 5" /></svg>)svg";

// IconType::Maximize -- Clips player: full screen (lucide-static "maximize").
inline constexpr const char* kIconSvgMaximize =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M8 3H5a2 2 0 0 0-2 2v3" /> <path d="M21 8V5a2 2 0 0 0-2-2h-3" /> <path d="M3 16v3a2 2 0 0 0 2 2h3" /> <path d="M16 21h3a2 2 0 0 0 2-2v-3" /></svg>)svg";

// IconType::Minimize -- Clips player: leave full screen (lucide-static "minimize").
inline constexpr const char* kIconSvgMinimize =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M8 3v3a2 2 0 0 1-2 2H3" /> <path d="M21 8h-3a2 2 0 0 1-2-2V3" /> <path d="M3 16h3a2 2 0 0 1 2 2v3" /> <path d="M16 21v-3a2 2 0 0 1 2-2h3" /></svg>)svg";

// IconType::Undo -- Clips player: undo (lucide-static "undo-2").
inline constexpr const char* kIconSvgUndo =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M9 14 4 9l5-5" /> <path d="M4 9h10.5a5.5 5.5 0 0 1 5.5 5.5a5.5 5.5 0 0 1-5.5 5.5H11" /></svg>)svg";

// IconType::Redo -- Clips player: redo (lucide-static "redo-2").
inline constexpr const char* kIconSvgRedo =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="m15 14 5-5-5-5" /> <path d="M20 9H9.5A5.5 5.5 0 0 0 4 14.5A5.5 5.5 0 0 0 9.5 20H13" /></svg>)svg";

// IconType::StepBack -- Clips player: previous frame (lucide-static "step-back").
inline constexpr const char* kIconSvgStepBack =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M13.971 4.285A2 2 0 0 1 17 6v12a2 2 0 0 1-3.029 1.715l-9.997-5.998a2 2 0 0 1-.003-3.432z" /> <path d="M21 20V4" /></svg>)svg";

// IconType::StepForward -- Clips player: next frame (lucide-static "step-forward").
inline constexpr const char* kIconSvgStepForward =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M10.029 4.285A2 2 0 0 0 7 6v12a2 2 0 0 0 3.029 1.715l9.997-5.998a2 2 0 0 0 .003-3.432z" /> <path d="M3 4v16" /></svg>)svg";

// IconType::TrimStart -- Clips player: start the clip here (drawn for Ombra: a bracket, an arrow into the kept part).
inline constexpr const char* kIconSvgTrimStart =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M8 4H4v16h4" /> <path d="M10 12h11" /> <path d="m17 8 4 4-4 4" /></svg>)svg";

// IconType::TrimEnd -- Clips player: end the clip here (its mirror image).
inline constexpr const char* kIconSvgTrimEnd =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M16 4h4v16h-4" /> <path d="M14 12H3" /> <path d="m7 8-4 4 4 4" /></svg>)svg";

// IconType::Trash -- Clips: delete to the Recycle Bin (lucide-static "trash-2").
inline constexpr const char* kIconSvgTrash =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"> <path d="M10 11v6" /> <path d="M14 11v6" /> <path d="M19 6v14a2 2 0 0 1-2 2H7a2 2 0 0 1-2-2V6" /> <path d="M3 6h18" /> <path d="M8 6V4a2 2 0 0 1 2-2h4a2 2 0 0 1 2 2v2" /> </svg>)svg";

// IconType::Copy -- Clips: copy the file to the clipboard (lucide-static "copy").
inline constexpr const char* kIconSvgCopy =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"> <rect width="14" height="14" x="8" y="8" rx="2" ry="2" /> <path d="M4 16c-1.1 0-2-.9-2-2V4c0-1.1.9-2 2-2h10c1.1 0 2 .9 2 2" /> </svg>)svg";

// IconType::Film -- Home: the Clips tile (lucide-static "film").
inline constexpr const char* kIconSvgFilm =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"> <rect width="18" height="18" x="3" y="3" rx="2" /> <path d="M7 3v18" /> <path d="M3 7.5h4" /> <path d="M3 12h18" /> <path d="M3 16.5h4" /> <path d="M17 3v18" /> <path d="M17 7.5h4" /> <path d="M17 16.5h4" /> </svg>)svg";

// IconType::VolumeOff -- Clips player: muted (lucide-static "volume-x").
inline constexpr const char* kIconSvgVolumeOff =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"> <path d="M11 4.702a.7.7 0 0 0-1.203-.498L6.413 7.587A1.4 1.4 0 0 1 5.416 8H3a1 1 0 0 0-1 1v6a1 1 0 0 0 1 1h2.416a1.4 1.4 0 0 1 .997.413l3.383 3.384A.7.7 0 0 0 11 19.298z" /> <path d="m16.5 14.5 5-5" /> <path d="m16.5 9.5 5 5" /> </svg>)svg";

// IconType::Scissors -- Clips: save the trimmed range (lucide-static "scissors").
inline constexpr const char* kIconSvgScissors =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"> <circle cx="6" cy="6" r="3" /> <path d="M8.12 8.12 12 12" /> <path d="M20 4 8.12 15.88" /> <circle cx="6" cy="18" r="3" /> <path d="M14.8 14.8 20 20" /> </svg>)svg";

// IconType::Bug -- Setup: the Reports step (lucide-static v1.38.0 "bug").
inline constexpr const char* kIconSvgBug =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"> <path d="M12 20v-9" /> <path d="M14 7a4 4 0 0 1 4 4v3a6 6 0 0 1-12 0v-3a4 4 0 0 1 4-4z" /> <path d="M14.12 3.88 16 2" /> <path d="M21 21a4 4 0 0 0-3.81-4" /> <path d="M21 5a4 4 0 0 1-3.55 3.97" /> <path d="M22 13h-4" /> <path d="M3 21a4 4 0 0 1 3.81-4" /> <path d="M3 5a4 4 0 0 0 3.55 3.97" /> <path d="M6 13H2" /> <path d="m8 2 1.88 1.88" /> <path d="M9 7.13V6a3 3 0 1 1 6 0v1.13" /> </svg>)svg";

// IconType::Stop -- an app's recording, stopped from the overlay header (lucide-static "circle-stop").
inline constexpr const char* kIconSvgStop =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"> <circle cx="12" cy="12" r="10" /> <rect x="9" y="9" width="6" height="6" rx="1" /> </svg>)svg";

// IconType::Power -- Setup: Start with Windows (lucide-static "power").
inline constexpr const char* kIconSvgPower =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"> <path d="M12 2v10" /> <path d="M18.4 6.6a9 9 0 1 1-12.77.04" /> </svg>)svg";

// IconType::MarkerGeneric -- a Clips timeline marker (lucide-static "circle-dot").
inline constexpr const char* kIconSvgMarkerGeneric =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"> <circle cx="12" cy="12" r="1" /> <circle cx="12" cy="12" r="10" /> </svg>)svg";

// IconType::Kill -- a Clips timeline marker (lucide-static "crosshair").
inline constexpr const char* kIconSvgKill =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"> <circle cx="12" cy="12" r="10" /> <line x1="22" x2="18" y1="12" y2="12" /> <line x1="6" x2="2" y1="12" y2="12" /> <line x1="12" x2="12" y1="6" y2="2" /> <line x1="12" x2="12" y1="22" y2="18" /> </svg>)svg";

// IconType::Death -- a Clips timeline marker (lucide-static "skull").
inline constexpr const char* kIconSvgDeath =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"> <path d="m12.5 17-.5-1-.5 1h1z" /> <path d="M15 22a1 1 0 0 0 1-1v-1a2 2 0 0 0 1.56-3.25 8 8 0 1 0-11.12 0A2 2 0 0 0 8 20v1a1 1 0 0 0 1 1z" /> <circle cx="15" cy="12" r="1" /> <circle cx="9" cy="12" r="1" /> </svg>)svg";

// IconType::Assist -- a Clips timeline marker (lucide-static "handshake").
inline constexpr const char* kIconSvgAssist =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"> <path d="m11 17 2 2a1 1 0 1 0 3-3" /> <path d="m14 14 2.5 2.5a1 1 0 1 0 3-3l-3.88-3.88a3 3 0 0 0-4.24 0l-.88.88a1 1 0 1 1-3-3l2.81-2.81a5.79 5.79 0 0 1 7.06-.87l.47.28a2 2 0 0 0 1.42.25L21 4" /> <path d="m21 3 1 11h-2" /> <path d="M3 3 2 14l6.5 6.5a1 1 0 1 0 3-3" /> <path d="M3 4h8" /> </svg>)svg";

// IconType::Win -- a Clips timeline marker (lucide-static "trophy").
inline constexpr const char* kIconSvgWin =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"> <path d="M10 14.66V17a1 1 0 0 1-1 1 2 2 0 0 0-2 2v2" /> <path d="M14 14.66V17a1 1 0 0 0 1 1 2 2 0 0 1 2 2v2" /> <path d="M17.916 10H19.5A2.5 2.5 0 0 0 22 7.5V5a1 1 0 0 0-1-1h-3" /> <path d="M4 22h16" /> <path d="M6 9a6 6 0 0 0 12 0V3a1 1 0 0 0-1-1H7a1 1 0 0 0-1 1z" /> <path d="M6.084 10H4.5A2.5 2.5 0 0 1 2 7.5V5a1 1 0 0 1 1-1h3" /> </svg>)svg";

// IconType::Loss -- a Clips timeline marker (lucide-static "circle-x").
inline constexpr const char* kIconSvgLoss =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"> <circle cx="12" cy="12" r="10" /> <path d="m15 9-6 6" /> <path d="m9 9 6 6" /> </svg>)svg";

// IconType::Objective -- a Clips timeline marker (lucide-static "flag").
inline constexpr const char* kIconSvgObjective =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"> <path d="M4 22V4a1 1 0 0 1 .4-.8A6 6 0 0 1 8 2c3 0 5 2 7.333 2q2 0 3.067-.8A1 1 0 0 1 20 4v10a1 1 0 0 1-.4.8A6 6 0 0 1 16 16c-3 0-5-2-8-2a6 6 0 0 0-4 1.528" /> </svg>)svg";

// IconType::Highlight -- a Clips timeline marker (lucide-static "star").
inline constexpr const char* kIconSvgHighlight =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"> <path d="M11.525 2.295a.53.53 0 0 1 .95 0l2.31 4.679a2.123 2.123 0 0 0 1.595 1.16l5.166.756a.53.53 0 0 1 .294.904l-3.736 3.638a2.123 2.123 0 0 0-.611 1.878l.882 5.14a.53.53 0 0 1-.771.56l-4.618-2.428a2.122 2.122 0 0 0-1.973 0L6.396 21.01a.53.53 0 0 1-.77-.56l.881-5.139a2.122 2.122 0 0 0-.611-1.879L2.16 9.795a.53.53 0 0 1 .294-.906l5.165-.755a2.122 2.122 0 0 0 1.597-1.16z" /> </svg>)svg";

// IconType::Bookmark -- the bookmark hotkey's Notifications row (lucide-static "bookmark").
inline constexpr const char* kIconSvgBookmark =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"> <path d="M17 3a2 2 0 0 1 2 2v15a1 1 0 0 1-1.496.868l-4.512-2.578a2 2 0 0 0-1.984 0l-4.512 2.578A1 1 0 0 1 5 20V5a2 2 0 0 1 2-2z" /> </svg>)svg";

// IconType::RoundStart -- a Clips timeline marker (lucide-static "circle-play"). A round end draws
// IconType::Stop (the same "circle-stop").
inline constexpr const char* kIconSvgRoundStart =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"> <path d="M9 9.003a1 1 0 0 1 1.517-.859l4.997 2.997a1 1 0 0 1 0 1.718l-4.997 2.997A1 1 0 0 1 9 14.996z" /> <circle cx="12" cy="12" r="10" /> </svg>)svg";

// IconType::GameStart -- a Clips timeline marker (lucide-static "log-in").
inline constexpr const char* kIconSvgGameStart =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"> <path d="m10 17 5-5-5-5" /> <path d="M15 12H3" /> <path d="M15 3h4a2 2 0 0 1 2 2v14a2 2 0 0 1-2 2h-4" /> </svg>)svg";

// IconType::GameEnd -- a Clips timeline marker (lucide-static "log-out").
inline constexpr const char* kIconSvgGameEnd =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"> <path d="m16 17 5-5-5-5" /> <path d="M21 12H9" /> <path d="M9 21H5a2 2 0 0 1-2-2V5a2 2 0 0 1 2-2h4" /> </svg>)svg";

// IconType::Pencil -- Clips: rename a clip (lucide-static "pencil").
inline constexpr const char* kIconSvgPencil =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"> <path d="M21.174 6.812a1 1 0 0 0-3.986-3.987L3.842 16.174a2 2 0 0 0-.5.83l-1.321 4.352a.5.5 0 0 0 .623.622l4.353-1.32a2 2 0 0 0 .83-.497z" /> <path d="m15 5 4 4" /> </svg>)svg";

// IconType::Globe -- Add-ons: the internet permission (lucide-static "globe").
inline constexpr const char* kIconSvgGlobe =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><circle cx="12" cy="12" r="10" /><path d="M12 2a14.5 14.5 0 0 0 0 20 14.5 14.5 0 0 0 0-20" /><path d="M2 12h20" /></svg>)svg";

// IconType::AppWindow -- Add-ons: the permission to show windows (lucide-static "app-window").
inline constexpr const char* kIconSvgAppWindow =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><rect x="2" y="4" width="20" height="16" rx="2" /><path d="M10 4v4" /><path d="M2 8h20" /><path d="M6 4v4" /></svg>)svg";

// IconType::Puzzle -- Clips: the tile menu's Add-ons row (lucide-static "puzzle").
inline constexpr const char* kIconSvgPuzzle =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#FFFFFF" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"> <path d="M15.39 4.39a1 1 0 0 0 1.68-.474 2.5 2.5 0 1 1 3.014 3.015 1 1 0 0 0-.474 1.68l1.683 1.682a2.414 2.414 0 0 1 0 3.414L19.61 15.39a1 1 0 0 1-1.68-.474 2.5 2.5 0 1 0-3.014 3.015 1 1 0 0 1 .474 1.68l-1.683 1.682a2.414 2.414 0 0 1-3.414 0L8.61 19.61a1 1 0 0 0-1.68.474 2.5 2.5 0 1 1-3.014-3.015 1 1 0 0 0 .474-1.68l-1.683-1.682a2.414 2.414 0 0 1 0-3.414L4.39 8.61a1 1 0 0 1 1.68.474 2.5 2.5 0 1 0 3.014-3.015 1 1 0 0 1-.474-1.68l1.683-1.682a2.414 2.414 0 0 1 3.414 0z" /> </svg>)svg";

// IconType -> embedded SVG source, or nullptr if this icon has no SVG (DrawIcon draws it).
inline const char* IconSvgSource(IconType icon) {
    switch (icon) {
        case IconType::Save:     return kIconSvgSave;
        case IconType::Eye:      return kIconSvgEye;
        case IconType::EyeOff:   return kIconSvgEyeOff;
        case IconType::Layout:   return kIconSvgLayout;
        case IconType::Replay:   return kIconSvgReplay;
        case IconType::Camera:   return kIconSvgCamera;
        case IconType::Folder:   return kIconSvgFolder;
        case IconType::Settings: return kIconSvgSettings;
        case IconType::Close:    return kIconSvgClose;
        case IconType::Check:    return kIconSvgCheck;
        case IconType::Alert:    return kIconSvgAlert;
        case IconType::Back:     return kIconSvgBack;
        case IconType::Forward:  return kIconSvgForward;
        case IconType::Record:   return kIconSvgRecord;
        case IconType::Palette:  return kIconSvgPalette;
        case IconType::Keyboard: return kIconSvgKeyboard;
        case IconType::Sliders:  return kIconSvgSliders;
        case IconType::Bell:     return kIconSvgBell;
        case IconType::Zap:      return kIconSvgZap;
        case IconType::Gauge:    return kIconSvgGauge;
        case IconType::Volume:   return kIconSvgVolume;
        case IconType::Monitor:  return kIconSvgMonitor;
        case IconType::Gamepad2: return kIconSvgGamepad2;
        case IconType::Mic:      return kIconSvgMic;
        case IconType::Play:     return kIconSvgPlay;
        case IconType::Pause:    return kIconSvgPause;
        case IconType::SkipBack: return kIconSvgSkipBack;
        case IconType::SkipForward: return kIconSvgSkipForward;
        case IconType::Music:    return kIconSvgMusic;
        case IconType::Switch:   return kIconSvgSwitch;
        case IconType::Maximize: return kIconSvgMaximize;
        case IconType::Minimize: return kIconSvgMinimize;
        case IconType::Undo: return kIconSvgUndo;
        case IconType::Redo: return kIconSvgRedo;
        case IconType::StepBack: return kIconSvgStepBack;
        case IconType::StepForward: return kIconSvgStepForward;
        case IconType::TrimStart: return kIconSvgTrimStart;
        case IconType::TrimEnd:  return kIconSvgTrimEnd;
        case IconType::Trash:    return kIconSvgTrash;
        case IconType::Copy:     return kIconSvgCopy;
        case IconType::Film:     return kIconSvgFilm;
        case IconType::VolumeOff: return kIconSvgVolumeOff;
        case IconType::Scissors: return kIconSvgScissors;
        case IconType::Power:    return kIconSvgPower;
        case IconType::Bug:      return kIconSvgBug;
        case IconType::Stop:     return kIconSvgStop;
        case IconType::MarkerGeneric: return kIconSvgMarkerGeneric;
        case IconType::Kill:     return kIconSvgKill;
        case IconType::Death:    return kIconSvgDeath;
        case IconType::Assist:   return kIconSvgAssist;
        case IconType::Win:      return kIconSvgWin;
        case IconType::Loss:     return kIconSvgLoss;
        case IconType::Objective: return kIconSvgObjective;
        case IconType::Highlight: return kIconSvgHighlight;
        case IconType::RoundStart: return kIconSvgRoundStart;
        case IconType::GameStart: return kIconSvgGameStart;
        case IconType::GameEnd:  return kIconSvgGameEnd;
        case IconType::Bookmark: return kIconSvgBookmark;
        case IconType::Pencil:   return kIconSvgPencil;
        case IconType::Puzzle:   return kIconSvgPuzzle;
        case IconType::Globe:    return kIconSvgGlobe;
        case IconType::AppWindow: return kIconSvgAppWindow;
        case IconType::Toggle:   return kIconSvgToggle;
        case IconType::Plus:     return kIconSvgPlus;
        case IconType::None:
        default:
            return nullptr;
    }
}

}  // namespace ombra_ui
