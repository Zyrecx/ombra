// The drives a disk replay can go on, and what the overlay calls them. drives_win.cpp and drives_linux.cpp
// each list and name them; drives.cpp chooses.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace ombra_ui {

struct Drive {
    std::wstring        ring_file;   // where the replay's file would go on it
    uint64_t            free_bytes = 0;
    std::optional<bool> spinning;    // a hard drive; empty: it didn't say
};
struct DriveList {
    std::vector<Drive> drives;
    bool               more = false;  // the PC has others, which can't take the file
};
// Local drives that are there from the start and that this user can write to. A USB one counts when the system
// calls it fixed (Windows) or it isn't the desktop that mounts it (Linux).
DriveList ListDrives();

// Where a disk replay should live without asking: a hard drive with twice the room it needs, else the drive
// with the most free space. `why` says which, for the user. Empty: there is no drive.
std::wstring SuggestRingFile(const DriveList& list, int64_t needed, std::wstring* why);

// What the user calls the drive that holds `folder`, which exists: "C:", a share's root, or on Linux the name of
// the folder it is mounted on. Empty when it has no name of its own: Linux's system drive and the one with the home folder.
std::wstring DriveName(const std::wstring& folder);

// "120 GB free on D:" for the drive `folder` is or would be on. Empty when that can't be told.
std::wstring FreeSpaceText(const std::wstring& folder);

}  // namespace ombra_ui
