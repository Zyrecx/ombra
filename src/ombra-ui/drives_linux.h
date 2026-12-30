// The parts of drives_linux.cpp that decide, apart from what they ask the system, for the tests.
#pragma once

#include "ombra-ui/drives.h"

#include <functional>
#include <string>
#include <vector>

namespace ombra_ui::drives_detail {

struct Mount {
    std::string source;  // "/dev/sda1", "server:/share"
    std::string folder;
    std::string type;  // "ext4"
};
// From a file in the form of /proc/self/mounts, in its order.
std::vector<Mount> ReadMounts(const char* file);

// The mount that holds `path`, which is absolute and has no links in it. Null if none does.
const Mount* MountOf(const std::vector<Mount>& mounts, const std::string& path);

struct MountFacts {
    std::string             partition;  // the same for two mounts of one partition; empty: not known
    std::string             disk;       // the same for two partitions of one disk; empty: not known
    bool                    writable = false;  // by this user, and not a folder for temporary files
    std::optional<uint64_t> free_bytes;
    std::optional<bool>     spinning;
};
// `data_dir`: Ombra's own data folder, which takes the file on its own drive, by its path without links.
// `look` is only called for that drive and for local disks: a network one that has gone away would hang it.
DriveList ChooseDrives(const std::vector<Mount>& mounts, const std::string& data_dir,
                       const std::function<MountFacts(const Mount&)>& look);

std::string NameOf(const std::vector<Mount>& mounts, const std::string& folder, const std::string& home);

}  // namespace ombra_ui::drives_detail
