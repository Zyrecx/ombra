// The Clips preview's player on Linux (clip_player_linux.cpp), its sound (clip_sound_linux.cpp) and the
// player of an edited clip on top of it. Nothing is heard: the players are kept away from the sound
// server, and the sound is tested by taking it as PipeWire would. The clips are made with ffmpeg.

#include <doctest/doctest.h>

#include "support/test_env.h"

#include "ombra-ui/clip_pictures.h"
#include "ombra-ui/clip_player.h"
#include "ombra-ui/clip_sound_linux.h"
#include "ombra-ui/cut_player.h"
#include "ombra-ui/draw_gpu_linux.h"
#include "ombra-ui/time_stretch.h"
#include "ombra-ui/ui/canvas_gsk.h"
#include "ombra/util.h"

#include <algorithm>
#include <chrono>
#include <atomic>
#include <clocale>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace ombra::test {

using namespace ombra_ui;
using State = ClipPlayer::State;

namespace {

constexpr const char* kVideo = "-c:v libx264 -preset ultrafast -bf 0 -g 30 -pix_fmt yuv420p ";

// ffmpeg's clip for these arguments, made once.
std::wstring Made(const std::string& name, const std::string& args) {
    static std::map<std::string, std::wstring> made;
    if (const auto it = made.find(name); it != made.end()) return it->second;
    const std::wstring path = TestOutputPath(L"player_" + std::wstring(name.begin(), name.end()) + L".mp4");
    REQUIRE(std::system(("ffmpeg -nostdin -loglevel error -y " + args + " '" + NarrowUtf8(path) + "'").c_str()) == 0);
    return made[name] = path;
}

std::wstring TwoTracks() {
    return Made("two_tracks", std::string("-f lavfi -i testsrc2=size=320x180:rate=30:duration=6 -f lavfi -i sine=frequency=440:r=48000:duration=6 "
                                          "-f lavfi -i sine=frequency=880:r=44100:duration=6 -map 0:v -map 1:a -map 2:a -c:a aac ") + kVideo);
}

struct Quiet {  // no sound server to be found
    Quiet() { SetEnvVar("PIPEWIRE_REMOTE", L"ombra-tests-none"); }
    ~Quiet() { SetEnvVar("PIPEWIRE_REMOTE", L""); }
};

template <class Player>
void Pump(Player& p, double seconds) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    while (std::chrono::steady_clock::now() < until) {
        p.Tick(320, 180);
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }
}

template <class Player, class Done>
bool PumpUntil(Player& p, Done done, double seconds = 10.0) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    while (!done()) {
        if (std::chrono::steady_clock::now() > until) return false;
        p.Tick(320, 180);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return true;
}

std::unique_ptr<ClipPlayer> Opened(const std::wstring& path, State want = State::Ready) {
    std::unique_ptr<ClipPlayer> p = ClipPlayer::Make();
    REQUIRE(p->Init(nullptr));
    p->SetMuted(true);
    p->Open(path);
    REQUIRE(p->GetState() == State::Loading);
    REQUIRE(PumpUntil(*p, [&] { return p->GetState() != State::Loading; }));
    REQUIRE(p->GetState() == want);
    return p;
}

void SeekTo(ClipPlayer& p, double at) {
    p.Seek(at);
    REQUIRE(p.Seeking());
    REQUIRE(PumpUntil(p, [&] { return !p.Seeking(); }));
}

// How often this process's sound threads wake in half a second: 0 when nothing plays, or a sound card can't sleep.
long SoundWakes() {
    const auto count = [] {
        long n = 0;
        for (const auto& task : std::filesystem::directory_iterator("/proc/self/task")) {
            std::string name, line;
            std::getline(std::ifstream(task.path() / "comm"), name);
            if (name != "clip-sound") continue;
            for (std::ifstream status(task.path() / "status"); std::getline(status, line);)
                if (line.starts_with("voluntary_ctxt_switches:")) n += std::stol(line.substr(line.find(':') + 1));
        }
        return n;
    };
    std::this_thread::sleep_for(std::chrono::milliseconds(300));  // what was under way
    const long before = count();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    return count() - before;
}

// What `image` looks like on the screen, BGRA.
std::vector<uint8_t> Pixels(Image& image, int w, int h) {
    static GskRenderer* const renderer = [] {
        GskRenderer* r = gsk_cairo_renderer_new();
        REQUIRE(gsk_renderer_realize(r, nullptr, nullptr));
        return r;
    }();
    GtkSnapshot* const s = gtk_snapshot_new();
    {
        Canvas c = CanvasOn(s);
        c.Draw(image, {0, 0, static_cast<float>(w), static_cast<float>(h)});
    }
    std::vector<uint8_t> px(static_cast<size_t>(w) * h * 4);
    GskRenderNode* const node = gtk_snapshot_free_to_node(s);
    REQUIRE(node);
    const graphene_rect_t       view = GRAPHENE_RECT_INIT(0, 0, static_cast<float>(w), static_cast<float>(h));
    GdkTexture* const           t    = gsk_renderer_render_texture(renderer, node, &view);
    GdkTextureDownloader* const d    = gdk_texture_downloader_new(t);
    gdk_texture_downloader_set_format(d, GDK_MEMORY_B8G8R8A8_PREMULTIPLIED);
    gdk_texture_downloader_download_into(d, px.data(), static_cast<size_t>(w) * 4);
    gdk_texture_downloader_free(d);
    g_object_unref(t);
    gsk_render_node_unref(node);
    return px;
}

// How far the player's picture is from the clip's at `at`, per colour value: read in another way, by swscale.
double Off(const ClipPlayer& p, const std::wstring& clip, double at) {
    const std::atomic<bool> stop{false};
    ClipPicture want;
    ClipPictureReader reader(clip, p.VideoWidth(), p.VideoHeight());
    REQUIRE(reader.Read((std::max)(0.0, at - 1.0), false, stop, want));
    if (at > 0.0) REQUIRE(reader.Read(at, true, stop, want));
    REQUIRE(want.w == p.VideoWidth());
    REQUIRE(want.h == p.VideoHeight());
    REQUIRE(p.Frame());
    const std::vector<uint8_t> got = Pixels(*p.Frame(), static_cast<int>(want.w), static_cast<int>(want.h));
    double sum = 0.0;
    for (size_t i = 0; i < got.size(); ++i) sum += i % 4 == 3 ? 0 : std::abs(got[i] - want.bgra[i]);
    return sum / static_cast<double>(got.size()) * 4 / 3;
}

// How loud `hz` is in `pcm` (stereo float, left), as the amplitude of a sine.
double Tone(const std::vector<float>& pcm, double hz) {
    double re = 0.0, im = 0.0;
    const size_t n = pcm.size() / 2;
    for (size_t i = 0; i < n; ++i) {
        const double a = 2.0 * 3.14159265358979 * hz * static_cast<double>(i) / 48000.0;
        re += pcm[i * 2] * std::cos(a);
        im += pcm[i * 2] * std::sin(a);
    }
    return n ? 2.0 * std::sqrt(re * re + im * im) / static_cast<double>(n) : 0.0;
}

// ffmpeg's sine is an eighth of full scale.
bool Level(double got, double gain) {
    const bool ok = std::abs(got - 0.125 * gain) < 0.006;
    if (!ok) MESSAGE("got ", got / 0.125, ", want ", gain);
    return ok;
}

}  // namespace

TEST_CASE("clip player: a seek shows exactly the picture of its time, and Play goes on from there") {
    const Quiet quiet;
    const std::wstring clip = TwoTracks();
    const auto p = Opened(clip);
    CHECK(p->Duration() == doctest::Approx(6.0).epsilon(0.02));
    CHECK(p->VideoWidth() == 320);
    CHECK(p->VideoHeight() == 180);
    CHECK_FALSE(p->Playing());
    CHECK(Off(*p, clip, 0.0) < 2.0);

    // Back, forward, one picture on, across keyframes. testsrc2's pictures differ by more than this.
    for (const int frame : {100, 40, 41, 42, 43, 50, 75, 149, 30, 29, 0, 179}) {
        CAPTURE(frame);
        const double at = frame / 30.0;
        SeekTo(*p, at);
        CHECK(p->Position() == doctest::Approx(at));
        CHECK(Off(*p, clip, at) < 2.0);
        if (frame) CHECK(Off(*p, clip, at - 1.0 / 30.0) > 2.0 * Off(*p, clip, at));
    }

    SeekTo(*p, 3.0);
    p->Play();
    CHECK(p->Playing());
    Pump(*p, 0.5);
    CHECK(p->Position() > 3.3);
    CHECK(p->Position() < 3.6);
    p->Pause();
    const double at = p->Position();
    Pump(*p, 0.1);
    CHECK(p->Position() == at);

    // Dragging asks for far more seeks than can be done: the last one counts.
    for (int i = 0; i < 100; ++i) {
        p->Seek(5.0 - i * 0.04);
        p->Tick(320, 180);
    }
    p->Seek(2.0);
    REQUIRE(PumpUntil(*p, [&] { return !p->Seeking(); }));
    CHECK(p->Position() == doctest::Approx(2.0));
    CHECK(Off(*p, clip, 2.0) < 2.0);
}

TEST_CASE("clip player: plays to the end, over again, and on a loop") {
    const Quiet quiet;
    const auto p = Opened(TwoTracks());
    SeekTo(*p, 5.7);
    p->Play();
    REQUIRE(PumpUntil(*p, [&] { return p->Ended(); }, 2.0));
    CHECK_FALSE(p->Playing());
    CHECK(p->Position() == p->Duration());
    CHECK(SoundWakes() == 0);
    SeekTo(*p, 3.0);  // the end stopped it: a look at another place doesn't start it
    CHECK_FALSE(p->Playing());
    Pump(*p, 0.2);
    CHECK(p->Position() == doctest::Approx(3.0));
    SeekTo(*p, 5.8);
    p->Play();
    CHECK(SoundWakes() > 0);
    REQUIRE(PumpUntil(*p, [&] { return p->Ended(); }, 2.0));
    p->Play();
    CHECK(p->Playing());
    Pump(*p, 0.3);
    CHECK(p->Position() < 0.6);

    p->SetLoop(1.0, 1.4);
    SeekTo(*p, 1.2);
    int back = 0;
    double last = p->Position();
    const bool looped = PumpUntil(*p, [&] {
        const double now = p->Position();
        back += now < last - 0.1;
        last = now;
        CHECK(now < 1.45);
        return back == 2;
    }, 4.0);
    CHECK(looped);
    CHECK(p->Playing());
}

TEST_CASE("clip player: a Play and a Seek during loading, speeds, and files that aren't clips") {
    const Quiet quiet;
    const auto p = ClipPlayer::Make();
    REQUIRE(p->Init(nullptr));
    p->SetMuted(true);
    p->SetRate(2.0);
    p->Open(TwoTracks());
    p->Seek(2.0);
    p->Play();
    CHECK(p->Playing());
    REQUIRE(PumpUntil(*p, [&] { return p->GetState() == State::Ready; }));
    const double from = p->Position();
    CHECK(from >= 2.0);
    CHECK(from < 2.2);
    Pump(*p, 0.5);
    CHECK(p->Position() - from > 0.9);
    CHECK(p->Position() - from < 1.2);
    p->Close();
    CHECK(p->GetState() == State::Empty);
    CHECK_FALSE(p->Playing());
    CHECK(p->Frame() == nullptr);

    p->Open(TwoTracks());
    p->Play();
    p->Seek(2.0);
    p->Pause();
    REQUIRE(PumpUntil(*p, [&] { return p->GetState() == State::Ready; }));
    CHECK_FALSE(p->Playing());
    CHECK(p->Position() == doctest::Approx(2.0));
    CHECK(SoundWakes() == 0);

    const std::wstring text = TestOutputPath(L"player_text.mp4");
    std::ofstream(std::filesystem::path(text)) << "no clip";
    CHECK_FALSE(Opened(text, State::Failed)->Error().empty());
    CHECK_FALSE(Opened(TestOutputPath(L"player_none.mp4"), State::Failed)->Error().empty());
}

TEST_CASE("clip player: every kind of picture has the clip's colours and size") {
    const Quiet quiet;
    const std::string bars = "-f lavfi -i smptehdbars=size=320x180:rate=30:duration=1 ";
    const std::string to709 = "-vf scale=out_color_matrix=bt709 -colorspace bt709 -color_primaries bt709 -color_trc bt709 ";
    const std::string x264 = "-c:v libx264 -preset ultrafast ";
    const std::pair<const char*, std::string> clips[] = {
        {"bt709", bars + to709 + x264 + "-pix_fmt yuv420p"},
        {"untagged", bars + x264 + "-pix_fmt yuv420p"},
        {"full", bars + "-vf scale=out_range=pc:out_color_matrix=bt709 -color_range pc -colorspace bt709 " + x264 + "-pix_fmt yuv420p"},
        {"yuv444", bars + to709 + x264 + "-pix_fmt yuv444p"},
        {"tenbit", bars + to709 + "-c:v libx265 -x265-params log-level=none -pix_fmt yuv420p10le"},
        {"small", "-f lavfi -i smptehdbars=size=318x174:rate=30:duration=1 " + to709 + x264 + "-pix_fmt yuv420p"},
        {"bframes", "-f lavfi -i testsrc2=size=320x180:rate=30:duration=1 " + to709 + "-c:v libx264 -bf 3 -pix_fmt yuv420p"},
    };
    for (const auto& [name, args] : clips) {
        CAPTURE(name);
        const std::wstring clip = Made(name, args);
        const auto p = Opened(clip);
        SeekTo(*p, 0.5);
        const double off = Off(*p, clip, 0.5);
        CAPTURE(off);
        CHECK(off < 2.0);
    }
}

TEST_CASE("clip player: a seek to just before a keyframe that later pictures are sorted in front of") {
    const Quiet quiet;
    // Pictures 28 and 29 come after keyframe 30 in the file and need the one before it too.
    const std::wstring clip = Made("open_gop", "-f lavfi -i testsrc2=size=320x180:rate=30:duration=4 -vf scale=out_color_matrix=bt709 -colorspace bt709 "
                                               "-color_primaries bt709 -color_trc bt709 -c:v libx265 -x265-params log-level=none:keyint=30:open-gop=1:bframes=3 -pix_fmt yuv420p");
    const auto p = Opened(clip);
    for (const int frame : {100, 29, 28, 27, 59, 30, 89, 0}) {
        CAPTURE(frame);
        SeekTo(*p, frame / 30.0);
        const double off = Off(*p, clip, frame / 30.0);
        CAPTURE(off);
        CHECK(off < 2.0);
    }
}

// The GPU to decode with: an AMD one, as DrawOnDesktopGpu picks it. Empty without one, or without OMBRA_TEST_GPU.
std::string AmdDevice() {
    if (!std::getenv("OMBRA_TEST_GPU")) return {};
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator("/sys/class/drm", ec)) {
        const std::string name = entry.path().filename().string();
        if (name.starts_with("renderD") && std::filesystem::read_symlink(entry.path() / "device/driver", ec).filename() == "amdgpu") return "/dev/dri/" + name;
    }
    return {};
}

// Whether GTK draws on an AMD GPU: only then does it take pictures laid out the AMD way.
bool GtkDrawsAmdPictures() {
    GdkDmabufFormats* const formats = gdk_display_get_dmabuf_formats(gdk_display_get_default());
    for (gsize i = 0; i < gdk_dmabuf_formats_get_n_formats(formats); ++i) {
        guint32 fourcc = 0;
        guint64 modifier = 0;
        gdk_dmabuf_formats_get_format(formats, i, &fourcc, &modifier);
        if (modifier >> 56 == 2) return true;  // DRM_FORMAT_MOD_VENDOR_AMD
    }
    return false;
}

// Whether what is drawn for `image` is a picture in the GPU's memory.
bool OnGpu(Image& image) {
    GtkSnapshot* const s = gtk_snapshot_new();
    {
        Canvas c = CanvasOn(s);
        c.Draw(image, {0, 0, image.size().width, image.size().height});
    }
    GskRenderNode* const node = gtk_snapshot_free_to_node(s);
    REQUIRE(node);
    const GskRenderNodeType type = gsk_render_node_get_node_type(node);
    REQUIRE((type == GSK_TEXTURE_NODE || type == GSK_TEXTURE_SCALE_NODE));
    const bool on = GDK_IS_DMABUF_TEXTURE(type == GSK_TEXTURE_NODE ? gsk_texture_node_get_texture(node) : gsk_texture_scale_node_get_texture(node));
    gsk_render_node_unref(node);
    return on;
}

TEST_CASE("clip player: decoding on the GPU shows the same pictures, and what it can't decode the CPU does") {
    const std::string device = AmdDevice();
    if (device.empty()) return;
    REQUIRE_MESSAGE(gtk_init_check(), "OMBRA_TEST_GPU needs a running desktop");
    std::setlocale(LC_NUMERIC, "C");  // GTK takes the user's
    if (!GtkDrawsAmdPictures()) {
        MESSAGE("not run: GTK draws on another GPU here");
        return;
    }
    const Quiet quiet;
    struct Device {
        explicit Device(const std::string& path) { SetDecodeDeviceForTest(path); }
        ~Device() {
            SetDecodeDeviceForTest({});
            GpuFailuresForTest().map.good = GpuFailuresForTest().draw.good = -1;
        }
    } const set(device);
    const std::string to709 = "-vf scale=out_color_matrix=bt709 -colorspace bt709 -color_primaries bt709 -color_trc bt709 ";
    const std::string moving = "-f lavfi -i testsrc2=size=1280x720:rate=30:duration=4 " + to709;
    struct Case {
        std::string name, args;
        bool        on_gpu;
    };
    const Case cases[] = {
        {"gpu_h264", moving + kVideo, true},
        {"gpu_1080", "-f lavfi -i testsrc2=size=1920x1080:rate=30:duration=4 " + to709 + kVideo, true},  // coded 1088 high
        {"gpu_hevc10", moving + "-c:v libx265 -preset ultrafast -x265-params log-level=none:keyint=30 -pix_fmt yuv420p10le", true},
        {"gpu_yuv444", moving + "-c:v libx264 -preset ultrafast -g 30 -pix_fmt yuv444p", false},
        {"gpu_crop", moving + kVideo + "-bsf:v h264_metadata=crop_left=32:crop_top=16", false},  // cut off inside the stream
    };
    for (const Case& c : cases) {
        CAPTURE(c.name);
        const std::wstring clip = Made(c.name, c.args);
        const auto p = Opened(clip);
        for (const int frame : {0, 40, 41, 100, 29, 119}) {
            CAPTURE(frame);
            SeekTo(*p, frame / 30.0);
            REQUIRE(p->Frame());
            CHECK(OnGpu(*p->Frame()) == c.on_gpu);
            const double off = Off(*p, clip, frame / 30.0);
            CAPTURE(off);
            CHECK(off < 2.5);
        }
        SeekTo(*p, 0.0);
        p->Play();
        REQUIRE(PumpUntil(*p, [&] { return p->Ended(); }, 6.0));
    }

    const std::wstring clip = Made(cases[0].name, cases[0].args);
    // The GPU gives up while the clip opens, once it is open, or while it plays: the CPU goes on.
    GpuFailures& fail = GpuFailuresForTest();
    for (std::atomic<int>* const good : {&fail.map.good, &fail.draw.good})
        for (const int after : {0, 1, 2, 40}) {
            CAPTURE((good == &fail.map.good ? "map" : "draw"));
            CAPTURE(after);
            *good = after;
            const auto p = Opened(clip);
            CHECK(p->Duration() == doctest::Approx(4.0).epsilon(0.01));
            p->Play();
            REQUIRE(PumpUntil(*p, [&] { return p->Position() > 2.5; }, 6.0));
            CHECK_FALSE(OnGpu(*p->Frame()));
            REQUIRE(PumpUntil(*p, [&] { return p->Ended() && !p->Seeking(); }, 6.0));
            CHECK(Off(*p, clip, 119 / 30.0) < 2.5);
            SeekTo(*p, 1.0);
            CHECK(Off(*p, clip, 1.0) < 2.5);
            *good = -1;
            p->Open(clip);  // the next clip starts on the GPU again
            REQUIRE(PumpUntil(*p, [&] { return p->GetState() == State::Ready; }));
            CHECK(OnGpu(*p->Frame()));
        }

    SetDecodeDeviceForTest("/dev/null");  // a GPU that decodes nothing
    const auto p = Opened(clip);
    SeekTo(*p, 1.0);
    CHECK_FALSE(OnGpu(*p->Frame()));
    CHECK(Off(*p, clip, 1.0) < 2.5);
}

TEST_CASE("clip player: a clip faster than the screen plays evenly after a seek") {
    const Quiet quiet;
    const auto p = Opened(Made("fast", "-f lavfi -i testsrc2=size=1280x720:rate=120:duration=5 -c:v libx264 -preset ultrafast -bf 0 -g 240 -pix_fmt yuv420p"));
    SeekTo(*p, 1.9);  // just before a keyframe
    p->Play();
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    auto due = start, shown = start;
    double worst = 0.0;
    int frames = 0;
    while (Clock::now() - start < std::chrono::milliseconds(2500)) {  // a 60 Hz screen
        if (p->Tick(320, 180)) {
            const auto now = Clock::now();
            worst = (std::max)(worst, std::chrono::duration<double, std::milli>(now - shown).count());
            shown = now;
            ++frames;
        }
        due += std::chrono::microseconds(16667);
        std::this_thread::sleep_until(due);
    }
    CHECK(frames > 130);  // of 150
    CHECK(worst < 120.0);  // the start's 45 ms included
}

TEST_CASE("clip sound: each track at its own level, in file order, from the time asked for") {
    // The last track needs resampling, as a clip from another program can.
    const std::wstring clip = Made("three_tracks", std::string("-f lavfi -i testsrc2=size=320x180:rate=30:duration=6 "
        "-f lavfi -i sine=frequency=400:r=48000:duration=6 -f lavfi -i sine=frequency=800:r=48000:duration=6 "
        "-f lavfi -i sine=frequency=1600:r=44100:duration=6 -map 0:v -map 1:a -map 2:a -map 3:a -c:a aac ") + kVideo);
    const auto gains = std::make_shared<TrackGains>();
    const auto mixer = OpenClipMixer(clip, gains);
    REQUIRE(mixer);
    std::vector<float> pcm(48000 * 2);
    const auto listen = [&](double at) {
        mixer->Seek(std::llround(at * 48000));
        mixer->Read(pcm.data(), 48000);
    };
    listen(1.0);
    CHECK(Level(Tone(pcm, 400), 1.0));
    CHECK(Level(Tone(pcm, 800), 1.0));
    CHECK(Level(Tone(pcm, 1600), 1.0));
    gains->gain[0] = 0.5f;
    gains->gain[1] = 0.0f;
    gains->gain[2] = 1.5f;
    listen(3.0);
    CHECK(Level(Tone(pcm, 400), 0.5));
    CHECK(Level(Tone(pcm, 800), 0.0));
    CHECK(Level(Tone(pcm, 1600), 1.5));
    listen(1.0);  // and back
    CHECK(Level(Tone(pcm, 400), 0.5));
    listen(5.5);  // over the end: half a second of it
    CHECK(Level(Tone(pcm, 400), 0.25));

    CHECK_FALSE(OpenClipMixer(Made("no_sound", std::string("-f lavfi -i testsrc2=size=320x180:rate=30:duration=1 ") + kVideo), gains));
}

TEST_CASE("clip sound: a sound is heard at its time in the clip") {
    // Silent but for a burst from 2.0 to 2.1 s, on the second track of a clip whose first track stops early.
    const std::wstring clip = Made("burst", std::string("-f lavfi -i testsrc2=size=320x180:rate=30:duration=6 -f lavfi -i sine=frequency=440:duration=0.5 "
        "-f lavfi -i \"aevalsrc='if(between(t,2,2.1),0.5*sin(2*PI*1000*t),0)':s=48000:d=6\" -map 0:v -map 1:a -map 2:a -c:a aac ") + kVideo);
    const auto mixer = OpenClipMixer(clip, std::make_shared<TrackGains>());
    REQUIRE(mixer);
    for (const double from : {1.0, 1.9, 0.0}) {
        CAPTURE(from);
        mixer->Seek(std::llround(from * 48000));
        std::vector<float> pcm(static_cast<size_t>((2.5 - from) * 48000) * 2);
        mixer->Read(pcm.data(), static_cast<int64_t>(pcm.size() / 2));
        double first = -1.0;
        for (size_t i = static_cast<size_t>((std::max)(0.0, 1.0 - from) * 48000); i < pcm.size() / 2 && first < 0; ++i)
            if (std::abs(pcm[i * 2]) > 0.2f) first = from + static_cast<double>(i) / 48000;
        CHECK(first == doctest::Approx(2.0).epsilon(0.002));
    }
}

TEST_CASE("clip sound: a clip begins with its picture, also where the file's sound begins earlier") {
    const Quiet quiet;
    for (const char* frames : {"", "-bf 2 "}) {  // the second order of frames shifts the file's own times
        CAPTURE(frames);
        const std::wstring clip = Made(*frames ? "late_picture_b" : "late_picture", std::string("-itsoffset 1 -f lavfi -i testsrc2=size=320x180:rate=30:duration=4 "
            "-f lavfi -i \"aevalsrc='if(between(t,2,2.1),0.5*sin(2*PI*1000*t),0)':s=48000:d=5\" -map 0:v -map 1:a -c:a aac ") + kVideo + frames);
        const auto mixer = OpenClipMixer(clip, std::make_shared<TrackGains>());
        REQUIRE(mixer);
        for (const double from : {0.0, 0.9}) {
            CAPTURE(from);
            mixer->Seek(std::llround(from * 48000));
            std::vector<float> pcm(48000 * 3);
            mixer->Read(pcm.data(), static_cast<int64_t>(pcm.size() / 2));
            double first = -1.0;
            for (size_t i = 0; i < pcm.size() / 2 && first < 0; ++i)
                if (std::abs(pcm[i * 2]) > 0.2f) first = from + static_cast<double>(i) / 48000;
            CHECK(first == doctest::Approx(1.0).epsilon(0.002));
        }
        // The picture counts from the same moment: at 0 its first, a second later its 30th after that.
        const auto p = Opened(clip);
        const std::vector<uint8_t> start = Pixels(*p->Frame(), 320, 180);
        SeekTo(*p, 1.0);
        const std::vector<uint8_t> later = Pixels(*p->Frame(), 320, 180);
        const auto same = Opened(Made(*frames ? "on_time_b" : "on_time", std::string("-f lavfi -i testsrc2=size=320x180:rate=30:duration=4 ") + kVideo + frames));
        CHECK(Pixels(*same->Frame(), 320, 180) == start);
        SeekTo(*same, 1.0);
        CHECK(Pixels(*same->Frame(), 320, 180) == later);
        CHECK(start != later);
    }
}

TEST_CASE("clip sound: a track that starts late or ends early doesn't take the others along") {
    const std::wstring clip = Made("uneven", std::string("-f lavfi -i testsrc2=size=320x180:rate=30:duration=6 "
        "-itsoffset 4 -f lavfi -i sine=frequency=400:r=48000:duration=2 -f lavfi -i sine=frequency=800:r=48000:duration=1 "
        "-f lavfi -i sine=frequency=1600:r=48000:duration=6 -map 0:v -map 1:a -map 2:a -map 3:a -c:a aac ") + kVideo);
    const auto mixer = OpenClipMixer(clip, std::make_shared<TrackGains>());
    REQUIRE(mixer);
    std::vector<float> pcm(48000 * 2);
    struct { double at, late, early; } parts[] = {{4.5, 1.0, 0.0}, {0.0, 0.0, 1.0}, {2.0, 0.0, 0.0}, {0.0, 0.0, 1.0}};
    for (const auto& part : parts) {
        CAPTURE(part.at);
        mixer->Seek(std::llround(part.at * 48000));
        mixer->Read(pcm.data(), 48000);
        CHECK(Level(Tone(pcm, 400), part.late));
        CHECK(Level(Tone(pcm, 800), part.early));
        CHECK(Level(Tone(pcm, 1600), 1.0));
    }
}

TEST_CASE("clip sound: follows the clock, its level at once and a track's soon after") {
    PlayClock clock;
    const auto gains = std::make_shared<TrackGains>();
    ClipSound sound(clock, gains, false);
    sound.SetLevel(0.0f);
    sound.Open(TwoTracks());
    // The clock runs by the test's own time, far in the future, as if PipeWire asked.
    const auto set = [&](double at, int64_t from_ns, double rate, bool running, uint32_t cue) {
        clock.Set({at, from_ns, rate, running, running, cue});
        sound.Wake();
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!sound.ReadyForTest() && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        REQUIRE(sound.ReadyForTest());
    };
    int64_t now = 0;
    std::vector<float> all;
    const auto take = [&](int pieces) {
        all.clear();
        std::vector<float> piece(480 * 2);
        for (int i = 0; i < pieces; ++i) {
            sound.Render(piece.data(), 480, now);
            now += 10'000'000;
            all.insert(all.end(), piece.begin(), piece.end());
            std::this_thread::sleep_for(std::chrono::milliseconds(5));  // the thread decodes on
            sound.Wake();
        }
    };
    now = SteadyNs() + 3'600'000'000'000;
    set(1.0, now, 1.0, false, 1);
    take(5);
    CHECK(Tone(all, 440) == 0.0);  // paused

    set(1.0, now, 1.0, true, 1);
    take(20);
    CHECK(Tone(all, 440) == 0.0);  // muted
    sound.SetLevel(1.0f);
    take(1);  // up in 5 ms
    CHECK(Tone(all, 440) > 0.05);
    take(50);
    CHECK(Level(Tone(all, 440), 1.0));
    CHECK(Level(Tone(all, 880), 1.0));
    gains->gain[0] = 0.0f;
    take(30);  // what was mixed before
    take(50);
    CHECK(Level(Tone(all, 440), 0.0));
    CHECK(Level(Tone(all, 880), 1.0));
    gains->gain[0] = 1.0f;

    // Twice as fast: over twice as soon, and no higher.
    set(1.0, now, 2.0, true, 2);
    take(2);
    take(100);
    CHECK(Tone(all, 440) > 0.11);
    CHECK(Tone(all, 880) > 0.11);
    CHECK(Tone(all, 1760) < 0.01);

    // The clock went on without it: silence, or a jump to the right place, never what is late.
    set(3.0, now, 1.0, true, 3);
    now += 100'000'000;
    take(50);
    CHECK(Level(Tone(all, 440), 1.0));
}

TEST_CASE("clip sound: other speeds keep the pitch and the loudness") {
    for (const double rate : {0.5, 1.5, 2.0}) {
        CAPTURE(rate);
        TimeStretch stretch;
        stretch.Start(rate);
        int64_t read = 0;
        const auto source = [&](float* to, int64_t frames) {
            for (int64_t i = 0; i < frames; ++i, ++read)
                to[i * 2] = to[i * 2 + 1] = static_cast<float>(0.25 * std::sin(2.0 * 3.14159265358979 * 330.0 * static_cast<double>(read) / 48000.0));
        };
        std::vector<float> out(TimeStretch::kHop * 200 * 2);
        for (int i = 0; i < 200; ++i) stretch.Next(out.data() + TimeStretch::kHop * 2 * i, source);
        CHECK(Tone(out, 330) > 0.24);
        CHECK(static_cast<double>(read) / (200.0 * TimeStretch::kHop) == doctest::Approx(rate).epsilon(0.02));
    }
}

TEST_CASE("cut player: goes from part to part without a gap, and never shows what was cut") {
    const Quiet quiet;
    CutPlayer p;
    REQUIRE(p.Init(nullptr));
    p.SetMuted(true);
    p.Open(TwoTracks());
    REQUIRE(PumpUntil(p, [&] { return p.GetState() == State::Ready; }));
    p.SetKept({{0.5, 1.2}, {3.0, 3.6}, {5.0, 5.5}});
    p.Play();
    double held = 0.0, last = -1.0;
    auto moved = std::chrono::steady_clock::now();
    const bool done = PumpUntil(p, [&] {
        const double at = p.Position();
        if (at >= 0.5) {
            const bool kept = at < 1.23 || (at >= 2.99 && at < 3.63) || (at >= 4.99 && at < 5.53);
            CHECK_MESSAGE(kept, "at ", at);
        }
        const auto now = std::chrono::steady_clock::now();
        if (at != last) {
            if (p.SwapsForTest()) held = (std::max)(held, std::chrono::duration<double>(now - moved).count());
            moved = now;
            last = at;
        }
        return p.SwapsForTest() == 4;
    }, 8.0);
    CHECK(done);
    CHECK(p.SecondEngineForTest());
    CHECK(held < 0.05);
    p.Close();
    CHECK(p.GetState() == State::Empty);
}

}  // namespace ombra::test
