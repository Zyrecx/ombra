// A Steam install with Counter-Strike 2 in it, and CS2's side of its live data (cs2_data.h): an
// HTTP client on 127.0.0.1. Nothing here touches the user's Steam or CS2.
#pragma once

#include <cstdint>
#include <string>

namespace ombra::test {

// A fresh fake Steam root under this run's outputs, named by OMBRA_TEST_STEAM_ROOT while it lives.
class FakeSteam {
public:
    explicit FakeSteam(const wchar_t* name, bool with_cs2 = true);
    ~FakeSteam();
    FakeSteam(const FakeSteam&)            = delete;
    FakeSteam& operator=(const FakeSteam&) = delete;

    void InstallCs2();
    // What Steam's uninstall leaves: the folder with the files Steam didn't put there.
    void ForgetCs2();
    // CS2's config file for add-on `id`, and what it holds ("" when it isn't there).
    std::wstring Config(const std::string& id) const;
    std::string  ConfigText(const std::string& id) const;

    std::wstring root;
};

// The value of `key` in a CS2 config file's text; the port in its "uri".
std::string Cs2ConfigValue(const std::string& text, const std::string& key);
uint16_t    Cs2ConfigPort(const std::string& text);

// A state with `round_kills`, as CS2 posts it with `token`.
std::string Cs2State(int round_kills, const std::string& token);
// The request that carries `body`.
std::string Cs2Post(const std::string& body);

// On Windows only, until an add-on can listen on Linux.
class Cs2Client {
public:
    Cs2Client();
    ~Cs2Client();
    Cs2Client(const Cs2Client&)            = delete;
    Cs2Client& operator=(const Cs2Client&) = delete;

    // Tries for 10 s: the add-on may still be starting.
    bool Connect(uint16_t port);
    bool Send(const std::string& bytes);
    // The status of the next answer; 0 when the connection ended or none came in 5 s.
    int Answer();
    // Whether the other side closed the connection (waits 5 s at most).
    bool Closed();

private:
    void        Close();
    uintptr_t   socket_;
    std::string data_;
};

// Holds 127.0.0.1:`port` like another program would.
class PortHolder {
public:
    explicit PortHolder(uint16_t port);
    ~PortHolder();
    PortHolder(const PortHolder&)            = delete;
    PortHolder& operator=(const PortHolder&) = delete;
    bool ok = false;

private:
    uintptr_t socket_;
};

}  // namespace ombra::test
