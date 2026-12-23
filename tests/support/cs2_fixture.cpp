#include "support/cs2_fixture.h"

#include "support/test_env.h"

#include "ombra/cs2_data.h"

#include <winsock2.h>
#include <windows.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>

namespace ombra::test {

namespace {

namespace fs = std::filesystem;

constexpr wchar_t kRootVariable[] = L"OMBRA_TEST_STEAM_ROOT";

fs::path Cs2Folder(const std::wstring& root) {
    return fs::path(root) / L"steamapps" / L"common" / L"Counter-Strike Global Offensive";
}

sockaddr_in Loopback(uint16_t port) {
    sockaddr_in at{};
    at.sin_family      = AF_INET;
    at.sin_port        = htons(port);
    at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return at;
}

}  // namespace

FakeSteam::FakeSteam(const wchar_t* name, bool with_cs2) : root(TestOutputPath(std::wstring(L"cs2\\") + name)) {
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(fs::path(root) / L"steamapps");
    if (with_cs2) InstallCs2();
    SetEnvironmentVariableW(kRootVariable, root.c_str());
}

FakeSteam::~FakeSteam() { SetEnvironmentVariableW(kRootVariable, nullptr); }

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

Cs2Client::Cs2Client() : socket_(INVALID_SOCKET) {
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
}

Cs2Client::~Cs2Client() {
    Close();
    WSACleanup();
}

void Cs2Client::Close() {
    if (socket_ != INVALID_SOCKET) closesocket(socket_);
    socket_ = INVALID_SOCKET;
    data_.clear();
}

bool Cs2Client::Connect(uint16_t port) {
    const ULONGLONG   end = GetTickCount64() + 10000;
    const sockaddr_in at  = Loopback(port);
    do {
        Close();
        socket_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (connect(socket_, reinterpret_cast<const sockaddr*>(&at), sizeof(at)) == 0) {
            const DWORD wait = 5000;
            setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&wait), sizeof(wait));
            const BOOL now = TRUE;  // split posts arrive split
            setsockopt(socket_, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&now), sizeof(now));
            return true;
        }
        Sleep(20);
    } while (GetTickCount64() < end);
    Close();
    return false;
}

bool Cs2Client::Send(const std::string& bytes) {
    size_t sent = 0;
    while (sent < bytes.size()) {
        const int n = send(socket_, bytes.data() + sent, static_cast<int>(bytes.size() - sent), 0);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

int Cs2Client::Answer() {
    for (;;) {
        const size_t end = data_.find("\r\n\r\n");  // no answer has a body
        if (end != std::string::npos) {
            const int status = data_.rfind("HTTP/1.1 ", 0) == 0 ? std::atoi(data_.c_str() + 9) : -1;
            data_.erase(0, end + 4);
            return status;
        }
        char      buf[1024];
        const int n = recv(socket_, buf, sizeof(buf), 0);
        if (n <= 0) return 0;
        data_.append(buf, static_cast<size_t>(n));
    }
}

bool Cs2Client::Closed() {
    char      buf[16];
    const int n = recv(socket_, buf, sizeof(buf), 0);
    return n == 0 || (n < 0 && WSAGetLastError() != WSAETIMEDOUT);
}

PortHolder::PortHolder(uint16_t port) {
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
    socket_                = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    const sockaddr_in at   = Loopback(port);
    ok = bind(socket_, reinterpret_cast<const sockaddr*>(&at), sizeof(at)) == 0 && listen(socket_, 1) == 0;
}

PortHolder::~PortHolder() {
    closesocket(socket_);
    WSACleanup();
}

}  // namespace ombra::test
