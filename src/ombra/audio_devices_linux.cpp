#include "ombra/audio_devices.h"

namespace ombra {

// TODO: ask PipeWire, once the engine records sound on Linux.
std::vector<AudioSessionInfo> ListActiveAudioSessions() { return {}; }
std::vector<AudioDeviceInfo>  ListAudioDevices(bool) { return {}; }

}  // namespace ombra
