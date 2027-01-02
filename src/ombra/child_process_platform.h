// The system's side of child_process.h, and how engine.cpp ends itself: child_process_win.cpp and child_process_linux.cpp.
#pragma once

#include <string>
#include <vector>

namespace ombra::child_process_detail {

// At once, past any buffer of ours. A failure is ignored: whoever read it has gone.
void WriteToStdout(const std::string& text);
// Without running anything on the way out.
[[noreturn]] void EndThisProcess(int exit_code);

#ifdef _WIN32
// `args` as one command line that CommandLineToArgvW and the C runtime split back into them.
std::wstring CommandLineOf(const std::vector<std::wstring>& args);
#endif

}  // namespace ombra::child_process_detail
