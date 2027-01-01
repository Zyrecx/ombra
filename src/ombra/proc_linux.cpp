#include "ombra/proc_linux.h"

#include "ombra/files.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string_view>
#include <system_error>

#include <time.h>
#include <unistd.h>

namespace ombra {

std::wstring ProcessImagePath(pid_t pid) {
    std::error_code   ec;
    const std::string program = std::filesystem::read_symlink("/proc/" + std::to_string(pid) + "/exe", ec).string();
    if (ec) return {};
    // What the kernel adds once the file is gone, unless a file really has that name.
    constexpr std::string_view kGone = " (deleted)";
    if (program.ends_with(kGone) && !std::filesystem::exists(program, ec))
        return PathText(program.substr(0, program.size() - kGone.size()));
    return PathText(program);
}

std::optional<double> ProcessAgeSeconds(pid_t pid) {
    std::ifstream file("/proc/" + std::to_string(pid) + "/stat");
    std::string   stat;
    std::getline(file, stat);
    // The program's name, in brackets, may hold spaces and brackets itself; the start is the 20th field after it.
    std::istringstream fields(stat.substr(std::min(stat.size(), stat.rfind(')') + 1)));
    std::string        skipped;
    for (int i = 0; i < 19; ++i) fields >> skipped;
    double   start = 0;
    timespec now{};
    if (!(fields >> start) || clock_gettime(CLOCK_BOOTTIME, &now) != 0) return std::nullopt;
    return static_cast<double>(now.tv_sec) + static_cast<double>(now.tv_nsec) / 1e9 -
           start / static_cast<double>(sysconf(_SC_CLK_TCK));
}

}  // namespace ombra
