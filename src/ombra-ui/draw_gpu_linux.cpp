#include "ombra-ui/draw_gpu_linux.h"

#include "ombra/log.h"

#include "linux-dmabuf-v1-client-protocol.h"

#include <sys/sysmacros.h>
#include <sys/types.h>
#include <unistd.h>
#include <wayland-client.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <optional>

namespace ombra_ui {
namespace {

std::vector<std::string> g_set;
std::string              g_decode;

struct Asked {
    zwp_linux_dmabuf_v1* dmabuf = nullptr;
    std::optional<dev_t> device;
};

void OnGlobal(void* data, wl_registry* registry, uint32_t name, const char* interface, uint32_t version) {
    // 4 is the first that names the GPU, and 6 stops naming it.
    if (std::strcmp(interface, zwp_linux_dmabuf_v1_interface.name) == 0 && version >= 4)
        static_cast<Asked*>(data)->dmabuf = static_cast<zwp_linux_dmabuf_v1*>(
            wl_registry_bind(registry, name, &zwp_linux_dmabuf_v1_interface, std::min(version, 5u)));
}

void OnMainDevice(void* data, zwp_linux_dmabuf_feedback_v1*, wl_array* device) {
    dev_t id;
    if (device->size != sizeof id) return;
    std::memcpy(&id, device->data, sizeof id);
    static_cast<Asked*>(data)->device = id;
}

constexpr wl_registry_listener kRegistry{OnGlobal, [](void*, wl_registry*, uint32_t) {}};

constexpr zwp_linux_dmabuf_v1_listener kDmabuf{
    [](void*, zwp_linux_dmabuf_v1*, uint32_t) {},
    [](void*, zwp_linux_dmabuf_v1*, uint32_t, uint32_t, uint32_t) {},
};

constexpr zwp_linux_dmabuf_feedback_v1_listener kFeedback{
    [](void*, zwp_linux_dmabuf_feedback_v1*) {},
    [](void*, zwp_linux_dmabuf_feedback_v1*, int32_t fd, uint32_t) { close(fd); },
    OnMainDevice,
    [](void*, zwp_linux_dmabuf_feedback_v1*) {},
    [](void*, zwp_linux_dmabuf_feedback_v1*, wl_array*) {},
    [](void*, zwp_linux_dmabuf_feedback_v1*, wl_array*) {},
    [](void*, zwp_linux_dmabuf_feedback_v1*, uint32_t) {},
};

// The GPU the desktop draws on, asked over a connection of its own: GTK's comes with gtk_init, too late.
std::optional<dev_t> DesktopGpu() {
    wl_display* const display = wl_display_connect(nullptr);
    if (!display) return {};
    Asked              asked;
    wl_registry* const registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &kRegistry, &asked);
    if (wl_display_roundtrip(display) >= 0 && asked.dmabuf) {
        zwp_linux_dmabuf_v1_add_listener(asked.dmabuf, &kDmabuf, nullptr);
        zwp_linux_dmabuf_feedback_v1* const feedback = zwp_linux_dmabuf_v1_get_default_feedback(asked.dmabuf);
        zwp_linux_dmabuf_feedback_v1_add_listener(feedback, &kFeedback, &asked);
        wl_display_roundtrip(display);
        zwp_linux_dmabuf_feedback_v1_destroy(feedback);
    }
    if (asked.dmabuf) zwp_linux_dmabuf_v1_destroy(asked.dmabuf);
    wl_registry_destroy(registry);
    wl_display_disconnect(display);
    return asked.device;
}

std::string KernelDriver(dev_t device) {
    std::error_code   ec;
    const std::string id = std::to_string(major(device)) + ":" + std::to_string(minor(device));
    return std::filesystem::read_symlink("/sys/dev/char/" + id + "/device/driver", ec).filename().string();
}

// "/dev/dri/renderD129"; the desktop may have named the GPU's other device file.
std::string RenderNode(dev_t device) {
    std::error_code   ec;
    const std::string id = std::to_string(major(device)) + ":" + std::to_string(minor(device));
    for (std::filesystem::directory_iterator it("/sys/dev/char/" + id + "/device/drm", ec), end; !ec && it != end; it.increment(ec))
        if (const std::string name = it->path().filename().string(); name.starts_with("renderD")) return "/dev/dri/" + name;
    return {};
}

}  // namespace

std::vector<std::pair<std::string, std::string>> DrawVariables(std::string_view driver, const std::vector<std::filesystem::path>& egl_folders) {
    // The start of the Vulkan driver's file name, as radeon_icd.json. With no such file GTK draws with OpenGL.
    const char* const vulkan = driver == "amdgpu"                     ? "radeon*"
                               : driver == "nvidia"                   ? "nvidia*"
                               : driver == "i915" || driver == "xe"   ? "intel*"
                               : driver == "nouveau"                  ? "nouveau*"
                                                                      : nullptr;
    if (!vulkan) return {};
    std::vector<std::pair<std::string, std::string>> out{{"VK_LOADER_DRIVERS_SELECT", vulkan}};
    // GTK prefers Vulkan. NVIDIA's opens the overlay about 100 ms later than its OpenGL and takes more memory;
    // AMD's opens as fast as OpenGL in less memory. Intel's wasn't measured.
    if (driver == "nvidia") out.emplace_back("GSK_RENDERER", "gl");
    const std::string_view vendor = driver == "nvidia" ? "nvidia" : "mesa";
    for (const std::filesystem::path& folder : egl_folders) {
        std::error_code ec;
        for (std::filesystem::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
            if (it->path().extension() != ".json" || it->path().filename().string().find(vendor) == std::string::npos) continue;
            out.emplace_back("__EGL_VENDOR_LIBRARY_FILENAMES", it->path().string());
            return out;
        }
    }
    return out;
}

void DrawOnDesktopGpu() {
    for (const char* const name : {"VK_DRIVER_FILES", "VK_ICD_FILENAMES", "VK_LOADER_DRIVERS_SELECT", "VK_LOADER_DRIVERS_DISABLE",
                                   "__EGL_VENDOR_LIBRARY_FILENAMES", "__EGL_VENDOR_LIBRARY_DIRS", "GSK_RENDERER"})
        if (std::getenv(name)) return;
    const std::optional<dev_t> gpu    = DesktopGpu();
    const std::string          driver = gpu ? KernelDriver(*gpu) : std::string();
    for (const auto& [name, value] : DrawVariables(driver, {"/etc/glvnd/egl_vendor.d", "/usr/share/glvnd/egl_vendor.d"})) {
        setenv(name.c_str(), value.c_str(), 1);
        g_set.push_back(name);
    }
    if (driver == "amdgpu") g_decode = RenderNode(*gpu);
    ombra::Log::Info("overlay: the desktop draws on %s%s", driver.empty() ? "a GPU it didn't name" : driver.c_str(),
                     g_set.empty() ? ", drawing isn't limited to it" : "");
}

const std::string& DecodeDevice() { return g_decode; }
void SetDecodeDeviceForTest(std::string path) { g_decode = std::move(path); }

GpuFailures& GpuFailuresForTest() {
    static GpuFailures failures;
    return failures;
}

const std::vector<std::string>& DrawVariablesSet() { return g_set; }

std::vector<char*> ChildEnvironment() {
    std::vector<char*> out;
    for (char** at = environ; at && *at; ++at) {
        const std::string_view entry(*at);
        if (std::find(g_set.begin(), g_set.end(), entry.substr(0, entry.find('='))) == g_set.end()) out.push_back(*at);
    }
    out.push_back(nullptr);
    return out;
}

}  // namespace ombra_ui
