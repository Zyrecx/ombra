#pragma once

#include "ombra/config.h"

namespace ombra {

// `ombra.exe export SRC DST START END [--parts START:END,...] [--tracks 1,0,...]`: a frame-exact trim
// (clip_reencode.h), of the parts named if there are any,
// run by ombra-ui as a child so it outlives the overlay and a failure can't take the engine's
// buffer with it. Takes no instance lock, tray or hotkeys. Reports on stdout, one line each,
// flushed: "progress DONE TOTAL", then "done START END" or "error MESSAGE". Exit code 0 on success.
// `--overlay HANDLE` is the overlay's process: if it has exited by the end, nobody saw the result,
// so a toast says it (an isolated instance shows none, toasts.cpp MayShow).
int RunExport(const Config& cfg, int argc, wchar_t** argv);

}  // namespace ombra
