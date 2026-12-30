// File operations on saved clips shared by ombra-ui's Clips screen and `ombra.exe export`: the
// Recycle Bin (the trash on Linux), replacing an original with its edit, and the lock an export holds on its source.
#pragma once

#include <string>

namespace ombra {

// Moves `path` to the Recycle Bin, silently. An isolated instance (OMBRA_HOME: tests, --drive)
// deletes instead: the user's Recycle Bin is not the sandbox's. True only if the file is gone.
// `owner`: an HWND, unused on Linux. Any thread, whatever its COM apartment.
bool RecycleClip(const std::wstring& path, void* owner = nullptr);

// The original to the Recycle Bin, then `edited` under its name with its creation (Windows only) and write
// times (it keeps its place in the grid and in Explorer). False with both files where they were
// if the original couldn't be recycled; if only the rename fails, the original is in the Recycle
// Bin and the edit keeps its own name. Nothing may hold `src` open.
bool ReplaceWithEdited(const std::wstring& src, const std::wstring& edited);

// The path renaming `clip` to `name` gives: the same folder and extension. Surrounding spaces and
// trailing dots go (as Explorer drops them) and a typed extension isn't doubled. Empty, with `*why` (English,
// marked N_ for translation), when Windows won't take the name or another file has it; `clip`
// itself when nothing changes. A change of case alone is a rename.
std::wstring ClipRenameTarget(const std::wstring& clip, const std::wstring& name, std::wstring* why = nullptr);

// Moves `clip` to `target` (from ClipRenameTarget), never over another file. False with `*why`
// (as above) when it couldn't. Nothing may hold `clip` open.
bool RenameClip(const std::wstring& clip, const std::wstring& target, std::wstring* why = nullptr);

// Held by `ombra.exe export` for as long as it works on a clip, so an overlay opened meanwhile
// leaves that clip alone (no player holding it open, no second edit, no delete). Per instance
// (OMBRA_HOME) and per normalised path.
class ClipBusyLock {
public:
    explicit ClipBusyLock(const std::wstring& clip);
    ~ClipBusyLock();
    ClipBusyLock(const ClipBusyLock&) = delete;
    ClipBusyLock& operator=(const ClipBusyLock&) = delete;

    // This lock made the clip busy: no other was held (a ClipBusy check and the lock in one step).
    bool Alone() const { return alone_; }

private:
    void* handle_ = nullptr;
    bool  alone_  = false;
};

// Whether some process holds a ClipBusyLock on `clip`.
bool ClipBusy(const std::wstring& clip);

}  // namespace ombra
