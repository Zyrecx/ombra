// The overlay's two pipe clients on Linux, against a small engine on a real socket. The Windows ones are in
// ui_tests.cpp ("pipe client") and instance_tests.cpp ("overlay events").

#include <doctest/doctest.h>

#include "ombra-ui/engine_events.h"
#include "ombra-ui/pipe_client.h"
#include "ombra/json.h"
#include "ombra/paths.h"
#include "ombra/protocol.h"
#include "ombra/util.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

using namespace ombra_ui;
using ombra::JsonValue;

namespace {

double MsSince(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}

std::string SocketPath() { return ombra::NarrowUtf8(ombra::Instance().pipe_name); }

int Listen(int backlog = 8) {
    REQUIRE(ombra::Instance().isolated);  // or this would take the user's engine's place
    sockaddr_un at{};
    at.sun_family = AF_UNIX;
    const std::string path = SocketPath();
    REQUIRE(path.size() < sizeof(at.sun_path));
    std::memcpy(at.sun_path, path.c_str(), path.size() + 1);
    unlink(path.c_str());
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    REQUIRE(bind(fd, reinterpret_cast<const sockaddr*>(&at), sizeof(at)) == 0);
    REQUIRE(listen(fd, backlog) == 0);
    return fd;
}

bool SendAll(int fd, const std::string& text) { return send(fd, text.data(), text.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(text.size()); }

std::string Type(const JsonValue& message) {
    const JsonValue* type = message.Find("type");
    return type ? type->str : "";
}

std::string Ok(const JsonValue& message) {
    JsonValue reply = JsonValue::MakeObject();
    reply.Set("id", *message.Find("id"));
    reply.Set("ok", JsonValue::MakeBool(true));
    return ombra::WriteJsonCompact(reply) + "\n";
}

// Answers hello itself and gives every other message to `answer`, which returns false to drop the client.
class Engine {
public:
    using Answer = std::function<bool(int fd, const JsonValue& message)>;
    explicit Engine(Answer answer) : answer_(std::move(answer)), listener_(Listen()) {
        thread_ = std::thread([this] { Serve(); });
    }
    ~Engine() {
        stop_ = true;
        thread_.join();
        close(listener_);
        unlink(SocketPath().c_str());
    }
    int Count(const std::string& type) {
        std::lock_guard<std::mutex> lock(mutex_);
        return static_cast<int>(std::count(heard_.begin(), heard_.end(), type));
    }

private:
    bool Ready(int fd) {
        pollfd wait{fd, POLLIN, 0};
        while (!stop_)
            if (poll(&wait, 1, 10) > 0) return true;
        return false;
    }
    void Serve() {
        while (Ready(listener_)) {
            const int   fd = accept4(listener_, nullptr, nullptr, SOCK_CLOEXEC);
            std::string line;
            for (char c; Ready(fd) && recv(fd, &c, 1, 0) == 1;) {
                if (c != '\n') {
                    line += c;
                    continue;
                }
                const JsonValue message = ombra::ParseJson(line);
                line.clear();
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    heard_.push_back(Type(message));
                }
                if (!(Type(message) == "hello" ? SendAll(fd, Ok(message)) : answer_(fd, message))) break;
            }
            close(fd);
        }
    }

    Answer                   answer_;
    int                      listener_;
    std::atomic<bool>        stop_{false};
    std::mutex               mutex_;
    std::vector<std::string> heard_;
    std::thread              thread_;
};

JsonValue Ask(const char* type) {
    JsonValue message = JsonValue::MakeObject();
    message.Set("type", JsonValue::MakeStr(type));
    return message;
}

class Heard {
public:
    EngineEvents::Post Post() {
        return [this](EngineEvent e) {
            std::lock_guard<std::mutex> lock(mutex_);
            seen_.push_back(e);
            changed_.notify_all();
        };
    }
    bool WaitFor(size_t count) {
        std::unique_lock<std::mutex> lock(mutex_);
        return changed_.wait_for(lock, std::chrono::seconds(5), [&] { return seen_.size() >= count; });
    }
    std::vector<EngineEvent> Seen() {
        std::lock_guard<std::mutex> lock(mutex_);
        return seen_;
    }

private:
    std::mutex               mutex_;
    std::condition_variable  changed_;
    std::vector<EngineEvent> seen_;
};

}  // namespace

TEST_CASE("pipe client: no engine, one that has gone and one with a full queue are waited for") {
    unlink(SocketPath().c_str());
    EnginePipe pipe;
    CHECK(pipe.Open() == EnginePipe::Opened::Absent);
    PipeClient client;
    int        asked = 0;
    CHECK_FALSE(client.Connect(5000, [&] { return ++asked < 3; }));
    CHECK(asked == 3);

    const int gone = Listen(0);
    CHECK(pipe.Open() == EnginePipe::Opened::Yes);
    EnginePipe second;
    EnginePipe::Opened opened = EnginePipe::Opened::Yes;
    std::vector<std::unique_ptr<EnginePipe>> more;  // nobody accepts: the queue fills up
    for (int i = 0; i < 4 && opened == EnginePipe::Opened::Yes; ++i) {
        more.push_back(std::make_unique<EnginePipe>());
        opened = more.back()->Open();
    }
    CHECK(opened == EnginePipe::Opened::Busy);
    close(gone);
    CHECK(second.Open() == EnginePipe::Opened::Absent);  // its file is still there

    bool        connected = false;
    std::thread waiting([&] { connected = client.Connect(5000); });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    std::optional<Engine> engine;
    try {
        engine.emplace([](int fd, const JsonValue& m) { return SendAll(fd, Ok(m)); });
    } catch (...) {  // a REQUIRE in Listen
        waiting.join();
        throw;
    }
    waiting.join();
    CHECK(connected);
    CHECK(client.Hello(2000));
    CHECK(client.Request(Ask("save"), 2000));
}

TEST_CASE("pipe client: a long reply in pieces arrives whole") {
    const std::string text(20'000, 'x');
    Engine            engine([&](int fd, const JsonValue& m) {
        JsonValue reply = JsonValue::MakeObject();
        reply.Set("id", *m.Find("id"));
        reply.Set("text", JsonValue::MakeStr(text));
        const std::string line = ombra::WriteJsonCompact(reply) + "\n";
        for (size_t at = 0; at < line.size(); at += 7000) {
            if (!SendAll(fd, line.substr(at, 7000))) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return true;
    });
    PipeClient client;
    const auto reply = client.Request(Ask("get_config"), 5000);
    REQUIRE(reply);
    CHECK(reply->Find("text")->str == text);
}

TEST_CASE("pipe client: a silent engine ends the wait on time") {
    Engine     engine([](int, const JsonValue&) { return true; });
    PipeClient client;
    REQUIRE(client.Connect(2000));
    REQUIRE(client.Hello(2000));
    const auto before = std::chrono::steady_clock::now();
    CHECK_FALSE(client.Request(Ask("save"), 200));
    CHECK(MsSince(before) >= 199);
    CHECK(MsSince(before) < 1500);
    CHECK_FALSE(client.Connected());  // a late reply must not answer the next request
}

TEST_CASE("pipe client: an engine that drops the connection is asked again, but never to save twice") {
    std::atomic<bool> drop{true};
    Engine            engine([&](int fd, const JsonValue& m) { return !drop.exchange(false) && SendAll(fd, Ok(m)); });
    PipeClient        client;
    CHECK(client.Request(Ask("get_config"), 2000));
    CHECK(engine.Count("get_config") == 2);
    drop = true;
    CHECK_FALSE(client.Request(Ask("save"), 2000));
    CHECK(engine.Count("save") == 1);
    CHECK(client.Request(Ask("save"), 2000));
}

TEST_CASE("pipe client: writing to an engine that has gone fails, and doesn't end the program") {
    const int  listener = Listen();
    EnginePipe pipe;
    REQUIRE(pipe.Open() == EnginePipe::Opened::Yes);
    const int fd = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
    REQUIRE(SendAll(fd, "last"));
    close(fd);
    close(listener);
    unlink(SocketPath().c_str());
    CHECK_FALSE(pipe.Write("hello\n", 1000));
    char buf[16];
    CHECK(pipe.Read(buf, sizeof(buf), 0) == 4);  // what it said before it went still arrives
    CHECK(pipe.Read(buf, sizeof(buf), 1000) == 0);
}

TEST_CASE("pipe client: a write the engine doesn't read ends at its timeout or the stop") {
    const int  listener = Listen();
    EnginePipe pipe;
    REQUIRE(pipe.Open() == EnginePipe::Opened::Yes);
    const std::string much(8 << 20, 'x');
    auto              before = std::chrono::steady_clock::now();
    CHECK_FALSE(pipe.Write(much, 100));
    CHECK(MsSince(before) >= 99);
    CHECK(MsSince(before) < 1500);

    // One that reads, but slowly: still ends on time.
    const int         slow = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
    std::atomic<bool> done{false};
    std::thread       reader([&] {
        std::vector<char> some(64 << 10);
        while (!done) {
            [[maybe_unused]] const ssize_t n = recv(slow, some.data(), some.size(), MSG_DONTWAIT);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    });
    before = std::chrono::steady_clock::now();
    CHECK_FALSE(pipe.Write(std::string(64 << 20, 'x'), 100));
    CHECK(MsSince(before) < 1000);
    done = true;
    reader.join();

    StopSignal stop;
    REQUIRE(stop.Ok());
    CHECK_FALSE(stop.Wait(0));
    before = std::chrono::steady_clock::now();
    std::thread later([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        stop.Set();
    });
    CHECK_FALSE(pipe.Write(much, kNoTimeLimit, &stop));
    later.join();
    CHECK(MsSince(before) < 1500);
    CHECK(stop.Wait(kNoTimeLimit));
    CHECK(stop.Wait(0));  // stays set
    close(slow);
    close(listener);
    unlink(SocketPath().c_str());
}

TEST_CASE("overlay events: batched events are all heard, and a lost engine is found again") {
    Heard        heard;
    EngineEvents events;
    const auto   subscribed = [](int fd, const JsonValue& m) {
        return SendAll(fd, Ok(m) + R"({"type":"event","event":"replay"})" "\n" R"({"type":"event","event":"clip_saved"})" "\n"
                                       R"({"type":"event","event":"game_end"})" "\n");
    };
    const std::vector<EngineEvent> once = {EngineEvent::kConnected, EngineEvent::kReplay, EngineEvent::kGame};
    {
        Engine engine(subscribed);
        events.Start(heard.Post());
        REQUIRE(heard.WaitFor(3));
        CHECK(heard.Seen() == once);
        CHECK(engine.Count("subscribe") == 1);
    }
    REQUIRE(heard.WaitFor(4));
    CHECK(heard.Seen().back() == EngineEvent::kLost);

    Engine again(subscribed);
    REQUIRE(heard.WaitFor(7));
    const auto before = std::chrono::steady_clock::now();
    events.Stop();  // though it waits in a read without a limit
    CHECK(MsSince(before) < 500);
    CHECK_FALSE(events.Running());
    CHECK(heard.Seen().size() == 7);

    events.Start(heard.Post());  // a new start after a stop
    CHECK(heard.WaitFor(10));
    events.Stop();
}
