#include "ombra-ui/drives_linux.h"

#include <doctest/doctest.h>

#include "support/test_env.h"

#include "ombra/util.h"

#include <fstream>
#include <map>

using namespace ombra_ui;
using namespace ombra_ui::drives_detail;

namespace {

constexpr uint64_t kGB = 1ull << 30;

std::vector<Mount> Table() {
    const std::wstring file = ombra::test::TestOutputPath(L"mounts");
    std::ofstream(ombra::NarrowUtf8(file)) << "/dev/nvme0n1p2 / btrfs rw,subvol=/@ 0 0\n"
                                              "proc /proc proc rw 0 0\n"
                                              "/dev/nvme0n1p2 /home btrfs rw,subvol=/@home 0 0\n"
                                              "/dev/nvme0n1p1 /boot vfat rw 0 0\n"
                                              "/dev/loop3 /snap/core squashfs ro 0 0\n"
                                              "nas:/films /mnt/nas nfs4 rw 0 0\n"
                                              "/dev/sda1 /mnt/Old\\040disk ext4 rw 0 0\n"
                                              "/dev/sda1 /srv/again ext4 rw 0 0\n"
                                              "/dev/sdb1 /run/media/me/Stick exfat rw 0 0\n";
    return ReadMounts(ombra::NarrowUtf8(file).c_str());
}

MountFacts Fake(const Mount& m) {
    static const std::map<std::string, MountFacts> kFacts = {
        {"/dev/nvme0n1p2", {"259:2", "nvme0n1", true, 80 * kGB, false}},
        {"/dev/nvme0n1p1", {"259:1", "nvme0n1", false, 3 * kGB, false}},
        {"/dev/sda1", {"8:1", "sda", true, 900 * kGB, true}},
        {"/dev/sdb1", {"8:17", "sdb", true, 60 * kGB, false}},
    };
    const auto facts = kFacts.find(m.source);
    REQUIRE_MESSAGE(facts != kFacts.end(), "looked at " << m.source);  // a network mount could hang
    return facts->second;
}

}  // namespace

TEST_CASE("drives: each local partition once, the home one in Ombra's own folder") {
    const std::vector<Mount> mounts = Table();
    REQUIRE(mounts.size() == 9);
    DriveList list = ChooseDrives(mounts, "/home/me/.local/share/ombra", Fake);
    REQUIRE(list.drives.size() == 2);
    CHECK(list.drives[0].ring_file == L"/home/me/.local/share/ombra/ring.dat");
    CHECK(list.drives[0].free_bytes == 80 * kGB);
    CHECK(list.drives[1].ring_file == L"/mnt/Old disk/Ombra/ring.dat");
    CHECK(list.drives[1].spinning == true);
    CHECK(list.more);  // the stick
}

TEST_CASE("drives: a boot partition on the home drive is no other drive") {
    const std::vector<Mount> mounts = {{"/dev/nvme0n1p2", "/", "btrfs"}, {"/dev/nvme0n1p1", "/boot", "vfat"}};
    const DriveList          list   = ChooseDrives(mounts, "/home/me/.local/share/ombra", Fake);
    CHECK(list.drives.size() == 1);
    CHECK_FALSE(list.more);
}

TEST_CASE("drives: a home folder on something that is no device still counts") {
    const std::vector<Mount> mounts = {{"/dev/sda1", "/", "ext4"}, {"tank/home", "/home", "zfs"}};
    const DriveList          list   = ChooseDrives(mounts, "/home/me/ombra", [](const Mount& m) {
        return m.source == "tank/home" ? MountFacts{"", "", true, 7 * kGB, std::nullopt} : MountFacts{"8:1", "sda", false, kGB, true};
    });
    REQUIRE(list.drives.size() == 1);
    CHECK(list.drives[0].ring_file == L"/home/me/ombra/ring.dat");
    CHECK(list.more);
}

TEST_CASE("drives: one mounted over another hides it") {
    const std::vector<Mount> mounts = {{"/dev/nvme0n1p2", "/", "btrfs"}, {"/dev/sda1", "/mnt/x", "ext4"}, {"/dev/sdb1", "/mnt/x", "ext4"}};
    const DriveList          list   = ChooseDrives(mounts, "/home/me/ombra", Fake);
    REQUIRE(list.drives.size() == 2);
    CHECK(list.drives[1].spinning == false);
    CHECK(list.drives[1].free_bytes == 60 * kGB);
}

TEST_CASE("drives: local storage that can't be used is still known to be there") {
    const Mount root{"/dev/nvme0n1p2", "/", "btrfs"};
    CHECK(ChooseDrives({root, {"tank/data", "/tank", "zfs"}}, "/home/me/ombra", Fake).more);
    CHECK_FALSE(ChooseDrives({root, {"nas:/films", "/mnt/nas", "nfs4"}}, "/home/me/ombra", Fake).more);
    const auto unknown = [&](const Mount& m) { return m.folder == "/" ? Fake(m) : MountFacts{}; };
    CHECK(ChooseDrives({root, {"/dev/sda:/dev/sdb", "/pool", "bcachefs"}}, "/home/me/ombra", unknown).more);
    const auto home = [](const Mount&) { return MountFacts{"", "", true, kGB, std::nullopt}; };
    CHECK_FALSE(ChooseDrives({{"tank/home", "/home", "zfs"}, {"tank/data", "/tank", "zfs"}}, "/home/me/ombra", home).more);
    CHECK(ChooseDrives({root}, "", Fake).drives.empty() == false);
    CHECK(ChooseDrives({root}, "", Fake).drives[0].ring_file == L"/Ombra/ring.dat");
}

TEST_CASE("drives: named after the folder they are mounted on, except the system's and the home one") {
    const std::vector<Mount> mounts = Table();
    CHECK(NameOf(mounts, "/mnt/Old disk/clips", "/home/me") == "Old disk");
    CHECK(NameOf(mounts, "/mnt/nas", "/home/me") == "nas");
    CHECK(NameOf(mounts, "/home/me/Videos", "/home/me").empty());
    CHECK(NameOf(mounts, "/etc", "/home/me").empty());
    CHECK(NameOf(mounts, "/mnt/nasty", "/home/me").empty());  // a folder on /, not in /mnt/nas
}
