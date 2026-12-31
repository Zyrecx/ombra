// How the popups outside the overlay slide (popup_window.h), for what draws along with them.
#pragma once

namespace ombra_ui {

inline constexpr double kPopupEnterSec = 0.24;
inline constexpr double kPopupLeaveSec = 0.18;

// `from` to `to` over `sec`, `t` seconds in: the cubic these slides run on.
inline float CurveAt(float from, float to, double sec, bool ease_out, double t) {
    if (t >= sec) return to;
    const double s = t <= 0 ? 0 : t / sec, left = 1 - s;
    return from + (to - from) * static_cast<float>(ease_out ? 1 - left * left * left : s * s * s);
}

}  // namespace ombra_ui
