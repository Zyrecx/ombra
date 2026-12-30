#include "ombra-ui/drives_linux.h"

#include "ombra/brand.h"
#include "ombra/paths.h"
#include "ombra/paths_platform.h"
#include "ombra/util.h"

#include <algorithm>
#include <filesystem>
#include <fstream>

#include <mntent.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <unistd.h>

namespace ombra_ui {

namespace drives_detail {

std::vector<Mount> ReadMounts(const char* file) {
    std::vector<Mount> mounts;
    FILE* const        table = setmntent(file, "re");
    if (!table) return mounts;
    mntent            entry{};
    std::vector<char> text(64 * 1024);  // one line: overlay mounts list every layer
    while (getmntent_r(table, &entry, text.data(), static_cast<int>(text.size()))) mounts.push_back({entry.mnt_fsname, entry.mnt_dir, entry.mnt_type});
    endmntent(table);
    return mounts;
}

static bool IsIn(const std::string& path, const std::string& folder) {
    return folder == "/" || (path.starts_with(folder) && (path.size() == folder.size() || path[folder.size()] == '/'));
}

const Mount* MountOf(const std::vector<Mount>& mounts, const std::string& path) {
    const Mount* found = nullptr;
    for (const Mount& m : mounts)
        // The last of two on the same folder covers the first.
        if (IsIn(path, m.folder) && (!found || m.folder.size() >= found->folder.size())) found = &m;
    return found;
}

// Stands for the disk when the system names none: a ZFS pool ("tank" of "tank/home"), or the whole source.
static std::string DiskNamed(const Mount& m, const MountFacts& facts) {
    if (!facts.disk.empty()) return facts.disk;
    return m.source.starts_with("/") ? m.source : m.source.substr(0, m.source.find('/'));
}

DriveList ChooseDrives(const std::vector<Mount>& mounts, const std::string& data_dir,
                       const std::function<MountFacts(const Mount&)>& look) {
    DriveList                list;
    std::vector<std::string> partitions, disks, others;
    const auto has = [](const std::vector<std::string>& in, const std::string& what) { return std::find(in.begin(), in.end(), what) != in.end(); };
    const auto add = [&](const Mount& m, const MountFacts& facts, const std::string& folder) {
        list.drives.push_back({ombra::JoinPath(ombra::WideFromUtf8(folder), L"ring.dat"), *facts.free_bytes, facts.spinning});
        partitions.push_back(facts.partition);
        disks.push_back(DiskNamed(m, facts));
    };

    const Mount* const own = data_dir.empty() ? nullptr : MountOf(mounts, data_dir);
    if (own) {
        const MountFacts facts = look(*own);
        if (facts.free_bytes) add(*own, facts, data_dir);
    }
    for (const Mount& m : mounts) {
        if (&m == own || MountOf(mounts, m.folder) != &m) continue;  // another one covers it
        if (m.type == "zfs") others.push_back(DiskNamed(m, {}));
        if (!m.source.starts_with("/dev/") || m.source.starts_with("/dev/loop") || m.source == "/dev/fuse") continue;
        const MountFacts facts = look(m);
        if (facts.partition.empty()) others.push_back(DiskNamed(m, facts));  // several devices in one (bcachefs)
        if (facts.partition.empty() || has(partitions, facts.partition)) continue;
        // Mounted by the desktop when the user signs in or opens it: it may not be there yet when the engine starts.
        const bool by_desktop = IsIn(m.folder, "/run/media") || IsIn(m.folder, "/media");
        if (facts.writable && facts.free_bytes && !by_desktop)
            add(m, facts, (m.folder == "/" ? "" : m.folder) + "/" OMBRA_PRODUCT_NAME);
        else
            others.push_back(DiskNamed(m, facts));
    }
    // A boot partition beside the home folder is no other drive.
    list.more = std::any_of(others.begin(), others.end(), [&](const std::string& disk) { return !has(disks, disk); });
    return list;
}

std::string NameOf(const std::vector<Mount>& mounts, const std::string& folder, const std::string& home) {
    const Mount* const m = MountOf(mounts, folder);
    if (!m || m->folder == "/") return {};
    for (const std::string& unnamed : {std::string("/"), home})
        if (const Mount* const system = MountOf(mounts, unnamed); system && system->source == m->source) return {};
    return m->folder.substr(m->folder.rfind('/') + 1);
}

}  // namespace drives_detail

namespace {

using namespace drives_detail;

constexpr char kMounts[] = "/proc/self/mounts";

// `path` without links, also when its end doesn't exist yet.
std::string WithoutLinks(const std::string& path) {
    std::error_code   ec;
    const std::string real = std::filesystem::weakly_canonical(path, ec).string();
    return ec ? path : real;
}

// The disk a partition is on, also through encryption or LVM. A device made of several disks stays itself.
std::filesystem::path PhysicalDisk(std::filesystem::path device) {
    std::error_code ec;
    for (;;) {
        if (std::filesystem::exists(device / "partition", ec)) return device.parent_path();
        std::filesystem::directory_iterator below(device / "slaves", ec), end;
        if (ec || below == end) return device;
        const std::filesystem::path only = below->path();
        if (below.increment(ec); ec || below != end) return device;
        const std::filesystem::path next = std::filesystem::canonical(only, ec);
        if (ec) return device;
        device = next;
    }
}

MountFacts Look(const Mount& m) {
    MountFacts  facts;
    struct stat st{};
    // The device's own number: a btrfs folder's st_dev is a made-up one, which no device has.
    if (m.source.starts_with("/dev/") && stat(m.source.c_str(), &st) == 0 && S_ISBLK(st.st_mode)) {
        facts.partition = std::to_string(major(st.st_rdev)) + ":" + std::to_string(minor(st.st_rdev));
        std::error_code       ec;
        std::filesystem::path disk = std::filesystem::canonical("/sys/dev/block/" + facts.partition, ec);
        if (!ec) {
            disk = PhysicalDisk(disk);
            facts.disk = disk.string();
            int spins  = 0;
            if (std::ifstream(disk / "queue/rotational") >> spins) facts.spinning = spins != 0;
        }
    }
    struct statvfs fs{};
    // No blocks at all: a file system that doesn't count its space.
    if (statvfs(m.folder.c_str(), &fs) == 0 && fs.f_blocks != 0) facts.free_bytes = static_cast<uint64_t>(fs.f_bavail) * fs.f_frsize;
    // Sticky: /tmp and its like, which the system empties.
    facts.writable = access(m.folder.c_str(), W_OK) == 0 && stat(m.folder.c_str(), &st) == 0 && !(st.st_mode & S_ISVTX);
    return facts;
}

}  // namespace

DriveList ListDrives() {
    return ChooseDrives(ReadMounts(kMounts), WithoutLinks(ombra::NarrowUtf8(ombra::Instance().data_dir)), Look);
}

std::wstring DriveName(const std::wstring& folder) {
    return ombra::WideFromUtf8(NameOf(ReadMounts(kMounts), WithoutLinks(ombra::NarrowUtf8(folder)),
                                      WithoutLinks(ombra::paths_detail::UserHome())));
}

}  // namespace ombra_ui
