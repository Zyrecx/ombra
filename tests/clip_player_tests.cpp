// The Clips preview's player (clip_player_win.cpp) on a real Media Foundation engine, on the hardware
// adapter (WARP has no video decode), so that runs with --gpu; the audio mix is checked without one. The clip is ffmpeg's, with two audio
// tracks in one alternate group like a save's Desktop + Mic, and no B-frames like a save (with
// them, a seek right after loading didn't land in this test).

#include <doctest/doctest.h>

#include "support/media_probe.h"
#include "support/process.h"
#include "support/test_env.h"

#include "ombra-ui/clip_player.h"
#include "ombra-ui/mix_source.h"

#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <timeapi.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <memory>
#include <thread>
#include <vector>

namespace ombra::test {

namespace {

using Microsoft::WRL::ComPtr;

// Ticks the player like the overlay's frame timer for `ms`.
void Pump(ombra_ui::ClipPlayer& p, int ms) {
    const ULONGLONG until = GetTickCount64() + ms;
    while (GetTickCount64() < until) {
        p.Tick(320, 180);
        Sleep(8);
    }
}

}  // namespace

TEST_CASE("clip player: the first Play after a seek starts there, not over from 0" * doctest::test_suite("gpu")) {
    const std::wstring clip = TestOutputPath(L"clip_player\\two_tracks.mp4");
    std::filesystem::create_directories(std::filesystem::path(clip).parent_path());
    const ProcessResult made = RunProcess(
        Quote(FfmpegPath()) + L" -nostdin -loglevel error -y -f lavfi -i testsrc2=size=320x180:rate=30:duration=12 "
        L"-f lavfi -i sine=frequency=440:duration=12 -f lavfi -i sine=frequency=660:duration=12 "
        L"-map 0:v -map 1:a -map 2:a -c:v libx264 -bf 0 -g 30 -pix_fmt yuv420p -c:a aac " + Quote(clip));
    REQUIRE(made.exit_code == 0);

    ComPtr<ID3D11Device> device;
    REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                        D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                                        nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, nullptr)));
    const std::unique_ptr<ombra_ui::ClipPlayer> made_player = ombra_ui::ClipPlayer::Make();
    ombra_ui::ClipPlayer& player = *made_player;
    const auto gains = std::make_shared<ombra_ui::TrackGains>();
    REQUIRE(player.Init(device.Get(), gains));
    player.SetMuted(true);
    player.Open(clip);
    for (int i = 0; i < 300 && player.GetState() == ombra_ui::ClipPlayer::State::Loading; ++i) Pump(player, 16);
    REQUIRE(player.GetState() == ombra_ui::ClipPlayer::State::Ready);
    Pump(player, 1500);  // a person looks before seeking

    player.Seek(7.0);
    Pump(player, 300);
    REQUIRE(player.Position() > 6.9);
    player.Play();
    Pump(player, 500);
    CHECK(player.Position() > 6.5);

    // A track switched off while paused costs no seek either.
    player.Pause();
    player.Seek(3.0);
    Pump(player, 300);
    gains->gain[1] = 0.0f;
    player.Play();
    Pump(player, 500);
    CHECK(player.Position() > 2.5);

    // Another clip: nothing to show until its own first picture, never the last one of this clip.
    CHECK(player.Frame());
    player.Open(clip);
    CHECK_FALSE(player.Frame());
    for (int i = 0; i < 300 && !player.Frame(); ++i) Pump(player, 16);
    CHECK(player.Frame());
    player.Close();
}

TEST_CASE("clip player: a clip faster than the screen doesn't freeze after a seek" * doctest::test_suite("gpu")) {
    const std::wstring clip = TestOutputPath(L"clip_player\\fast.mp4");
    std::filesystem::create_directories(std::filesystem::path(clip).parent_path());
    const ProcessResult made = RunProcess(
        Quote(FfmpegPath()) + L" -nostdin -loglevel error -y -f lavfi -i testsrc2=size=1920x1080:rate=120:duration=8 "
        L"-f lavfi -i sine=frequency=440:duration=8 -c:v libx264 -preset ultrafast -bf 0 -g 240 -pix_fmt yuv420p -c:a aac " + Quote(clip));
    REQUIRE(made.exit_code == 0);

    ComPtr<ID3D11Device> device;
    REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                        D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                                        nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, nullptr)));
    const std::unique_ptr<ombra_ui::ClipPlayer> made_player = ombra_ui::ClipPlayer::Make();
    ombra_ui::ClipPlayer& player = *made_player;
    REQUIRE(player.Init(device.Get()));
    player.SetMuted(true);
    player.Open(clip);
    for (int i = 0; i < 300 && player.GetState() == ombra_ui::ClipPlayer::State::Loading; ++i) Pump(player, 16);
    REQUIRE(player.GetState() == ombra_ui::ClipPlayer::State::Ready);
    player.Seek(2.9);  // between two keyframes
    Pump(player, 1000);
    player.Play();

    // A 60 Hz screen's ticks. The first pictures may take a moment; after them none may be long.
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    auto due = start, shown = start;
    double worst = 0.0;
    int frames = 0;
    timeBeginPeriod(1);
    while (Clock::now() - start < std::chrono::milliseconds(3500)) {
        if (player.Tick(320, 180)) {
            const auto now = Clock::now();
            if (++frames > 5) worst = (std::max)(worst, std::chrono::duration<double, std::milli>(now - shown).count());
            shown = now;
        }
        due += std::chrono::microseconds(16667);
        std::this_thread::sleep_until(due);
    }
    timeEndPeriod(1);
    worst = (std::max)(worst, std::chrono::duration<double, std::milli>(Clock::now() - shown).count());
    CHECK(frames > 100);
    CHECK(worst < 200.0);  // the freeze was 350-2000
    player.Close();
}

namespace {

// Hands back what the extension answers, synchronously.
class Answer final : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IMFAsyncCallback> {
public:
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ComPtr<IMFAsyncResult> result;
    ~Answer() override { CloseHandle(done); }
    STDMETHODIMP GetParameters(DWORD*, DWORD*) override { return E_NOTIMPL; }
    STDMETHODIMP Invoke(IMFAsyncResult* r) override {
        result = r;
        SetEvent(done);
        return S_OK;
    }
};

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

}  // namespace

TEST_CASE("clip player: the mix has each track at its own level, in file order") {
    const std::wstring clip = TestOutputPath(L"clip_player\\three_tracks.mp4");
    std::filesystem::create_directories(std::filesystem::path(clip).parent_path());
    // The last track needs resampling, as a clip from another program can.
    const ProcessResult made = RunProcess(
        Quote(FfmpegPath()) + L" -nostdin -loglevel error -y -f lavfi -i testsrc2=size=320x180:rate=30:duration=6 "
        L"-f lavfi -i sine=frequency=400:r=48000:duration=6 -f lavfi -i sine=frequency=800:r=48000:duration=6 "
        L"-f lavfi -i sine=frequency=1600:r=44100:duration=6 -map 0:v -map 1:a -map 2:a -map 3:a "
        L"-c:v libx264 -bf 0 -g 30 -pix_fmt yuv420p -c:a aac " + Quote(clip));
    REQUIRE(made.exit_code == 0);
    REQUIRE(SUCCEEDED(MFStartup(MF_VERSION)));
    {
        const auto gains = std::make_shared<ombra_ui::TrackGains>();
        const auto extension = ombra_ui::MakeMixExtension(gains);
        const auto answer = Microsoft::WRL::Make<Answer>();
        BSTR url = SysAllocString(clip.c_str());
        REQUIRE(SUCCEEDED(extension->BeginCreateObject(url, nullptr, MF_OBJECT_MEDIASOURCE, nullptr, answer.Get(), nullptr)));
        SysFreeString(url);
        REQUIRE(WaitForSingleObject(answer->done, 5000) == WAIT_OBJECT_0);
        ComPtr<IUnknown> object;
        REQUIRE(SUCCEEDED(extension->EndCreateObject(answer->result.Get(), &object)));
        ComPtr<IMFMediaSource> source;
        REQUIRE(SUCCEEDED(object.As(&source)));
        // One picture and one sound: the file's own tracks would play beside the mix.
        ComPtr<IMFPresentationDescriptor> pd;
        REQUIRE(SUCCEEDED(source->CreatePresentationDescriptor(&pd)));
        DWORD streams = 0;
        pd->GetStreamDescriptorCount(&streams);
        CHECK(streams == 2);

        ComPtr<IMFSourceReader> reader;
        REQUIRE(SUCCEEDED(MFCreateSourceReaderFromMediaSource(source.Get(), nullptr, &reader)));
        const DWORD audio = static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM);
        // The picture stays selected, as in the player: the clip's source won't start with nothing selected.
        reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), TRUE);
        const auto listen = [&](double at_s) {
            PROPVARIANT at;
            PropVariantInit(&at);
            at.vt = VT_I8;
            at.hVal.QuadPart = static_cast<LONGLONG>(at_s * 1e7);
            REQUIRE(SUCCEEDED(reader->SetCurrentPosition(GUID_NULL, at)));
            std::vector<float> pcm;
            bool first = true;
            while (pcm.size() < 48000 * 2) {
                DWORD flags = 0;
                LONGLONG time = 0;
                ComPtr<IMFSample> sample;
                if (FAILED(reader->ReadSample(audio, 0, nullptr, &flags, &time, &sample)) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) break;
                if (!sample) continue;
                if (first) CHECK(std::abs(static_cast<double>(time) / 1e7 - at_s) < 0.001);
                first = false;
                ComPtr<IMFMediaBuffer> buffer;
                BYTE* p = nullptr;
                DWORD bytes = 0;
                sample->ConvertToContiguousBuffer(&buffer);
                buffer->Lock(&p, nullptr, &bytes);
                pcm.insert(pcm.end(), reinterpret_cast<float*>(p), reinterpret_cast<float*>(p) + bytes / sizeof(float));
                buffer->Unlock();
            }
            return pcm;
        };
        // ffmpeg's sine is an eighth of full scale.
        const auto level = [](double got, double gain) { return std::abs(got - 0.125 * gain) < 0.006; };
        std::vector<float> pcm = listen(1.0);
        CHECK(level(Tone(pcm, 400), 1.0));
        CHECK(level(Tone(pcm, 800), 1.0));
        CHECK(level(Tone(pcm, 1600), 1.0));
        gains->gain[0] = 0.5f;
        gains->gain[1] = 0.0f;
        gains->gain[2] = 1.5f;
        pcm = listen(3.0);
        CHECK(level(Tone(pcm, 400), 0.5));
        CHECK(level(Tone(pcm, 800), 0.0));
        CHECK(level(Tone(pcm, 1600), 1.5));
        reader.Reset();
        source->Shutdown();
    }
    MFShutdown();
}

}  // namespace ombra::test
