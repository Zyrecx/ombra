// What derived_clip.cpp asks of the system: derived_clip_win.cpp and derived_clip_linux.cpp each answer it.
#pragma once

#include "ombra/files.h"
#include "ombra/wake_event.h"

#include <string>

namespace ombra::derived_clip_detail {

using NativeHandle = WakeEvent::NativeHandle;

// `path` with every link resolved, as the user would write it. Empty when it can't be opened, or isn't a folder
// (`folder`) or a file (not `folder`).
std::wstring FinalPath(const std::wstring& path, bool folder);

// Something has this name, a link to nothing too.
bool NameTaken(const std::wstring& path);

// Removes the temporary files in `dir`, which ends with a separator, that nobody holds open: an engine that ended mid-run left them.
void SweepLeftovers(const std::wstring& dir);

// A new hidden file at `path`. `writer` reads and writes it; `keeper` is Ombra's own hold, which doesn't count as
// writing. Neither is set unless kDone.
enum class Made { kDone, kTaken, kOther };
Made MakeFile(const std::wstring& path, NativeHandle& writer, NativeHandle& keeper);

// Asks whether anyone still has the file open for writing. When nobody has (kNone), new writers are kept out while
// this and `keeper` both live.
class NoWriters {
public:
    enum class State { kNone, kSome, kGone };  // kGone: the file isn't at `path` any more
    NoWriters(const std::wstring& path, NativeHandle keeper);
    ~NoWriters();
    NoWriters(const NoWriters&)            = delete;
    NoWriters& operator=(const NoWriters&) = delete;
    State state() const { return state_; }

private:
    [[maybe_unused]] NativeHandle hold_  = WakeEvent::kNoHandle;  // on Linux `keeper` holds it
    State                         state_ = State::kGone;
};

// Gives the kept file its visible name, never over something else.
Renamed RenameKept(NativeHandle keeper, const std::wstring& from, const std::wstring& to);
// Deletes the kept file, at the latest when its last handle closes.
bool DeleteKept(NativeHandle keeper, const std::wstring& path);
void CloseKeeper(NativeHandle keeper);

}  // namespace ombra::derived_clip_detail
