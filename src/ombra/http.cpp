#include "ombra/http.h"

#include "ombra/child_process.h"

#include <utility>

namespace ombra {

std::string RunOmbraChild(const std::vector<std::wstring>& args, WakeEvent::NativeHandle stop, uint32_t timeout_ms, std::string* error) {
    ChildRun run = RunThisExe(args, stop, timeout_ms, /*below_normal=*/true);
    if (run.stopped) *error = "stopped";
    else if (run.timed_out) *error = "timed out";
    else if (!run.error.empty()) *error = run.error;
    return error->empty() ? std::move(run.output) : std::string();
}

std::string OneLine(std::string s) {
    for (char& c : s)
        if (c == '\r' || c == '\n') c = ' ';
    return s;
}

}  // namespace ombra
