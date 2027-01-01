// The sound devices and the programs making sound now, for Settings' pickers.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace ombra {

// A program making sound right now, for the audio panel's card list (list_audio_sessions pipe query).
// ProcessLoopbackTarget (audio.h) is the other half: this finds programs, that records one.
struct AudioSessionInfo {
    uint32_t    pid = 0;
    std::string exe_name;  // bare filename, e.g. "discord.exe" -- empty if the owning process
                            // couldn't be opened (PROCESS_QUERY_LIMITED_INFORMATION denied)
    std::string path;       // full image path, empty under the same condition as exe_name
    std::string display_name;  // controller.h's ReadVersionResourceName(path), e.g. "Discord" for
                                // discord.exe -- the same FileDescription Windows' own Volume Mixer
                                // shows. Falls back to exe_name (never empty when exe_name isn't).
};
// Enumerates active sessions on the default render endpoint via IAudioSessionManager2 (deduped by
// PID -- one process can own several sessions, e.g. multiple tabs), skipping the system-sounds
// session. Never die()s: this backs a Settings picker, same "routine, retryable, must survive
// failure" contract as EnumerateAllMonitors/EnumerateCapturableWindows (capture_picker.h) -- an empty
// vector is returned on any COM/WASAPI failure, not an error out-param, since there's no
// distinction a caller could usefully act on beyond "nothing to show right now". Must be called
// with COM already initialized MTA on the caller's thread, same contract as
// CaptureWindowThumbnailToPng (capture_picker.h).
std::vector<AudioSessionInfo> ListActiveAudioSessions();

struct AudioDeviceInfo {
    std::string id;     // IMMDevice::GetId() UTF-8, what AudioSourceSpec::device/AudioEndpoint::
                         // device_id store -- stable across reboots, tied to the physical endpoint.
    std::string name;   // PKEY_Device_FriendlyName UTF-8, e.g. "Speakers (Realtek Audio)"
    bool        is_default = false;  // eConsole's current default endpoint for this direction
};
// Every active (DEVICE_STATE_ACTIVE) render endpoint (`input` false: the Desktop device picker) or
// capture endpoint (`input` true: the Mic device picker) -- same never-die()s/empty-on-failure
// contract as ListActiveAudioSessions above. Must be called with COM already initialized MTA on the
// caller's thread.
std::vector<AudioDeviceInfo> ListAudioDevices(bool input);

}  // namespace ombra
