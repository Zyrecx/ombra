#include "ombra/fullscreen.h"

namespace ombra {

const char* FullscreenFlagName(FullscreenFlag flag) {
    switch (flag) {
        case FullscreenFlag::User:    return "user";
        case FullscreenFlag::Machine: return "machine";
        case FullscreenFlag::None:    break;
    }
    return "none";
}

uint32_t StepExclusive(ExclusiveState& state, uint32_t game_pid, bool exclusive, bool minimized) {
    constexpr int kLooks = 2;  // a mode change passes through either answer
    if (game_pid == 0 || (state.pid != 0 && state.pid != game_pid)) state = {};
    if (game_pid == 0) return 0;
    if (exclusive) {
        state.clear = 0;
        if (state.pending == game_pid) state.pid = game_pid;
        state.pending = game_pid;
        return state.pid;
    }
    state.pending = 0;
    if (state.pid != 0 && !minimized && ++state.clear >= kLooks) state = {};
    return state.pid;
}

}  // namespace ombra
