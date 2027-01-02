#include "ombra/crash.h"

#include "ombra/log.h"
#include "ombra/paths.h"
#include "ombra/util.h"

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
// Nothing is sent from Linux so far, so nothing reads whether it may be.
void         SetSharingEnabled(bool, bool) {}

std::string NewReportId() { return RandomHex(16); }

}  // namespace ombra::crash
