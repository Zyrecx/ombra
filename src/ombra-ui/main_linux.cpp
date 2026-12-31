// ombra-ui on Linux: the overlay, and `--drive`, which draws it without a window (driver.cpp).
#include "ombra-ui/audio_levels.h"
#include "ombra-ui/desktop.h"
#include "ombra-ui/draw_gpu_linux.h"
#include "ombra-ui/driver.h"
#include "ombra-ui/overlay_host.h"
#include "ombra-ui/pipe_client.h"
#include "ombra-ui/setup_screen.h"
#include "ombra-ui/ui/system.h"
#include "ombra-ui/ui/theme.h"

#include "ombra/brand.h"
#include "ombra/config.h"
#include "ombra/i18n.h"
#include "ombra/log.h"
#include "ombra/paths.h"
#include "ombra/util.h"
#include "ombra/version.h"

#include <gtk/gtk.h>

#include <clocale>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

using ombra::Log;

namespace {

int Drive(int argc, char** argv) {
    std::vector<std::wstring> words;
    for (int i = 0; i < argc; ++i) words.push_back(ombra::WideFromUtf8(argv[i]));
    std::vector<wchar_t*> pointers;
    for (std::wstring& word : words) pointers.push_back(word.data());
    pointers.push_back(nullptr);
    return ombra_ui::RunDrive(argc, pointers.data());
}

int Overlay() {
    ombra_ui::DrawOnDesktopGpu();
    if (!gtk_init_check()) {
        Log::Error("ombra-ui: no desktop to open on");
        std::fprintf(stderr, OMBRA_PRODUCT_NAME " needs a running desktop.\n");
        return 1;
    }
    // GTK took the user's number format; printf and strtod write and read files with a point.
    std::setlocale(LC_NUMERIC, "C");

    {
        ombra_ui::PipeClient client;
        std::string          rejected;
        // Without an engine the overlay still opens: the clips are there to watch and cut.
        // One try, no wait: one that is starting is picked up by the overlay's events.
        if (!client.Connect(0)) {
            Log::Warn("ombra-ui: no engine is running");
        } else if (!client.Hello(3000, &rejected)) {
            client.Close();
            if (!rejected.empty()) {
                Log::Error("ombra-ui: engine rejected the handshake: %s", rejected.c_str());
                std::fprintf(stderr, "The " OMBRA_PRODUCT_NAME " engine rejected the connection: %s\n", rejected.c_str());
                return 1;
            }
            Log::Warn("ombra-ui: the engine did not answer");
        }

        ombra_ui::OverlayHost overlay;
        const bool first_run = client.Connected() && !ombra::Instance().isolated && !ombra_ui::FirstRunComplete();
        if (overlay.Show(&client, first_run ? ombra_ui::ActiveScreen::Setup : ombra_ui::ActiveScreen::Home)) {
            if (first_run) ombra_ui::NoteFirstRunShown();
            overlay.RunModalLoop();
        }
        client.Close();
    }
    // After the host: a running export ends with it, and what was copied is served until then.
    ombra_ui::FinishDesktopRequests();
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    const bool drive = argc > 1 && std::string_view(argv[1]) == "--drive";
    if (drive) {
        ombra_ui::SetSystemThemeLightProbe([] { return false; });
        ombra_ui::HoldFreeBytes(uint64_t{500} << 30);
        // Always an isolated instance: set before Log::Init, the first reader of OMBRA_HOME.
        const std::string home = ombra::NarrowUtf8(ombra_ui::DriveHomeDir());
        if (g_mkdir_with_parents(home.c_str(), 0700) != 0) {
            std::fprintf(stderr, "drive: cannot make %s\n", home.c_str());
            return 1;
        }
        setenv("OMBRA_HOME", home.c_str(), 1);
    } else {
        // --drive keeps the meters still (its `fixture meters` sets them), so snapshots repeat.
        ombra_ui::SetLevelReaderFactory(ombra_ui::MakePipeWireLevelReader);
    }
    Log::SetProcessTag('U');
    Log::SetThreadName("main");
    Log::Init();
    Log::Info("ombra-ui %s (%s) starting", ombra::AppVersion(), ombra::BuildCommit());
    ombra::SetUiLanguage(ombra::LoadConfig().config.ui_language);
    const int result = drive ? Drive(argc, argv) : Overlay();
    Log::Shutdown();
    return result;
}
