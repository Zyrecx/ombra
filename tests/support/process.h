// Runs a child process to completion with stdout/stderr captured, for driving ffmpeg/ffprobe.
#pragma once

#include <string>

namespace ombra::test {

struct ProcessResult {
    bool          launched  = false;
    bool          timed_out = false;
    unsigned long exit_code = 0xFFFFFFFFul;
    std::string   out;
    std::string   err;
};

// `command_line` is the full command line, program first (quote it yourself if it has spaces).
// A timed-out child is terminated.
ProcessResult RunProcess(const std::wstring& command_line, unsigned long timeout_ms = 120000);

inline std::wstring Quote(const std::wstring& arg) { return L"\"" + arg + L"\""; }

// The full path of a program named without its extension: in the folder OMBRA_FFMPEG_DIR names when
// that is set, else on PATH. Empty when it isn't there.
std::wstring FindTool(const std::wstring& name);

}  // namespace ombra::test
