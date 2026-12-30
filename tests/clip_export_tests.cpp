// Saving a clip through `ombra export` (clip_export.h): what the overlay tells it, what it reads back, and
// the program itself, on Linux a script in its place.
#include <doctest/doctest.h>

#include "support/test_env.h"

#include "ombra-ui/clip_export.h"
#include "ombra/brand.h"
#include "ombra/files.h"
#include "ombra/paths.h"
#include "ombra/util.h"

#include <algorithm>
#include <chrono>
#include <clocale>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef __linux__
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace ombra::test {

using namespace ombra_ui;
using Kind = ClipExportNews::Kind;

namespace {

ClipExportJob WholeJob() {
    ClipExportJob job;
    job.src        = L"/clips/A clip.mp4";
    job.dst        = L"/clips/A clip (trim).mp4";
    job.parts      = {{1.5, 4.25}, {6.0, 7.000001}};
    job.tracks     = {true, false};
    job.gains      = {0.5f, 1.0f};
    job.crop       = ClipCrop{CropShape::Free, 2, 4, 640, 360};
    job.max_bytes  = 10'000'000'000;
    job.codec      = VideoCodec::AV1;
    job.copy_video = true;
    job.replace    = true;
    return job;
}

std::vector<ClipExportNews> Follow(ClipExportOutput& output) {
    std::vector<ClipExportNews> all;
    FollowExport(output, [&](const ClipExportNews& news) { all.push_back(news); });
    return all;
}

}  // namespace

TEST_CASE("clip export: what it is told, and read back, whatever the locale's decimal mark") {
    const std::string before = setlocale(LC_NUMERIC, nullptr);
    bool              comma  = false;
    for (const char* name : {"de-DE", "de_DE.UTF-8", "de_AT.UTF-8", "ru_RU.UTF-8", "fr_FR.UTF-8"}) comma = comma || setlocale(LC_NUMERIC, name);
    const std::vector<std::wstring> args = ExportArguments(WholeJob());
    const ClipExportNews            done = ReadExportLine("done 1.500000 7.000001 replaced");
    setlocale(LC_NUMERIC, before.c_str());
    if (!comma) MESSAGE("no locale with a comma is installed here: only the point was tested");

    CHECK(args == std::vector<std::wstring>{L"export", L"/clips/A clip.mp4", L"/clips/A clip (trim).mp4", L"1.500000", L"7.000001",
                                            L"--parts", L"1.500000:4.250000,6.000000:7.000001", L"--tracks", L"10",
                                            L"--gains", L"0.50,1.00", L"--crop", L"2,4,640,360",
                                            L"--max-bytes", L"10000000000", L"--codec", L"av1", L"--copy-video", L"--replace"});
    CHECK(done.kind == Kind::kDone);
    CHECK(done.start_s == doctest::Approx(1.5));
    CHECK(done.end_s == doctest::Approx(7.000001));
    CHECK(done.text == "replaced");
}

TEST_CASE("clip export: a job with nothing special says only the times") {
    ClipExportJob job;
    job.src    = L"a.mp4";
    job.dst    = L"b.mp4";
    job.parts  = {{0.0, 3.0}};
    job.to_end = true;
    CHECK(ExportArguments(job) == std::vector<std::wstring>{L"export", L"a.mp4", L"b.mp4", L"0.000000", L"1000000000.000000"});
}

TEST_CASE("clip export: its lines") {
    const ClipExportNews progress = ReadExportLine("progress 30 600\r");
    CHECK(progress.kind == Kind::kProgress);
    CHECK(progress.done == 30);
    CHECK(progress.total == 600);
    CHECK(ReadExportLine("phase finish").kind == Kind::kFinishing);
    CHECK(ReadExportLine("done 0.5 2").kind == Kind::kDone);
    const ClipExportNews failed = ReadExportLine("error the disk is full");
    CHECK(failed.kind == Kind::kFailed);
    CHECK(failed.text == "the disk is full");
    for (const char* line : {"", "phase encode", "progress", "progress 3", "progress x 3", "done", "done 1", "a driver's own words"})
        CHECK_MESSAGE(ReadExportLine(line).kind == Kind::kNone, line);
}

TEST_CASE("clip export: a program that isn't there is an error, not a wait") {
    const ClipExportStart start = StartClipExport(TestOutputPath(L"no-such-program"), {L"export"});
    CHECK_FALSE(start.control);
    CHECK_FALSE(start.output);
    CHECK_FALSE(start.error.empty());
}

#ifdef _WIN32

TEST_CASE("clip export: the real program answers") {
    const std::wstring engine = ProgramBeside(L"" OMBRA_ENGINE_EXE);
    if (!LookAtFile(engine)) {
        MESSAGE("ombra.exe isn't built: nothing was tested");
        return;
    }
    // A crop it can't read: it says so and ends before it looks for an encoder.
    ClipExportStart start = StartClipExport(engine, {L"export", L"a b.mp4", L"c.mp4", L"0", L"1", L"--crop", L"none"});
    REQUIRE_MESSAGE(start.output, start.error);
    const std::vector<ClipExportNews> news = Follow(*start.output);
    REQUIRE(news.size() == 1);
    CHECK(news[0].kind == Kind::kFailed);
    CHECK(news[0].text == "--crop takes X,Y,W,H");
}

#else

namespace {

// A program that runs `script`, with "$@" as the export would get it.
std::wstring Script(const std::wstring& name, const std::string& script) {
    const std::wstring path = TestOutputPath(name);
    const std::string  file = NarrowUtf8(path);
    std::ofstream(file) << "#!/bin/sh\n" << script;
    std::filesystem::permissions(file, std::filesystem::perms::owner_all);
    return path;
}

std::string TextOf(const std::wstring& path) {
    std::ifstream in(NarrowUtf8(path), std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

bool Appears(const std::wstring& path) {
    for (int i = 0; i < 500 && !LookAtFile(path); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    return LookAtFile(path).has_value();
}

}  // namespace

TEST_CASE("clip export: arguments arrive as they are, and nothing else of this program does") {
    const std::wstring said    = TestOutputPath(L"export-said.txt");
    const std::wstring program = Script(L"export args", "out=$2; printf '%s\\n' \"$@\" >\"$out\"; ls /proc/$$/fd >>\"$out\"; echo \"nice $(nice)\" >>\"$out\"\n"
                                                        "echo progress 1 2; echo phase finish; echo done 0.5 1.5 saved\n");
    const int leak = dup(STDOUT_FILENO);  // stays open across exec, as a library's might
    ClipExportStart start = StartClipExport(program, {L"a \"b\" 'c' $d \\ \u00e9\U0001F3AE.mp4", said});
    close(leak);
    REQUIRE_MESSAGE(start.output, start.error);
    const std::vector<ClipExportNews> news = Follow(*start.output);
    REQUIRE(news.size() == 3);
    CHECK(news[0].kind == Kind::kProgress);
    CHECK(news[1].kind == Kind::kFinishing);
    CHECK(news[2].kind == Kind::kDone);
    CHECK(news[2].text == "saved");

    const std::string text = TextOf(said);
    CHECK(text.starts_with("a \"b\" 'c' $d \\ \u00e9\U0001F3AE.mp4\n" + NarrowUtf8(said) + "\n--cancel\n3\n--overlay\n4\n"));
    // 10 and up: the shell's own hold on its script.
    CHECK(text.find("\n0\n1\n") != std::string::npos);
    CHECK(text.find("\n3\n4\n") != std::string::npos);
    CHECK(text.find("\n5\n") == std::string::npos);
    CHECK(text.ends_with("\nnice " + std::to_string((std::min)(getpriority(PRIO_PROCESS, 0) + 5, 19)) + "\n"));
}

TEST_CASE("clip export: cancel reaches it") {
    ClipExportStart start = StartClipExport(Script(L"export-cancel", "echo progress 0 2; head -c 8 <&3 >/dev/null; echo error cancelled; exit 1\n"), {});
    REQUIRE_MESSAGE(start.output, start.error);
    std::vector<ClipExportNews> news;
    FollowExport(*start.output, [&](const ClipExportNews& one) {
        news.push_back(one);
        if (one.kind == Kind::kProgress) start.control->Stop();
    });
    REQUIRE(news.size() == 2);
    CHECK(news[1].kind == Kind::kFailed);
    CHECK(news[1].text == "cancelled");
}

TEST_CASE("clip export: one that ends without a result says how") {
    for (const auto& [script, how] : {std::pair{"echo phase encode; exit 3\n", "the export stopped (exit code 3)"},
                                      std::pair{"echo progress 1 2; kill -9 $$\n", "the export stopped (signal 9)"}}) {
        ClipExportStart start = StartClipExport(Script(L"export-stops", script), {});
        REQUIRE_MESSAGE(start.output, start.error);
        const std::vector<ClipExportNews> news = Follow(*start.output);
        REQUIRE_FALSE(news.empty());
        CHECK(news.back().kind == Kind::kFailed);
        CHECK(news.back().text == how);
    }
}

TEST_CASE("clip export: it goes on when the overlay closes, and can tell") {
    const std::wstring finished = TestOutputPath(L"export-finished.txt");
    // cat ends when the pipe hangs up. A shell's own echo would end it by SIGPIPE after that.
    ClipExportStart start = StartClipExport(
        Script(L"export-alone", "cat <&4; echo progress 1 2; echo progress 2 2; echo finished >\"$1\"\n"), {finished});
    REQUIRE_MESSAGE(start.output, start.error);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK_FALSE(LookAtFile(finished));  // the overlay is still open
    start.control.reset();
    start.output.reset();  // nobody reads it any more
    CHECK(Appears(finished));
}

#endif

}  // namespace ombra::test
