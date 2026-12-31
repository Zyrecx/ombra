// A file's identity on Linux: its inode number and the moment it was made, since a number goes to a new file once
// the old one is deleted. Only root may open a file by its number, so a moved one is looked for near where it was.
#include "ombra/open_recording.h"

#include "ombra/util.h"

#include <cstdio>
#include <cstring>

#include <dirent.h>
#include <fcntl.h>
#include <linux/magic.h>
#include <sys/stat.h>
#include <sys/vfs.h>

namespace ombra {

namespace {

// File systems that keep a file's number and birth time across a remount. FAT, exFAT and most network ones make
// numbers up as they go: an id from those would say "gone" about a file that is still there.
bool KeepsNumbers(const char* path) {
    struct statfs fs{};
    if (statfs(path, &fs) != 0) return false;
    switch (static_cast<uint32_t>(fs.f_type)) {
        case EXT4_SUPER_MAGIC:
        case BTRFS_SUPER_MAGIC:
        case XFS_SUPER_MAGIC:
        case F2FS_SUPER_MAGIC:
        case BCACHEFS_SUPER_MAGIC:
        case TMPFS_MAGIC:
        case 0x7366746e:  // ntfs3
        case 0x2fc12fc1:  // zfs
            return true;
        default: return false;
    }
}

// "<inode, hex>:<birth time, seconds.nanoseconds>"; empty when it has none.
std::string IdOf(const std::string& path, int flags) {
    struct statx st{};
    if (statx(AT_FDCWD, path.c_str(), flags, STATX_INO | STATX_BTIME | STATX_TYPE, &st) != 0) return {};
    if (!(st.stx_mask & STATX_BTIME) || !S_ISREG(st.stx_mode)) return {};
    char text[64];
    snprintf(text, sizeof text, "%llx:%lld.%09u", static_cast<unsigned long long>(st.stx_ino),
             static_cast<long long>(st.stx_btime.tv_sec), st.stx_btime.tv_nsec);
    return text;
}

// The file `id` names in `folder`; also in the folders directly inside it when `deeper`.
std::string FindIn(const std::string& folder, unsigned long long inode, const std::string& id, bool deeper) {
    DIR* const dir = opendir(folder.c_str());
    if (!dir) return {};
    std::string found;
    std::vector<std::string> inside;
    while (const dirent* e = readdir(dir)) {
        const std::string path = folder + (folder.ends_with('/') ? "" : "/") + e->d_name;
        if (e->d_ino == inode && IdOf(path, AT_SYMLINK_NOFOLLOW) == id) {
            found = path;
            break;
        }
        if (!deeper || strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        struct stat st{};
        if (e->d_type == DT_DIR || (e->d_type == DT_UNKNOWN && lstat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode)))
            inside.push_back(path);
    }
    closedir(dir);
    for (size_t i = 0; found.empty() && i < inside.size(); ++i) found = FindIn(inside[i], inode, id, false);
    return found;
}

}  // namespace

std::string FileIdAt(const std::wstring& path) {
    const std::string name = NarrowUtf8(path);
    return KeepsNumbers(name.c_str()) ? IdOf(name, 0) : std::string{};
}

std::optional<std::wstring> PathOfFileId(const std::wstring& near_path, const std::string& file_id) {
    unsigned long long inode = 0;
    if (sscanf(file_id.c_str(), "%llx:", &inode) != 1 || file_id.find(':') == std::string::npos) return std::wstring{};
    if (FileIdAt(near_path) == file_id) return near_path;
    const std::string path  = NarrowUtf8(near_path);
    const size_t      slash = path.rfind('/');
    // The folder and those in it: where a recording's first part goes when it is cut.
    const std::string found =
        FindIn(slash == std::string::npos ? "." : slash == 0 ? "/" : path.substr(0, slash), inode, file_id, true);
    if (found.empty()) return std::nullopt;  // deleted, moved further, or on a drive not mounted yet
    return WideFromUtf8(found);
}

}  // namespace ombra
