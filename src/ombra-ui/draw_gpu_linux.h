#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ombra_ui {

// Limits drawing to the GPU the desktop itself draws on. Left alone, GTK's Vulkan takes the first GPU listed: on a
// laptop with two that loads both drivers, wakes a sleeping GPU, and may draw on one the desktop then copies from.
// Works through environment variables, so call it before gtk_init and before any thread starts. A variable the
// user has set stays, and without an answer from the desktop nothing is limited.
void DrawOnDesktopGpu();

// The variables that limit drawing to the GPU with this kernel driver ("amdgpu"), given the folders with the EGL
// vendor files. Empty for a driver it doesn't know.
std::vector<std::pair<std::string, std::string>> DrawVariables(std::string_view driver, const std::vector<std::filesystem::path>& egl_folders);

// What DrawOnDesktopGpu set: a program started from here mustn't inherit it.
const std::vector<std::string>& DrawVariablesSet();
// The environment without those, null-terminated, for posix_spawn. Points into `environ`.
std::vector<char*> ChildEnvironment();

}  // namespace ombra_ui
