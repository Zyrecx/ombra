#include "ombra/crash.h"

#include "ombra/log.h"
#include "ombra/paths.h"

#include <sys/random.h>

#include <cstdio>
#include <cstdlib>

namespace ombra::crash {

// No dumps on Linux so far: the line in the log and the exit code are what a fatal error leaves. Not exit(), which
// runs static destructors under live threads.
void Fatal(const char* reason) {
    Log::Error("fatal: %s", reason);
    std::_Exit(static_cast<int>(kExitDie));
}

std::wstring CrashesDir() {
    const std::wstring& data = Instance().data_dir;
    return data.empty() ? std::wstring() : JoinPath(data, L"crashes");
}

// Without dumps there is nothing to ask about.
std::wstring UnansweredCrash() { return {}; }
void         AnswerCrash(const std::wstring&, bool) {}
void         SetContext(Context, const std::string&) {}

std::string NewReportId() {
    unsigned char bytes[16] = {};
    if (getrandom(bytes, sizeof(bytes), 0) != static_cast<ssize_t>(sizeof(bytes))) return {};
    std::string id;
    for (const unsigned char b : bytes) {
        char hex[3];
        std::snprintf(hex, sizeof(hex), "%02x", b);
        id += hex;
    }
    return id;
}

}  // namespace ombra::crash
