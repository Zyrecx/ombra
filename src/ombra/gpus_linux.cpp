#include "ombra/gpus_linux.h"

#include "ombra/util.h"

#include <sys/sysmacros.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>

namespace ombra {

namespace {

namespace fs = std::filesystem;

// The first line; empty when the file isn't there.
std::string Line(const fs::path& file) {
    std::ifstream in(file);
    std::string   line;
    std::getline(in, line);
    return line;
}

uint32_t Hex(const std::string& text) { return static_cast<uint32_t>(std::strtoul(text.c_str(), nullptr, 16)); }

std::vector<fs::path> Folder(const fs::path& folder) {
    std::vector<fs::path> found;
    std::error_code       error;
    for (fs::directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) found.push_back(it->path());
    std::sort(found.begin(), found.end());
    return found;
}

// "15BF,\tC4,\tAMD Radeon 780M Graphics": the chip, its revision, the name it is sold under.
std::string AmdName(const std::string& file, uint32_t device, uint32_t revision) {
    std::ifstream in(file);
    for (std::string line; std::getline(in, line);) {
        unsigned d = 0, r = 0;
        int      name = 0;
        if (std::sscanf(line.c_str(), "%x, %x, %n", &d, &r, &name) == 2 && name > 0 && d == device && r == revision)
            return line.substr(static_cast<size_t>(name));
    }
    return {};
}

// "10de  NVIDIA Corporation", then its devices: "\t2d19  GB206M [GeForce RTX 5060 Max-Q / Mobile]".
std::string PciName(const std::vector<std::string>& files, uint32_t vendor, uint32_t device) {
    for (const std::string& file : files) {
        std::ifstream in(file);
        bool          ours = false;
        for (std::string line; std::getline(in, line);) {
            if (line.empty() || line[0] == '#' || line.starts_with("\t\t")) continue;
            if (line[0] != '\t') {
                if (ours) break;
                ours = Hex(line.substr(0, 4)) == vendor && line.size() > 4 && line[4] == ' ';
            } else if (ours && line.size() > 7 && Hex(line.substr(1, 4)) == device) {
                const std::string name = line.substr(7);
                const size_t      from = name.find('['), to = name.rfind(']');
                return from != std::string::npos && to != std::string::npos && to > from ? name.substr(from + 1, to - from - 1)
                                                                                         : name;
            }
        }
    }
    return {};
}

std::wstring Describe(const GpuFiles& files, uint32_t vendor, uint32_t device, uint32_t revision) {
    const char* const maker = vendor == kVendorNvidia ? "NVIDIA" : vendor == kVendorAmd ? "AMD" : vendor == kVendorIntel ? "Intel" : "GPU";
    std::string       name  = vendor == kVendorAmd ? AmdName(files.amd_names, device, revision) : std::string();
    if (name.empty()) name = PciName(files.pci_names, vendor, device);
    if (name.empty()) {
        char id[16];
        std::snprintf(id, sizeof(id), "%04x:%04x", vendor, device);
        name = id;
    }
    if (!name.starts_with(maker)) name = std::string(maker) + " " + name;
    return WideFromUtf8(name);
}

// The lists are large and a name never changes.
std::wstring Name(const GpuFiles& files, uint32_t vendor, uint32_t device, uint32_t revision) {
    static std::mutex                          mutex;
    static std::map<std::string, std::wstring> known;
    std::lock_guard<std::mutex>                lock(mutex);
    const std::string key = files.amd_names + " " + std::to_string(vendor) + " " + std::to_string(device) + " " + std::to_string(revision);
    auto it = known.find(key);
    if (it == known.end()) it = known.emplace(key, Describe(files, vendor, device, revision)).first;
    return it->second;
}

}  // namespace

std::vector<AdapterFacts> ListGpus(const std::string& connector, const GpuFiles& files) {
    std::vector<AdapterFacts> gpus;
    std::vector<bool>         starts_desktop;
    for (const fs::path& node : Folder(files.drm)) {
        if (!node.filename().string().starts_with("renderD")) continue;
        const fs::path pci = node / "device";
        unsigned       major_id = 0, minor_id = 0;
        if (std::sscanf(Line(node / "dev").c_str(), "%u:%u", &major_id, &minor_id) != 2) continue;
        AdapterFacts gpu;
        gpu.luid.value = makedev(major_id, minor_id);
        gpu.vendor_id  = Hex(Line(pci / "vendor"));
        gpu.software   = gpu.vendor_id == 0;  // not on the PCI bus: a virtual one
        gpu.description = Name(files, gpu.vendor_id, Hex(Line(pci / "device")), Hex(Line(pci / "revision")));
        gpu.asleep       = Line(pci / "power" / "runtime_status") == "suspended";
        // Only amdgpu says; enough to tell an AMD card from the GPU in an AMD processor.
        gpu.dedicated_mb = std::strtod(Line(pci / "mem_info_vram_total").c_str(), nullptr) / (1024.0 * 1024.0);
        for (const fs::path& card : Folder(pci / "drm")) {
            const std::string prefix = card.filename().string() + "-";  // "card1-HDMI-A-1" in "card1"
            if (!prefix.starts_with("card")) continue;
            for (const fs::path& output : Folder(card)) {
                const std::string name = output.filename().string();
                if (name.starts_with(prefix) && Line(output / "enabled") == "enabled")
                    gpu.output_devices.push_back(WideFromUtf8(name.substr(prefix.size())));
            }
        }
        gpus.push_back(std::move(gpu));
        starts_desktop.push_back(Line(pci / "boot_vga") == "1");
    }

    AdapterFacts* owner = nullptr;
    for (AdapterFacts& gpu : gpus)
        for (const std::wstring& output : gpu.output_devices)
            if (!owner && output == WideFromUtf8(connector)) owner = &gpu;
    for (size_t i = 0; i < gpus.size(); ++i)
        if (!owner && starts_desktop[i] && !gpus[i].output_devices.empty()) owner = &gpus[i];
    for (AdapterFacts& gpu : gpus)
        if (!owner && !gpu.output_devices.empty()) owner = &gpu;
    if (owner) owner->owns_target_monitor = true;
    return gpus;
}

std::optional<EncodeAdapter> PickGpu(const std::vector<AdapterFacts>& gpus, std::string_view preference,
                                     const AdapterId* exclude, const AdapterId* game_gpu) {
    if (preference == "cpu") return PickCpuEncodeAdapter(gpus);
    const auto usable = [&](const AdapterFacts& a) {
        return HasHardwareEncoder(a) && !(exclude && SameLuid(a.luid, *exclude));
    };
    // The one with the most memory of its own: a card before the GPU in the processor. Only amdgpu
    // says how much, so between equals the one driving the recorded monitor.
    const auto best = [&](uint32_t vendor, bool awake) -> const AdapterFacts* {
        const AdapterFacts* found = nullptr;
        for (const AdapterFacts& a : gpus)
            if (usable(a) && a.vendor_id == vendor && !(awake && a.asleep) &&
                (!found || a.dedicated_mb > found->dedicated_mb ||
                 (a.dedicated_mb == found->dedicated_mb && a.owns_target_monitor)))
                found = &a;
        return found;
    };
    const AdapterFacts* pick = preference == "nvidia"  ? best(kVendorNvidia, false)
                               : preference == "amd"   ? best(kVendorAmd, false)
                               : preference == "intel" ? best(kVendorIntel, false)
                                                       : nullptr;
    for (const AdapterFacts& a : gpus)
        if (!pick && game_gpu && usable(a) && a.vendor_id == kVendorNvidia && SameLuid(a.luid, *game_gpu)) pick = &a;
    for (const AdapterFacts& a : gpus)
        if (!pick && usable(a) && a.owns_target_monitor) pick = &a;
    if (!pick) pick = best(kVendorNvidia, true);
    if (!pick) pick = best(kVendorAmd, false);
    if (!pick) pick = best(kVendorIntel, false);
    if (!pick) return PickCpuEncodeAdapter(gpus);
    return EncodeAdapter{BackendForVendor(pick->vendor_id), pick->luid, pick->description};
}

}  // namespace ombra
