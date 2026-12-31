#include "support/test_env.h"

#include "ombra/paths.h"
#include "ombra/util.h"

#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>

#include <fcntl.h>
#include <unistd.h>

namespace ombra::test {

namespace {

std::wstring g_root;

}  // namespace

void InitTestEnvironment() {
    const std::time_t now = std::time(nullptr);
    std::tm           t{};
    localtime_r(&now, &t);
    char stamp[32];
    std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S-", &t);
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / "ombra-tests" / (stamp + std::to_string(getpid()));
    std::filesystem::create_directories(root);
    g_root = WideFromUtf8(root.string());

    // Before anything calls Instance(): it reads OMBRA_HOME once per process.
    setenv("OMBRA_HOME", root.c_str(), 1);
    // Where the pipe's socket goes; a container has none.
    const char* const runtime = std::getenv("XDG_RUNTIME_DIR");
    if (!std::filesystem::is_directory(runtime ? runtime : "/run/user/" + std::to_string(getuid())))
        setenv("XDG_RUNTIME_DIR", root.c_str(), 1);

    std::printf("ombra-tests output: %s\n", root.c_str());
}

const std::wstring& TestRoot() { return g_root; }

std::wstring TestOutputPath(const std::wstring& relative) {
    std::wstring path = JoinPath(g_root, relative);
    for (wchar_t& c : path)
        if (c == L'\\') c = kPathSeparator;
    return path;
}

void SetEnvVar(const char* name, const std::wstring& value) {
    value.empty() ? unsetenv(name) : setenv(name, NarrowUtf8(value).c_str(), 1);
}

size_t PrivateBytes() {
    // proc(5) statm: size resident shared text lib data, in pages; data is the writable private memory.
    size_t field[6] = {};
    std::ifstream statm("/proc/self/statm");
    for (size_t& f : field) statm >> f;
    return field[5] * static_cast<size_t>(sysconf(_SC_PAGESIZE));
}

StdoutSilencer::StdoutSilencer() {
    if (std::getenv("OMBRA_TEST_VERBOSE")) return;
    std::fflush(stdout);
    const int nul = open("/dev/null", O_WRONLY | O_CLOEXEC);
    if (nul < 0) return;
    saved_fd_ = dup(STDOUT_FILENO);
    dup2(nul, STDOUT_FILENO);
    close(nul);
}

StdoutSilencer::~StdoutSilencer() {
    if (saved_fd_ < 0) return;
    std::fflush(stdout);
    dup2(saved_fd_, STDOUT_FILENO);
    close(saved_fd_);
}

}  // namespace ombra::test
