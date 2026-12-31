// The system's part of `--drive` (driver.cpp): driver_win.cpp and driver_linux.cpp.
#pragma once

#include <string>

namespace ombra_ui {

// The isolated engine a script started. Ends only when told to: --keep leaves it running.
class DriverEngine {
public:
    DriverEngine() = default;
    ~DriverEngine();
    DriverEngine(const DriverEngine&) = delete;
    DriverEngine& operator=(const DriverEngine&) = delete;

    // It inherits OMBRA_HOME (paths.h). False: `error` says why.
    bool          Start(const std::wstring& program, std::string& error);
    unsigned long Pid() const;
    std::string   ExitCode() const;  // for a message
    void          WaitOrEnd(int ms);  // it was asked to end; made to after `ms`. Nothing if none was started here.

private:
    void* process_ = nullptr;
};

// Frames drawn without the GPU, before the host is made.
void DrawWithoutGpu();

}  // namespace ombra_ui
