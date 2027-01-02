// The list of GPUs against a made-up sysfs, and the pick over it.

#include <doctest/doctest.h>

#include "support/test_env.h"

#include "ombra/gpus_linux.h"

#include <sys/sysmacros.h>

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

namespace ombra::test {

namespace {

namespace fs = std::filesystem;

void Put(const fs::path& file, const std::string& text) {
    fs::create_directories(file.parent_path());
    std::ofstream(file) << text << "\n";
}

// A laptop: the processor's AMD GPU starts the desktop, the NVIDIA one sleeps until something needs it.
struct Laptop {
    fs::path root;
    GpuFiles files;

    explicit Laptop(const std::wstring& name) : root(fs::path(TestOutputPath(L"gpus")) / name) {
        fs::remove_all(root);
        files = {.drm = (root / "drm").string(), .amd_names = (root / "amdgpu.ids").string(),
                 .pci_names = {(root / "missing.ids").string(), (root / "pci.ids").string()}};
        Put(files.amd_names, "1.0.0\n15BF,\tC1,\tAMD Radeon 760M Graphics\n15BF,\tC4,\tAMD Radeon 780M Graphics");
        Put(files.pci_names[1],
            "# comment\n1002  AMD/ATI\n\t2d19  Wrong maker\n10de  NVIDIA Corporation\n\t2d18  Other\n"
            "\t2d19  GB206M [GeForce RTX 5060 Max-Q / Mobile]\n\t\t17aa 1234  Subsystem\n8086  Intel Corporation");
        Gpu("renderD128", "226:128", "0x1002", "0x15bf", "0xc4", "active", "1");
        Put(Device("renderD128") / "mem_info_vram_total", "536870912");
        Gpu("renderD129", "226:129", "0x10de", "0x2d19", "0xa1", "suspended", "0");
        Output("renderD128", "card1", "eDP-1", true);
        Output("renderD128", "card1", "DP-1", false);
        Output("renderD129", "card0", "HDMI-A-1", false);
        Put(root / "drm" / "version", "drm 1.1.0");
    }

    fs::path Device(const std::string& node) const { return root / "drm" / node / "device"; }
    void     Gpu(const std::string& node, const std::string& number, const std::string& vendor, const std::string& device,
                 const std::string& revision, const std::string& power, const std::string& boot) const {
        Put(root / "drm" / node / "dev", number);
        Put(Device(node) / "vendor", vendor);
        Put(Device(node) / "device", device);
        Put(Device(node) / "revision", revision);
        Put(Device(node) / "power" / "runtime_status", power);
        Put(Device(node) / "boot_vga", boot);
    }
    void Output(const std::string& node, const std::string& card, const std::string& name, bool on) const {
        Put(Device(node) / "drm" / card / (card + "-" + name) / "enabled", on ? "enabled" : "disabled");
    }
    std::vector<AdapterFacts> List(const std::string& connector = "primary") const {
        auto gpus = ListGpus(connector, files);
        REQUIRE(gpus.size() == 2);
        return gpus;
    }
};

std::wstring Picked(const std::vector<AdapterFacts>& gpus, const char* preference, const AdapterId* exclude = nullptr,
                    const AdapterId* game = nullptr) {
    const auto pick = PickGpu(gpus, preference, exclude, game);
    REQUIRE(pick);
    const std::string backend = BackendName(pick->backend);
    return std::wstring(backend.begin(), backend.end()) + L" on " + pick->description;
}

const std::wstring kAmd    = L"VAAPI on AMD Radeon 780M Graphics";
const std::wstring kNvidia = L"NVENC on NVIDIA GeForce RTX 5060 Max-Q / Mobile";

}  // namespace

TEST_CASE("linux gpus: read from sysfs with their names, displays and sleep") {
    const Laptop laptop(L"list");
    const auto   gpus = laptop.List();
    CHECK(gpus[0].description == L"AMD Radeon 780M Graphics");
    CHECK(gpus[0].luid.value == makedev(226, 128));
    CHECK(gpus[0].dedicated_mb == 512);
    CHECK(gpus[0].output_devices == std::vector<std::wstring>{L"eDP-1"});
    CHECK(gpus[0].owns_target_monitor);
    CHECK_FALSE(gpus[0].asleep);
    CHECK(gpus[1].description == L"NVIDIA GeForce RTX 5060 Max-Q / Mobile");
    CHECK(gpus[1].vendor_id == kVendorNvidia);
    CHECK(gpus[1].output_devices.empty());
    CHECK_FALSE(gpus[1].owns_target_monitor);
    CHECK(gpus[1].asleep);

    CHECK(ListGpus("primary", {.drm = (laptop.root / "nothing").string()}).empty());
}

TEST_CASE("linux gpus: the recorded monitor's GPU is the one its connector is on") {
    const Laptop laptop(L"monitor");
    laptop.Output("renderD129", "card0", "HDMI-A-1", true);
    CHECK(laptop.List("HDMI-A-1")[1].owns_target_monitor);
    CHECK(laptop.List("eDP-1")[0].owns_target_monitor);
    CHECK(laptop.List()[0].owns_target_monitor);  // both show something: the desktop's
    laptop.Output("renderD128", "card1", "eDP-1", false);
    CHECK(laptop.List()[1].owns_target_monitor);
}

TEST_CASE("linux gpus: a GPU no list names shows its numbers") {
    const Laptop laptop(L"unnamed");
    laptop.Gpu("renderD129", "226:129", "0x8086", "0x56a0", "0x08", "active", "0");
    CHECK(laptop.List()[1].description == L"Intel 8086:56a0");
}

TEST_CASE("linux gpus: auto never wakes an NVIDIA GPU just to record") {
    const Laptop laptop(L"pick");
    auto         gpus = laptop.List();
    CHECK(Picked(gpus, "auto") == kAmd);
    CHECK(Picked(gpus, "auto", &gpus[0].luid) == L"x264 on AMD Radeon 780M Graphics");
    CHECK(Picked(gpus, "nvidia") == kNvidia);
    CHECK(Picked(gpus, "intel") == kAmd);
    CHECK(Picked(gpus, "cpu") == L"x264 on AMD Radeon 780M Graphics");

    gpus[1].asleep = false;
    CHECK(Picked(gpus, "auto") == kAmd);
    CHECK(Picked(gpus, "auto", nullptr, &gpus[1].luid) == kNvidia);
    CHECK(Picked(gpus, "auto", nullptr, &gpus[0].luid) == kAmd);
    CHECK(Picked(gpus, "auto", &gpus[0].luid) == kNvidia);
    CHECK(Picked(gpus, "auto", &gpus[1].luid, &gpus[1].luid) == kAmd);
    CHECK_FALSE(PickGpu({}, "auto", nullptr, nullptr));
}

TEST_CASE("linux gpus: the CPU encoder captures on a GPU that is awake, whatever the order") {
    const Laptop laptop(L"cpu");
    laptop.Output("renderD128", "card1", "eDP-1", false);  // no display on either
    auto gpus = laptop.List();
    std::swap(gpus[0], gpus[1]);
    REQUIRE(gpus[0].asleep);
    CHECK(Picked(gpus, "cpu") == L"x264 on AMD Radeon 780M Graphics");
}

TEST_CASE("linux gpus: of two Intel GPUs, the one driving the recorded monitor") {
    const Laptop laptop(L"intel");
    laptop.Gpu("renderD128", "226:128", "0x8086", "0x7d55", "0x08", "active", "1");
    fs::remove(laptop.Device("renderD128") / "mem_info_vram_total");
    laptop.Gpu("renderD129", "226:129", "0x8086", "0x56a0", "0x08", "active", "0");
    laptop.Output("renderD129", "card0", "HDMI-A-1", true);
    CHECK(Picked(laptop.List("HDMI-A-1"), "intel") == L"VAAPI on Intel 8086:56a0");
    CHECK(Picked(laptop.List("eDP-1"), "intel") == L"VAAPI on Intel 8086:7d55");
}

}  // namespace ombra::test
