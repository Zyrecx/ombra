#include "support/cs2_fixture.h"

#include "support/test_env.h"

#include "ombra/cs2_data.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>

namespace ombra::test {

namespace {

namespace fs = std::filesystem;

constexpr char kRootVariable[] = "OMBRA_TEST_STEAM_ROOT";

fs::path Cs2Folder(const std::wstring& root) {
    return fs::path(root) / L"steamapps" / L"common" / L"Counter-Strike Global Offensive";
}

}  // namespace

FakeSteam::FakeSteam(const wchar_t* name, bool with_cs2) : root(TestOutputPath(std::wstring(L"cs2\\") + name)) {
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(fs::path(root) / L"steamapps");
    if (with_cs2) InstallCs2();
    SetEnvVar(kRootVariable, root);
}

FakeSteam::~FakeSteam() { SetEnvVar(kRootVariable, L""); }

void FakeSteam::InstallCs2() {
    fs::create_directories(Cs2Folder(root) / L"game" / L"csgo" / L"cfg");
    std::ofstream(fs::path(root) / L"steamapps" / L"appmanifest_730.acf", std::ios::binary)
        << "\"AppState\"\n{\n\t\"appid\"\t\t\"730\"\n\t\"name\"\t\t\"Counter-Strike 2\"\n\t\"StateFlags\"\t\t\"4\"\n"
           "\t\"installdir\"\t\t\"Counter-Strike Global Offensive\"\n}\n";
}

void FakeSteam::ForgetCs2() { fs::remove(fs::path(root) / L"steamapps" / L"appmanifest_730.acf"); }

std::wstring FakeSteam::Config(const std::string& id) const {
    return (Cs2Folder(root) / L"game" / L"csgo" / L"cfg" / Cs2ConfigName(id)).wstring();
}

std::string FakeSteam::ConfigText(const std::string& id) const {
    std::ifstream in(fs::path(Config(id)), std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::string Cs2ConfigValue(const std::string& text, const std::string& key) {
    const std::string name = "\"" + key + "\" \"";
    const size_t      at   = text.find(name);
    if (at == std::string::npos) return {};
    const size_t from = at + name.size();
    return text.substr(from, text.find('"', from) - from);
}

uint16_t Cs2ConfigPort(const std::string& text) {
    constexpr char    kHost[] = "http://127.0.0.1:";
    const std::string uri     = Cs2ConfigValue(text, "uri");
    return uri.rfind(kHost, 0) == 0 ? static_cast<uint16_t>(std::atoi(uri.c_str() + sizeof(kHost) - 1)) : uint16_t{0};
}

std::string Cs2State(int round_kills, const std::string& token) {
    return R"({"provider":{"name":"Counter-Strike: Global Offensive","appid":730,"steamid":"1"},)"
           R"("player":{"steamid":"1","activity":"playing","state":{"health":100,"round_kills":)" +
           std::to_string(round_kills) + R"(}},"auth":{"token":")" + token + R"("}})";
}

std::string Cs2Post(const std::string& body) {
    return "POST / HTTP/1.1\r\nHost: 127.0.0.1\r\nUser-Agent: Valve/Steam HTTP Client 1.0 (730)\r\n"
           "Content-Type: application/json\r\ncontent-length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
}

}  // namespace ombra::test
