// Ombra's UI program as the engine starts it, for a toast or the on-screen panels, and what a toast's
// process is told while it runs: ui_process_win.cpp and ui_process_linux.cpp.
#pragma once

#include "ombra/panel_child.h"
#include "ombra/save_toast.h"

#include <functional>
#include <memory>
#include <string>

namespace ombra {

// How a save ended, as its toast tells them apart. kElsewhere: saved, but not in the usual folder.
enum class SaveToastResult { kSaved, kNothingNew, kFailed, kElsewhere };

// What one toast's process reads, and for a save's the signals it waits for. Closing it here takes
// nothing from a process that already has it.
class ToastChannel {
public:
    virtual ~ToastChannel() = default;
    // Changes what the toast reads. False, and logged, when it couldn't be reached.
    virtual bool Write(const std::function<void(SaveToastInfo&)>& change) = 0;
    // A save's only: what Write changed is no result (the clip's end or its apps).
    virtual void TellChanged() = 0;
    // A save's only: it ended. What Write did before this is there when the toast wakes.
    virtual void TellResult(SaveToastResult result) = 0;
};
// For a toast that waits for a save. It also sees this engine end, so a crash mid-save resolves it.
// Null, and logged, when the system refuses.
std::unique_ptr<ToastChannel> OpenSaveToastChannel();
// For a one-shot toast that only reads. Null, and logged, when the system refuses.
std::unique_ptr<ToastChannel> OpenInfoToastChannel();

// A toast's process. Letting go of it leaves the toast running.
class ToastProcess {
public:
    virtual ~ToastProcess() = default;
    virtual bool Running() const = 0;
    virtual void End() = 0;  // at once; nothing if it already ended
};
// Starts the UI program with `--toast ARGS`. `channel` (may be null) goes with it and is named on its
// command line. Null, and logged, when it didn't start.
std::unique_ptr<ToastProcess> StartToast(const std::wstring& args, ToastChannel* channel);

// Starts the UI program drawing the panels it reads from `feed` (PanelChild::Launch).
PanelChild::Handle StartPanelsUi(PanelChild::Handle feed);

}  // namespace ombra
