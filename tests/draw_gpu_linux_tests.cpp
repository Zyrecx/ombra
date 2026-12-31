#include <doctest/doctest.h>

#include "ombra-ui/draw_gpu_linux.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

namespace ombra::test {

using namespace ombra_ui;
namespace fs = std::filesystem;

TEST_CASE("drawing GPU: only the drivers of the desktop's GPU are let in") {
    const fs::path folder = fs::temp_directory_path() / "ombra-tests-egl-vendors";
    fs::create_directories(folder);
    for (const char* const name : {"10_nvidia.json", "50_mesa.json", "README"}) std::ofstream(folder / name) << "{}";
    using Variables = std::vector<std::pair<std::string, std::string>>;
    const std::string mesa = (folder / "50_mesa.json").string(), nvidia = (folder / "10_nvidia.json").string();
    CHECK(DrawVariables("amdgpu", {"/nonexistent", folder}) ==
          Variables{{"VK_LOADER_DRIVERS_SELECT", "radeon*"}, {"__EGL_VENDOR_LIBRARY_FILENAMES", mesa}});
    CHECK(DrawVariables("nvidia", {folder}) ==
          Variables{{"VK_LOADER_DRIVERS_SELECT", "nvidia*"}, {"GSK_RENDERER", "gl"}, {"__EGL_VENDOR_LIBRARY_FILENAMES", nvidia}});
    CHECK(DrawVariables("xe", {folder}).front().second == "intel*");
    CHECK(DrawVariables("amdgpu", {"/nonexistent"}) == Variables{{"VK_LOADER_DRIVERS_SELECT", "radeon*"}});
    CHECK(DrawVariables("", {folder}).empty());
    CHECK(DrawVariables("virtio_gpu", {folder}).empty());
    fs::remove_all(folder);
}

TEST_CASE("drawing GPU: a variable of the user's own reaches programs started from here") {
    setenv("VK_LOADER_DRIVERS_SELECT", "radeon*", 1);
    DrawOnDesktopGpu();  // returns before asking the desktop
    CHECK(DrawVariablesSet().empty());
    bool kept = false;
    const std::vector<char*> child = ChildEnvironment();
    for (const char* const entry : child) kept = kept || (entry && std::string_view(entry) == "VK_LOADER_DRIVERS_SELECT=radeon*");
    CHECK(kept);
    CHECK(child.back() == nullptr);
    unsetenv("VK_LOADER_DRIVERS_SELECT");
}

}  // namespace ombra::test
