// Linux's half of the logs export (diagnostics.h): paths that start with a slash, the machine's names and
// cards, and a whole bundle. The rules both systems share are in diagnostics_tests.cpp.

#include <doctest/doctest.h>

#include "support/scoped_env_linux.h"
#include "support/test_env.h"

#include "ombra/crash.h"
#include "ombra/diagnostics.h"
#include "ombra/diagnostics_system.h"
#include "ombra/paths.h"
#include "ombra/util.h"

#include <filesystem>
#include <fstream>
#include <string>

#include <unistd.h>

namespace ombra::test {

namespace {

std::string Scrub(const char* text) { return ScrubText(text, {{{"ana", "<user>"}, {"den-pc", "<computer>"}}}); }

void PutFile(const std::filesystem::path& path, const std::string& text) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
}

}  // namespace

TEST_CASE("scrub: a Linux path keeps only its last part") {
    CHECK(Scrub("saved /home/ana/Videos/Ombra/Game 2026.mp4") == "saved <path>/Game 2026.mp4");
    CHECK(Scrub("/home/ana/x.log") == "<path>/x.log");
    CHECK(Scrub("//home/ana/x.log") == "/<path>/x.log");
    CHECK(Scrub("{\"root\": \"/mnt/My Disk/Clips\", \"n\": 1}") == "{\"root\": \"<path>/Clips\", \"n\": 1}");
    CHECK(Scrub("path=/home/ana/My clips/a.mp4 size=3") == "path=<path>/a.mp4 size=3");
    CHECK(Scrub("move /home/ana/a.mp4 /mnt/secret/b.mp4") == "move <path>/a.mp4 <path>/b.mp4");
    CHECK(Scrub("file:///home/ana/a.mp4") == "file://<path>/a.mp4");
    CHECK(Scrub("in /home/ana/Videos/") == "in <path>/");
    CHECK(Scrub("the folder /home/ana") == "the folder <path>/<user>");
}

TEST_CASE("scrub: what only looks like a Linux path stays") {
    for (const char* text : {"60/1 fps", "audio/video", "https://example.com/a", "a / b", "<path>/clip.mp4", "./logs", "/"})
        CHECK(Scrub(text) == text);
}

TEST_CASE("scrub: scrubbing twice changes nothing more") {
    const std::string once = Scrub("saved /home/ana/Videos/Game 1.mp4 on den-pc");
    CHECK(once == "saved <path>/Game 1.mp4 on <computer>");
    CHECK(Scrub(once.c_str()) == once);
}

TEST_CASE("scrub: the machine's names are the user, the home folder and the host") {
    const ScopedEnv    home("HOME", "/home/someone.else/");
    const ScrubContext ctx  = MachineScrubContext();
    char               host[256] = {};
    REQUIRE(gethostname(host, sizeof(host) - 1) == 0);
    bool has_home = false, has_host = false;
    for (const auto& [name, replacement] : ctx.names) {
        has_home |= name == "someone.else" && replacement == "<user>";
        has_host |= name == host && replacement == "<computer>";
    }
    CHECK(has_home);
    CHECK(has_host);
}

TEST_CASE("system info: the Linux system first, then a line per card the report form can read") {
    const std::string machine = MachineInfo();
    CHECK(machine.rfind("Linux system ", 0) == 0);
    CHECK(machine.find(", kernel ") != std::string::npos);
    CHECK(SystemInfo().rfind("Ombra ", 0) == 0);
    const std::string url = BugReportUrl(
        "Linux system Arch Linux, kernel 7.1\nGPU 0: Navi  vendor 0x1002  driver amdgpu\n", "");
    CHECK(url.find("&gpu=Navi&windows=Arch%20Linux%2C%20kernel%207.1") != std::string::npos);
}

TEST_CASE("downloads folder: the desktop's own name for it, else Downloads") {
    const std::string root = NarrowUtf8(TestOutputPath(L"downloads"));
    std::filesystem::create_directories(root + "/.config");
    const ScopedEnv home("HOME", root.c_str()), config("XDG_CONFIG_HOME", nullptr);
    CHECK(DownloadsFolder() == WideFromUtf8(root + "/Downloads"));
    PutFile(root + "/.config/user-dirs.dirs", "# x\nXDG_DOWNLOAD_DIR=\"$HOME/Téléchargements\"\n");
    CHECK(DownloadsFolder() == WideFromUtf8(root + "/Téléchargements"));
}

TEST_CASE("bundle: the days asked for, scrubbed") {
    const std::filesystem::path data(NarrowUtf8(Instance().data_dir));
    PutFile(data / "logs/ombra-20200103.log", "saved /home/ana/Videos/kept.mp4\n");
    PutFile(data / "logs/ombra-20200101.log", "third day\n");
    PutFile(data / "logs/ombra-20191231.log", "too old\n");
    PutFile(data / "logs/ombra-20200104.log", "tomorrow\n");
    PutFile(data / "telemetry/samples-20200102-1.csv", "a,b\n");
    PutFile(data / "crashes/one.txt", "crash report\n");

    BundleOptions options;
    options.today           = "20200103";
    const std::wstring path = TestOutputPath(L"bundle.zip");
    const BundleResult r    = WriteDiagnosticsBundle(path, options);
    REQUIRE_MESSAGE(r.ok, r.error);
    const std::string zip = ReadWhileWritten(path);
    CHECK(zip.size() == r.bytes);
    const auto has = [&](const char* text) { return zip.find(text) != std::string::npos; };
    CHECK(has("README.txt"));
    CHECK(has("system.txt"));
    CHECK(has("logs/ombra-20200103.log"));
    CHECK(has("logs/ombra-20200101.log"));
    CHECK(has("telemetry/samples-20200102-1.csv"));
    CHECK(has("crashes/one.txt"));
    CHECK(has("saved <path>/kept.mp4"));
    CHECK_FALSE(has("/home/ana"));
    CHECK_FALSE(has("too old"));
    CHECK_FALSE(has("tomorrow"));

    const BundleResult failed = WriteDiagnosticsBundle(TestOutputPath(L"no/such/folder/b.zip"), options);
    CHECK_FALSE(failed.ok);
    CHECK(failed.error == "could not write the zip (error 2)");
}

TEST_CASE("report id: 32 hex digits, another each time") {
    const std::string a = crash::NewReportId(), b = crash::NewReportId();
    CHECK(a.size() == 32);
    CHECK(a.find_first_not_of("0123456789abcdef") == std::string::npos);
    CHECK(a != b);
}

}  // namespace ombra::test
