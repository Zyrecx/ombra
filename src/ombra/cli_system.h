// What the command line (cli.cpp) asks of the system: cli_system_win.cpp and cli_system_linux.cpp.
// The console twin links this without the engine, so nothing here may need the log.
#pragma once

#include "ombra/wake_event.h"

#include <ctime>
#include <string>
#include <utility>

namespace ombra::cli {

std::string  Utf8(const std::wstring& w);
std::wstring Wide(const std::string& s);

// To stdout or stderr, in the encoding whoever reads it expects.
enum class Stream { kOut, kErr };
void Emit(Stream to, const std::wstring& text);

std::tm LocalNow();

// A path as the engine needs it: absolute, from this shell's current folder.
std::wstring FullPath(const std::wstring& path);

// What Ctrl+C does while this lives; one at a time.
class OnCtrlC {
public:
    explicit OnCtrlC(const std::wstring& last_words);  // says them on stderr, then ends this process as ever
    OnCtrlC();                                         // ends nothing: Pressed() tells
    ~OnCtrlC();
    OnCtrlC(const OnCtrlC&)            = delete;
    OnCtrlC& operator=(const OnCtrlC&) = delete;

    static bool Pressed();
};

// An engine's process, held to hear when it ends.
class EngineProcess {
public:
    // The engine beside this program, with no console, no open files of ours (who reads this command's
    // output must not wait on the engine) and out of reach of the shell's Ctrl+C. Empty when it can't:
    // `error` says why.
    static EngineProcess Start(std::wstring& error);
    static EngineProcess Open(unsigned long pid);  // empty when it has gone or isn't ours to watch

    EngineProcess() = default;
    EngineProcess(EngineProcess&& o) noexcept
        : handle_(std::exchange(o.handle_, WakeEvent::kNoHandle)), pid_(std::exchange(o.pid_, 0)) {}
    EngineProcess& operator=(EngineProcess&&) = delete;
    ~EngineProcess();

    // One that Start made but can't watch is still one: its WaitForEnd then never sees the end.
    explicit operator bool() const { return pid_ != 0 || handle_ != WakeEvent::kNoHandle; }
    bool         WaitForEnd(unsigned long timeout_ms) const;
    std::wstring HowItEnded() const;  // "exit code 1", of one that Start made and that has ended

private:
    WakeEvent::NativeHandle handle_ = WakeEvent::kNoHandle;
    unsigned long           pid_    = 0;  // of one that Start made
};

}  // namespace ombra::cli
