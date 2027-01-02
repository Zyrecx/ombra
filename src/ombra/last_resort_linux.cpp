#include "ombra/last_resort.h"

#include "ombra/brand.h"
#include "ombra/paths.h"
#include "ombra/util.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>

#include <mntent.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace ombra {

namespace {
// A folder that isn't there, in a place only root may add to (/mnt, /run/media/<user>): where a drive that is
// unplugged or not mounted would be.
bool IsMissingMountPoint(const std::wstring& dir) {
    const std::string path   = NarrowUtf8(dir);
    const size_t      slash  = path.rfind('/');
    struct stat       itself{}, parent{};
    if (slash == std::string::npos || lstat(path.c_str(), &itself) == 0 || errno != ENOENT) return false;
    return stat(slash == 0 ? "/" : path.substr(0, slash).c_str(), &parent) == 0 && parent.st_uid == 0;
}
}  // namespace

FolderRefusal RefusalOf(const FolderCheck& check) {
    if (check.refusal == "full") return FolderRefusal::kFull;
    switch (check.error) {
        case ENOSPC:
        case EDQUOT: return FolderRefusal::kFull;
        case EROFS: return FolderRefusal::kReadOnly;
        case EACCES:
        case EPERM: return check.refusal == "no_folder" && IsMissingMountPoint(check.failed_dir) ? FolderRefusal::kMissing : FolderRefusal::kBlocked;
        // The drive or share isn't there, or its server stopped answering. EIO: it was pulled out while mounted.
        case EIO:
        case ENOENT:
        case ENODEV:
        case ENXIO:
        case ENOTCONN:
        case EHOSTDOWN:
        case EHOSTUNREACH:
        case ETIMEDOUT:
        case ESTALE: return FolderRefusal::kMissing;
        default: return FolderRefusal::kBlocked;
    }
}

std::vector<std::pair<std::string, std::string>> FolderRefusalContext(const FolderCheck& check) {
    if (check.refusal != "no_folder" && check.refusal != "not_writable") return {};
    return {{"volume_read_only", check.volume_read_only < 0 ? "unknown" : check.volume_read_only ? "1" : "0"}};
}

std::string ControlledFolderAccessMode() { return "absent"; }

// A drive's root is where it is mounted, and only some let a user write there.
std::vector<std::wstring> LastResortClipsDirs(uint64_t bytes) {
    if (Instance().isolated) return {JoinPath(Instance().data_dir, L"last-resort-clips")};
    struct Drive {
        uint64_t     room;
        std::string  disk;  // several mounts can be one: btrfs subvolumes, the datasets of a ZFS pool
        std::wstring dir;
    };
    std::vector<Drive> drives;
    FILE* const        mounts = setmntent("/proc/self/mounts", "re");
    if (!mounts) return {};
    mntent            entry{};
    std::vector<char> text(64 * 1024);  // one line: overlay mounts list every layer
    while (getmntent_r(mounts, &entry, text.data(), static_cast<int>(text.size()))) {
        const std::string source = entry.mnt_fsname, root = entry.mnt_dir;
        const bool        zfs    = std::string(entry.mnt_type) == "zfs";
        if (!zfs && (!source.starts_with("/dev/") || source.starts_with("/dev/loop") || source == "/dev/fuse")) continue;
        const std::string disk = zfs ? source.substr(0, source.find('/')) : source;
        // Where the desktop mounts removable drives.
        if (root.starts_with("/run/media/") || root.starts_with("/media/")) continue;
        const std::string dir = (root == "/" ? "" : root) + "/" OMBRA_PRODUCT_NAME;
        struct stat       folder{}, own{};
        struct statvfs    fs{};
        if (stat(root.c_str(), &folder) != 0 || !S_ISDIR(folder.st_mode) || statvfs(root.c_str(), &fs) != 0) continue;
        if (folder.st_mode & S_ISVTX) continue;  // /tmp and /var/tmp: cleaned out by age, open to everyone
        // Its own folder from an earlier time will do where the root itself is closed, but nobody else's.
        const bool there = lstat(dir.c_str(), &own) == 0;
        if (there && (!S_ISDIR(own.st_mode) || own.st_uid != getuid())) continue;
        if (access((there ? dir : root).c_str(), W_OK | X_OK) != 0) continue;
        const uint64_t room = static_cast<uint64_t>(fs.f_bavail) * fs.f_frsize;
        if ((fs.f_flag & ST_RDONLY) || room < bytes) continue;
        if (std::any_of(drives.begin(), drives.end(), [&](const Drive& d) { return d.disk == disk; })) continue;
        drives.push_back({room, disk, WideFromUtf8(dir)});
    }
    endmntent(mounts);
    std::stable_sort(drives.begin(), drives.end(), [](const Drive& a, const Drive& b) { return a.room > b.room; });
    std::vector<std::wstring> dirs;
    for (Drive& d : drives) dirs.push_back(std::move(d.dir));
    return dirs;
}

}  // namespace ombra
