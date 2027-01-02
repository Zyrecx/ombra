// ombra-tests.exe: behavior tests against the engine's own code (ombra_core), checked from the
// outside with ffprobe/ffmpeg. Any doctest flag works, e.g. `ombra-tests -tc="save:*"`.
//
// Tests in the "gpu" suite open real NVENC sessions and are skipped unless `--gpu` is passed or
// OMBRA_TEST_GPU is set. The "audio-hw" suite opens the real audio
// device (silent, no GPU) and runs only with `--audio` or OMBRA_TEST_AUDIO. The "large" suite
// writes files past 4 GB (about 9 GB in all, deleted after) and runs only with `--large` or
// OMBRA_TEST_LARGE. OMBRA_TEST_NO_GPU draws the UI tests in software, as on a
// machine with no GPU. A variable set to "" or "0" counts as unset.
#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

#include "support/child_verbs.h"
#include "support/test_env.h"
#include "support/watchdog.h"

#include "ombra/encoder_health.h"
#include "ombra/log.h"
#include "ombra/mux.h"
#include "ombra/util.h"
#include "ombra-ui/overlay_window.h"

#include <windows.h>
#include <shellapi.h>

#include <cstring>
#include <string>
#include <vector>

namespace ombra::test {
int RunCrashChild(const char* kind);  // crash_tests.cpp
}
namespace ombra {
int RunAddonFetchChild(int argc, wchar_t** argv);  // addon_catalog.h
}

// An empty value or "0" counts as unset: shells differ on whether `VAR= cmd` passes an empty
// variable, and a suite that records the user's audio must not start by accident.
static bool EnvOn(const wchar_t* name) {
    wchar_t value[8] = {};
    DWORD   n        = GetEnvironmentVariableW(name, value, 8);
    if (n == 0) return false;
    return n >= 8 || std::wcscmp(value, L"0") != 0;
}

int main(int argc, char** argv) {
    // crash_tests.cpp runs this binary as the crashing process, in the OMBRA_HOME it set.
    if (argc > 2 && std::strcmp(argv[1], "--crash-child") == 0) return ombra::test::RunCrashChild(argv[2]);
    // The add-on catalog's download child (addon_catalog.h), run as ombra.exe would be.
    if (argc > 1 && std::strcmp(argv[1], "addon-fetch") == 0) {
        int       wargc = 0;
        wchar_t** wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
        return wargv ? ombra::RunAddonFetchChild(wargc, wargv) : 1;
    }
    if (argc > 1 && std::strcmp(argv[1], "child-test") == 0) {  // child_process_tests.cpp
        int                      wargc = 0;
        wchar_t**                wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
        std::vector<std::string> args;
        for (int i = 1; wargv && i < wargc; ++i) args.push_back(ombra::NarrowUtf8(wargv[i]));
        return ombra::test::RunTestChild(args);
    }
    // The encoder health child (encoder_health.h), likewise.
    if (argc > 1 && std::strcmp(argv[1], "encprobe") == 0) {
        int       wargc = 0;
        wchar_t** wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
        std::wstring rest;
        for (int i = 2; wargv && i < wargc; ++i) rest.append(i > 2 ? L" " : L"").append(wargv[i]);
        return ombra::RunEncoderHealthChild(rest);
    }
    if (argc > 3 && std::strcmp(argv[1], "--dump-stuck") == 0) {
        int       wargc = 0;
        wchar_t** wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
        return wargv && wargc > 3 ? ombra::test::RunDumpChild(wargv[2], wargv[3]) : 1;
    }
    ombra::test::InitTestEnvironment();
    if (EnvOn(L"OMBRA_TEST_NO_GPU")) ombra_ui::SetSoftwareRendering(true);

    bool                gpu   = EnvOn(L"OMBRA_TEST_GPU");
    bool                audio = EnvOn(L"OMBRA_TEST_AUDIO");
    bool                large = EnvOn(L"OMBRA_TEST_LARGE");
    std::vector<char*>  args;
    for (int i = 0; i < argc; ++i) {
        if (std::strcmp(argv[i], "--gpu") == 0) gpu = true;
        else if (std::strcmp(argv[i], "--audio") == 0) audio = true;
        else if (std::strcmp(argv[i], "--large") == 0) large = true;
        else args.push_back(argv[i]);
        // doctest's failures-only mode: engine log lines go only to the output folder's logs.
        if (std::strcmp(argv[i], "--minimal") == 0 || std::strcmp(argv[i], "-m") == 0) ombra::Log::SetEcho(false);
    }

    doctest::Context context;
    if (!gpu) context.addFilter("test-suite-exclude", "gpu");
    if (!audio) context.addFilter("test-suite-exclude", "audio-hw");
    if (!large) context.addFilter("test-suite-exclude", "large");
    context.applyCommandLine(static_cast<int>(args.size()), args.data());
    ombra::test::StartWatchdog();
    return context.run();
}
