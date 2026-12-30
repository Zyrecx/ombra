// What the engine tells the overlay (engine_events.h).
#pragma once

#include <cstdint>

namespace ombra_ui {

enum class EngineEvent : uintptr_t {  // a message's wParam on Windows
    kConnected,  // subscribed: anything known before now may be stale
    kLost,       // the connection dropped: the engine is gone or restarting
    kReplay,     // the Instant Replay switch changed
    kBuffering,  // footage started or stopped being kept
    kRecording,  // a recording started or stopped
    kGame,       // a game started or ended
    kEncoder,    // the encoder's preset changed, or whether it keeps up
};

}  // namespace ombra_ui
