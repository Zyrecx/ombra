#include <doctest/doctest.h>

#include "ombra/toasts.h"

using namespace ombra;

TEST_CASE("toasts: a popup on screen stays for word that a clip is held or a game opened") {
    CHECK(ToastYields(L"clip_held --info", /*save_pending=*/true));
    CHECK_FALSE(ToastYields(L"clip_held --info", false));
    CHECK(ToastYields(L"buffer_ready --info", true));
    CHECK(ToastYields(L"buffer_ready", false));
    // Everything else is newer and wins, over a save's too.
    for (const wchar_t* args : {L"save --wait", L"shot_saved", L"recording_down_gpu", L"buffer_on"}) {
        CAPTURE(std::wstring(args).size());
        CHECK_FALSE(ToastYields(args, true));
        CHECK_FALSE(ToastYields(args, false));
    }
}
