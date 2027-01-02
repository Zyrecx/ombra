// The pipe server (pipe.h) over the instance's real pipe or socket, on both systems, no GPU and no engine.

#include <doctest/doctest.h>

#include "support/raw_pipe.h"

#include "ombra/addon_manifest.h"
#include "ombra/app_name.h"
#include "ombra/json.h"
#include "ombra/pipe.h"
#include "ombra/protocol.h"
#include "ombra-ui/engine_events.h"
#include "ombra-ui/pipe_client.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace ombra::test {

using namespace std::chrono_literals;

namespace {

using Clock = std::chrono::steady_clock;

JsonValue Request(const char* type, double id) {
    JsonValue r = JsonValue::MakeObject();
    r.Set("type", JsonValue::MakeStr(type));
    r.Set("id", JsonValue::MakeNum(id));
    return r;
}

JsonValue Hello(int version = kProtocolVersion, double id = 1) {
    JsonValue r = Request("hello", id);
    r.Set("v", JsonValue::MakeNum(version));
    return r;
}

bool OkIs(const JsonValue& resp, bool want) {
    const JsonValue* ok = resp.Find("ok");
    return ok && ok->type == JsonValue::Type::Bool && ok->b == want;
}

std::string StrOf(const JsonValue& resp, const char* key) {
    const JsonValue* v = resp.Find(key);
    return (v && v->type == JsonValue::Type::String) ? v->str : std::string();
}

double NumOf(const JsonValue& resp, const char* key) {
    const JsonValue* v = resp.Find(key);
    return (v && v->type == JsonValue::Type::Number) ? v->num : -1.0;
}

// Echoes the request type back and counts how many requests reached application code.
class EchoServer {
public:
    EchoServer()
        : server_([this](const JsonValue& req, const PipeCaller&) {
              handled.fetch_add(1);
              JsonValue resp = JsonValue::MakeObject();
              resp.Set("type", JsonValue::MakeStr(StrOf(req, "type")));
              return resp;
          }) {}

    std::atomic<int> handled{0};  // declared first: server_'s destructor joins handler threads
    PipeServer       server_;
};

}  // namespace

TEST_CASE("pipe server: a message that never ends is dropped, and the server keeps serving") {
    PipeServer server([](const JsonValue& req, const PipeCaller&) {
        JsonValue resp = JsonValue::MakeObject();
        resp.Set("type", JsonValue::MakeStr(StrOf(req, "type")));
        return resp;
    });
    REQUIRE(server.Start());
    {
        RawPipeClient flood;
        REQUIRE(flood.Connected());
        const std::string chunk(1024 * 1024, 'x');  // no newline, ever
        bool dropped = false;
        for (int i = 0; i < 64 && !dropped; ++i) dropped = !flood.WriteRaw(chunk);
        CHECK(dropped);
    }
    ombra_ui::PipeClient client;
    REQUIRE(client.Connect(2000));
    CHECK(client.Hello(2000));
}

TEST_CASE("pipe client: lost replies retry values but never repeat actions") {
    const char* type = "save_now";
    bool retry = false;
    JsonValue patch = JsonValue::MakeObject();
    SUBCASE("save") {}
    SUBCASE("screenshot") { type = "screenshot"; }
    SUBCASE("action setting") {
        type = "set_config";
        patch.Set("engine.autotune", JsonValue::MakeStr("run"));
    }
    SUBCASE("query") { type = "get_config"; retry = true; }
    SUBCASE("value replacement") {
        type = "set_config";
        patch.Set("output.filename", JsonValue::MakeStr("retry-test"));
        retry = true;
    }
    std::atomic<int> actions{0};
    PipeServer server([&](const JsonValue& req, const PipeCaller&) {
        if (StrOf(req, "type") == type && actions.fetch_add(1) == 0) std::this_thread::sleep_for(150ms);
        JsonValue resp = JsonValue::MakeObject();
        resp.Set("type", JsonValue::MakeStr(StrOf(req, "type")));
        return resp;
    });
    REQUIRE(server.Start());
    ombra_ui::PipeClient client;
    REQUIRE(client.Connect(2000));
    REQUIRE(client.Hello(2000));
    JsonValue req = Request(type, 1);
    if (std::string(type) == "set_config") req.Set("config", patch);
    const auto resp = client.Request(req, 40);
    CHECK(resp.has_value() == retry);
    CHECK(actions.load() == (retry ? 2 : 1));
    // A fresh request recovers after the ambiguous failure; no stale response can satisfy it.
    const auto next = client.Request(Request("get_status", 2), 2000);
    REQUIRE(next);
    CHECK(StrOf(*next, "type") == "get_status");
}

TEST_CASE("pipe server: a client that never reads can't hang Stop, and its reply still arrives") {
    PipeServer server([](const JsonValue&, const PipeCaller&) { return JsonValue::MakeObject(); });
    REQUIRE(server.Start());
    RawPipeClient client;
    REQUIRE(client.Connected());
    REQUIRE(client.WriteRaw("{\"type\":\"hello\",\"v\":-1}\n"));
    std::this_thread::sleep_for(100ms);  // the worker rejects it and closes while this client sits on the connection

    auto stopped = std::async(std::launch::async, [&] { server.Stop(); });
    const bool finished = stopped.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    if (!finished) client.Close();  // lets a hung Stop go, so the failure reports instead of hanging
    CHECK(finished);
    if (finished) {
        const JsonValue reply = client.Receive();
        REQUIRE(reply.type == JsonValue::Type::Object);
        const JsonValue* ok = reply.Find("ok");
        REQUIRE(ok);
        CHECK_FALSE(ok->b);
    }
}

TEST_CASE("pipe: a second server for the same instance refuses to start") {
    EchoServer first;
    REQUIRE(first.server_.Start());
    EchoServer second;
    CHECK_FALSE(second.server_.Start());
}

// An engine self-restart: the overlay can still hold its handle on the old engine's pipe when the
// new engine starts. That leftover client handle must not count as "someone else owns the name".
TEST_CASE("pipe: a client still connected to a stopped server doesn't block the next one") {
    std::optional<RawPipeClient> lingering;
    {
        EchoServer old_engine;
        REQUIRE(old_engine.server_.Start());
        lingering.emplace();
        REQUIRE(lingering->Connected());
        old_engine.server_.Stop();
    }
    EchoServer new_engine;
    CHECK(new_engine.server_.Start());
    RawPipeClient fresh;
    CHECK(fresh.Connected());
}

// Stop() right after Start() lands while the accept thread is entering ConnectNamedPipe: the old
// CancelSynchronousIo shutdown blocked there for good (3 of ~10 full suite runs).
// Runs on a detached thread so a regression fails here instead of hanging the whole suite.
TEST_CASE("pipe: Stop immediately after Start never hangs") {
    auto done = std::make_shared<std::promise<void>>();
    std::future<void> finished = done->get_future();
    std::thread([done] {
        for (int i = 0; i < 300; ++i) {
            EchoServer echo;
            if (!echo.server_.Start()) break;
            // Sweep the gap so Stop lands anywhere in the accept thread's startup.
            const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds((i % 40) * 25);
            while (std::chrono::steady_clock::now() < until) {}
            echo.server_.Stop();
        }
        done->set_value();
    }).detach();
    REQUIRE(finished.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
}

TEST_CASE("pipe: handshake, then requests reach the handler with their id echoed") {
    EchoServer echo;
    REQUIRE(echo.server_.Start());
    RawPipeClient client;
    REQUIRE(client.Connected());

    REQUIRE(client.Send(Hello(kProtocolVersion, 1)));
    const JsonValue hello = client.Receive();
    CHECK(OkIs(hello, true));
    CHECK(NumOf(hello, "v") == kProtocolVersion);
    CHECK(NumOf(hello, "id") == 1);
    CHECK(echo.handled.load() == 0);  // the transport answers hello itself

    REQUIRE(client.Send(Request("get_status", 2)));
    const JsonValue resp = client.Receive();
    CHECK(StrOf(resp, "type") == "get_status");
    CHECK(NumOf(resp, "id") == 2);
    CHECK(OkIs(resp, true));  // defaulted by the transport when the handler doesn't set it
    CHECK(echo.handled.load() == 1);
}

TEST_CASE("pipe: a wrong protocol version is rejected and the connection closed") {
    EchoServer echo;
    REQUIRE(echo.server_.Start());
    RawPipeClient client;
    REQUIRE(client.Connected());

    REQUIRE(client.Send(Hello(kProtocolVersion + 1)));
    CHECK(OkIs(client.Receive(), false));
    CHECK(client.ServerClosed());
    CHECK(echo.handled.load() == 0);
}

TEST_CASE("pipe: a request before the handshake is rejected and never reaches the handler") {
    EchoServer echo;
    REQUIRE(echo.server_.Start());
    RawPipeClient client;
    REQUIRE(client.Connected());

    REQUIRE(client.Send(Request("save_now", 1)));
    CHECK(OkIs(client.Receive(), false));
    CHECK(client.ServerClosed());
    CHECK(echo.handled.load() == 0);
}

TEST_CASE("pipe: malformed JSON gets an error and the connection closed") {
    EchoServer echo;
    REQUIRE(echo.server_.Start());
    RawPipeClient client;
    REQUIRE(client.Connected());

    REQUIRE(client.WriteRaw("{\"type\":\n"));
    CHECK(OkIs(client.Receive(), false));
    CHECK(client.ServerClosed());
}

namespace {

JsonValue ApiHello(double api = kApiVersionMax, const char* app = "Test App") {
    JsonValue r = Request("hello", 1);
    r.Set("api", JsonValue::MakeNum(api));
    if (app) r.Set("app", JsonValue::MakeStr(app));
    return r;
}

// Internal requests echo like EchoServer; API requests answer with the caller's app name.
class TwoSurfaceServer {
public:
    explicit TwoSurfaceServer(PipeServer::InternalGate gate = nullptr)
        : server_(
              [this](const JsonValue&, const PipeCaller&) {
                  internal.fetch_add(1);
                  return JsonValue::MakeObject();
              },
              [this](const JsonValue&, const PipeCaller& caller) {
                  api.fetch_add(1);
                  JsonValue resp = JsonValue::MakeObject();
                  resp.Set("app", JsonValue::MakeStr(caller.app));
                  resp.Set("self", JsonValue::MakeBool(caller.pid == ThisProcessId()));
                  resp.Set("command_line", JsonValue::MakeBool(caller.command_line));
                  return resp;
              },
              std::move(gate)) {}

    std::atomic<int> internal{0};
    std::atomic<int> api{0};
    PipeServer       server_;
};

}  // namespace

TEST_CASE("pipe api: hello, then requests reach the API handler with type and id echoed") {
    TwoSurfaceServer s;
    REQUIRE(s.server_.Start());
    RawPipeClient client;
    REQUIRE(client.Connected());

    REQUIRE(client.Send(ApiHello()));
    const JsonValue hello = client.Receive();
    CHECK(OkIs(hello, true));
    CHECK(StrOf(hello, "type") == "hello");
    CHECK(NumOf(hello, "api") == kApiVersionMax);
    CHECK(!StrOf(hello, "engine").empty());

    JsonValue req = JsonValue::MakeObject();
    req.Set("type", JsonValue::MakeStr("status"));
    req.Set("id", JsonValue::MakeStr("a7"));
    REQUIRE(client.Send(req));
    const JsonValue resp = client.Receive();
    CHECK(OkIs(resp, true));
    CHECK(StrOf(resp, "type") == "status");
    CHECK(StrOf(resp, "id") == "a7");
    CHECK(StrOf(resp, "app") == "Test App");
    const JsonValue* self = resp.Find("self");
    CHECK((self && self->type == JsonValue::Type::Bool && self->b));
    const JsonValue* command_line = resp.Find("command_line");  // this process counts as Ombra's own
    CHECK((command_line && command_line->type == JsonValue::Type::Bool && command_line->b));
    CHECK(s.internal.load() == 0);
}

TEST_CASE("pipe api: a request without an id is refused and the connection stays open") {
    TwoSurfaceServer s;
    REQUIRE(s.server_.Start());
    RawPipeClient client;
    REQUIRE(client.Connected());
    REQUIRE(client.Send(ApiHello()));
    REQUIRE(OkIs(client.Receive(), true));

    REQUIRE(client.WriteRaw("{\"type\":\"status\"}\n"));
    const JsonValue refused = client.Receive();
    CHECK(OkIs(refused, false));
    CHECK(StrOf(refused, "error") == "bad_request");
    CHECK(StrOf(refused, "type") == "status");
    CHECK(s.api.load() == 0);

    REQUIRE(client.Send(Request("status", 2)));
    CHECK(OkIs(client.Receive(), true));
    CHECK(s.api.load() == 1);
}

TEST_CASE("app names: visible UTF-8, no control or format characters") {
    CHECK(ValidAppName("LeagueTool"));
    CHECK(ValidAppName("Command line"));
    CHECK(ValidAppName("\xE5\xBD\xB1"));                                  // a CJK character
    CHECK(ValidAppName("\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x92\xBB"));  // man, ZWJ, laptop
    CHECK(ValidAppName("x y"));
    CHECK(ValidAppName("\xE2\x9D\xA4\xEF\xB8\x8F"));                      // a heart, then VS16
    CHECK_FALSE(ValidAppName(" x"));
    CHECK_FALSE(ValidAppName("x\xE3\x80\x80"));       // a trailing ideographic space
    CHECK_FALSE(ValidAppName("\xE2\xA0\x80"));        // BRAILLE PATTERN BLANK
    CHECK(ValidAppName(std::string(64, 'a')));
    CHECK_FALSE(ValidAppName(std::string(65, 'a')));
    CHECK_FALSE(ValidAppName(""));
    CHECK_FALSE(ValidAppName("a\tb"));
    CHECK_FALSE(ValidAppName("a\x7F"));
    CHECK_FALSE(ValidAppName("a\xC2\x85"));          // NEL, a C1 control
    CHECK_FALSE(ValidAppName("Tool\xE2\x80\xAE"));   // RIGHT-TO-LEFT OVERRIDE
    CHECK_FALSE(ValidAppName("To\xE2\x81\xA6ol"));   // LEFT-TO-RIGHT ISOLATE
    CHECK_FALSE(ValidAppName("To\xE2\x80\x8Bol"));   // ZERO WIDTH SPACE
    CHECK_FALSE(ValidAppName("a\xF3\xA0\x81\x81"));  // TAG LATIN CAPITAL LETTER A: hidden text
    CHECK_FALSE(ValidAppName("a\xE2\x80\xA8" "b"));  // LINE SEPARATOR
    // Nothing visible.
    CHECK_FALSE(ValidAppName("   "));
    CHECK_FALSE(ValidAppName("\xE3\x85\xA4"));       // HANGUL FILLER
    CHECK_FALSE(ValidAppName("\xE2\x80\x8D"));       // ZWJ alone
    CHECK_FALSE(ValidAppName("\xEF\xB8\x8F\xE3\x80\x80"));  // a variation selector, an ideographic space
    // Not UTF-8.
    CHECK_FALSE(ValidAppName("\xFF"));
    CHECK_FALSE(ValidAppName("a\xC3"));              // cut short
    CHECK_FALSE(ValidAppName("\xC0\xAF"));           // overlong '/'
    CHECK_FALSE(ValidAppName("\xED\xA0\x80"));       // a surrogate
    CHECK_FALSE(ValidAppName("\xF4\x90\x80\x80"));   // past U+10FFFF
}

TEST_CASE("pipe api: refused hellos say why and close the connection") {
    TwoSurfaceServer s;
    REQUIRE(s.server_.Start());
    RawPipeClient client;
    REQUIRE(client.Connected());

    std::string code = "bad_request";
    SUBCASE("unsupported version") {
        REQUIRE(client.Send(ApiHello(kApiVersionMax + 1)));
        code = "unsupported_version";
    }
    SUBCASE("fractional version") { REQUIRE(client.Send(ApiHello(kApiVersionMin + 0.5))); code = "unsupported_version"; }
    SUBCASE("no app") { REQUIRE(client.Send(ApiHello(kApiVersionMax, nullptr))); }
    SUBCASE("empty app") { REQUIRE(client.Send(ApiHello(kApiVersionMax, ""))); }
    SUBCASE("app with a newline") { REQUIRE(client.Send(ApiHello(kApiVersionMax, "a\nb"))); }
    SUBCASE("app with a bidi override") { REQUIRE(client.Send(ApiHello(kApiVersionMax, "Tool\xE2\x80\xAE"))); }
    SUBCASE("neither api nor v") { REQUIRE(client.Send(Request("hello", 1))); }

    const JsonValue resp = client.Receive();
    CHECK(OkIs(resp, false));
    CHECK(StrOf(resp, "type") == "hello");
    CHECK(StrOf(resp, "error") == code);
    CHECK(!StrOf(resp, "message").empty());
    if (code == "unsupported_version") {
        CHECK(NumOf(resp, "min") == kApiVersionMin);
        CHECK(NumOf(resp, "max") == kApiVersionMax);
    }
    CHECK(client.ServerClosed());
    CHECK(s.api.load() == 0);
}

TEST_CASE("pipe api: a server without an API handler refuses API hellos") {
    EchoServer echo;
    REQUIRE(echo.server_.Start());
    RawPipeClient client;
    REQUIRE(client.Connected());
    REQUIRE(client.Send(ApiHello()));
    const JsonValue resp = client.Receive();
    CHECK(OkIs(resp, false));
    CHECK(StrOf(resp, "error") == "not_allowed");
    CHECK(client.ServerClosed());
}

TEST_CASE("pipe api: a line past the API limit closes the connection") {
    TwoSurfaceServer s;
    REQUIRE(s.server_.Start());
    RawPipeClient client;
    REQUIRE(client.Connected());
    REQUIRE(client.Send(ApiHello()));
    REQUIRE(OkIs(client.Receive(), true));

    JsonValue big = Request("status", 2);
    big.Set("pad", JsonValue::MakeStr(std::string(kMaxApiMessageBytes, 'x')));
    client.Send(big);  // may fail part-way once the server closes
    CHECK(client.ServerClosed());
    CHECK(s.api.load() == 0);
}

TEST_CASE("pipe: the internal surface is refused to a client the gate doesn't pass") {
    std::atomic<uint32_t> seen_pid{0};
    TwoSurfaceServer s([&](uint32_t pid, const std::wstring&) {
        seen_pid = pid;
        return false;
    });
    REQUIRE(s.server_.Start());
    RawPipeClient client;
    REQUIRE(client.Connected());
    REQUIRE(client.Send(Hello()));
    const JsonValue resp = client.Receive();
    CHECK(OkIs(resp, false));
    CHECK(StrOf(resp, "error") == "not_allowed");
    CHECK(client.ServerClosed());
    CHECK(seen_pid.load() == ThisProcessId());
    CHECK(s.internal.load() == 0);
}

TEST_CASE("pipe api: app connections are capped; a closed one frees its place") {
    TwoSurfaceServer s;
    std::atomic<bool> as_command_line{false};  // this process is otherwise Ombra's own command line
    s.server_.SetCommandLineGate([&](uint32_t, const std::wstring&) { return as_command_line.load(); });
    REQUIRE(s.server_.Start());
    std::vector<std::unique_ptr<RawPipeClient>> apps;
    for (int i = 0; i < kMaxApiClients; ++i) {
        apps.push_back(std::make_unique<RawPipeClient>());
        REQUIRE(apps.back()->Connected());
        REQUIRE(apps.back()->Send(ApiHello()));
        REQUIRE(OkIs(apps.back()->Receive(), true));
    }
    {
        RawPipeClient extra;
        REQUIRE(extra.Connected());
        REQUIRE(extra.Send(ApiHello()));
        const JsonValue resp = extra.Receive();
        CHECK(OkIs(resp, false));
        CHECK(StrOf(resp, "error") == "too_many_connections");
        CHECK(extra.ServerClosed());
    }
    // Ombra's command line is never locked out by apps holding every place.
    {
        as_command_line = true;
        RawPipeClient cli;
        REQUIRE(cli.Connected());
        REQUIRE(cli.Send(ApiHello()));
        CHECK(OkIs(cli.Receive(), true));
        cli.Close();
        std::this_thread::sleep_for(50ms);  // its close is seen before the next hello asks for a place
        as_command_line = false;
    }
    // The internal surface doesn't count against it.
    {
        RawPipeClient overlay;
        REQUIRE(overlay.Connected());
        REQUIRE(overlay.Send(Hello()));
        CHECK(OkIs(overlay.Receive(), true));
    }
    apps.front().reset();
    bool admitted = false;
    for (int attempt = 0; attempt < 50 && !admitted; ++attempt) {  // the server sees the close a moment later
        RawPipeClient again;
        REQUIRE(again.Connected());
        REQUIRE(again.Send(ApiHello()));
        admitted = OkIs(again.Receive(), true);
        if (!admitted) std::this_thread::sleep_for(20ms);
    }
    CHECK(admitted);
}

TEST_CASE("pipe: a client that never says hello is dropped") {
    TwoSurfaceServer s;
    REQUIRE(s.server_.Start());
    RawPipeClient client;
    REQUIRE(client.Connected());
    const auto start = Clock::now();
    CHECK(client.ServerClosed(kHelloTimeoutMs + 3000));
    const auto waited = Clock::now() - start;
    CHECK(waited >= std::chrono::milliseconds(kHelloTimeoutMs - 100));
    CHECK(waited < std::chrono::milliseconds(kHelloTimeoutMs + 3000));
}

TEST_CASE("pipe: a client dropping mid-message doesn't wedge the server") {
    EchoServer echo;
    REQUIRE(echo.server_.Start());
    {
        RawPipeClient dropped;
        REQUIRE(dropped.Connected());
        REQUIRE(dropped.WriteRaw("{\"type\":\"hello\",\"v\":2"));  // no closing brace, no newline
    }
    RawPipeClient next;
    REQUIRE(next.Connected());
    REQUIRE(next.Send(Hello()));
    CHECK(OkIs(next.Receive(), true));
}

TEST_CASE("pipe: two requests written in a single write both get answered") {
    // A byte-mode pipe makes no promise that one write is one read on the other end: two
    // small messages written together in one call commonly arrive in the same chunk on the
    // server. ReadLine/ServeClient (pipe.cpp) must carry any bytes past the first '\n' over to the
    // next read rather than discarding them — this failed before pipe.cpp's `pending` buffer was
    // added (ReadLine used to take a fresh 256-byte buffer per call with nowhere to keep leftovers).
    EchoServer echo;
    REQUIRE(echo.server_.Start());
    RawPipeClient client;
    REQUIRE(client.Connected());

    const std::string coalesced =
        WriteJsonCompact(Hello(kProtocolVersion, 1)) + "\n" + WriteJsonCompact(Request("get_status", 2)) + "\n";
    REQUIRE(client.WriteRaw(coalesced));

    const JsonValue hello = client.Receive();
    CHECK(OkIs(hello, true));
    CHECK(NumOf(hello, "id") == 1);

    const JsonValue second = client.Receive();
    CHECK(StrOf(second, "type") == "get_status");
    CHECK(NumOf(second, "id") == 2);
    CHECK(OkIs(second, true));
    CHECK(echo.handled.load() == 1);
}

TEST_CASE("pipe: Stop() returns promptly with an idle client still connected") {
    // The server waits in a read for this client. If that wait isn't ended, engine exit hangs.
    EchoServer echo;
    REQUIRE(echo.server_.Start());
    RawPipeClient client;
    REQUIRE(client.Connected());
    REQUIRE(client.Send(Hello()));
    REQUIRE(OkIs(client.Receive(), true));

    auto stopped = std::async(std::launch::async, [&] { echo.server_.Stop(); });
    CHECK(stopped.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    CHECK(client.ServerClosed());
}

namespace {

// An API server with an event hub; status answers {"ok":true}.
class EventServer {
public:
    EventServer()
        : server_([](const JsonValue&, const PipeCaller&) { return JsonValue::MakeObject(); },
                  [](const JsonValue&, const PipeCaller&) { return JsonValue::MakeObject(); }, nullptr, &hub) {}

    EventHub   hub;  // declared first: outlives the server's connections
    PipeServer server_;
};

JsonValue Subscribe(std::initializer_list<const char*> names, bool all = false) {
    JsonValue r = Request("subscribe", 2);
    if (!all) {
        JsonValue list = JsonValue::MakeArray();
        for (const char* n : names) list.arr.push_back(JsonValue::MakeStr(n));
        r.Set("events", std::move(list));
    }
    return r;
}

// Polls until the hub hears someone: the subscribe reply is written after the subscription is set.
bool WaitActive(const EventHub& hub) {
    for (int i = 0; i < 200 && !hub.Active(); ++i) std::this_thread::sleep_for(5ms);
    return hub.Active();
}

}  // namespace

TEST_CASE("pipe events: subscribe answers with the names taken, then events arrive unasked") {
    EventServer s;
    REQUIRE(s.server_.Start());
    RawPipeClient client;
    REQUIRE(client.Connected());
    REQUIRE(client.Send(ApiHello()));
    REQUIRE(OkIs(client.Receive(), true));

    REQUIRE(client.Send(Subscribe({"replay", "made_up"})));
    const JsonValue reply = client.Receive();
    CHECK(OkIs(reply, true));
    CHECK(StrOf(reply, "type") == "subscribe");
    const JsonValue* taken = reply.Find("events");
    REQUIRE(taken);
    REQUIRE(taken->arr.size() == 1);
    CHECK(taken->arr[0].str == "replay");
    REQUIRE(WaitActive(s.hub));

    // The connection's thread sits in a read: the event must still go out at once.
    std::this_thread::sleep_for(50ms);
    s.hub.Publish("buffering", JsonValue::MakeObject());  // not asked for
    JsonValue fields = JsonValue::MakeObject();
    fields.Set("replay", JsonValue::MakeBool(false));
    s.hub.Publish("replay", fields);
    const JsonValue ev = client.Receive();
    CHECK(StrOf(ev, "type") == "event");
    CHECK(StrOf(ev, "event") == "replay");
    const JsonValue* on = ev.Find("replay");
    CHECK((on && on->type == JsonValue::Type::Bool && !on->b));

    // Requests still work on a subscribed connection.
    REQUIRE(client.Send(Request("status", 3)));
    const JsonValue status = client.Receive();
    CHECK(OkIs(status, true));
    CHECK(NumOf(status, "id") == 3);
}

TEST_CASE("pipe events: the overlay's internal connection subscribes and hears the private fields") {
    EventServer s;
    REQUIRE(s.server_.Start());
    RawPipeClient client;
    REQUIRE(client.Connected());
    REQUIRE(client.Send(Hello()));
    REQUIRE(OkIs(client.Receive(), true));

    REQUIRE(client.Send(Subscribe({"clip_saved"})));
    const JsonValue reply = client.Receive();
    CHECK(OkIs(reply, true));
    CHECK(StrOf(reply, "type") == "subscribe");
    CHECK(NumOf(reply, "id") == 2);
    REQUIRE(WaitActive(s.hub));

    JsonValue fields = JsonValue::MakeObject(), private_fields = JsonValue::MakeObject();
    fields.Set("seconds", JsonValue::MakeNum(30));
    private_fields.Set("paths", JsonValue::MakeArray());
    s.hub.Publish("clip_saved", fields, private_fields);
    const JsonValue ev = client.Receive();
    CHECK(StrOf(ev, "event") == "clip_saved");
    CHECK(ev.Find("paths"));

    // Other internal requests still reach the internal handler.
    REQUIRE(client.Send(Request("get_status", 3)));
    const JsonValue status = client.Receive();
    CHECK(OkIs(status, true));
    CHECK(NumOf(status, "id") == 3);
}

TEST_CASE("pipe events: a bad events list is refused, and omitting it takes every event") {
    EventServer s;
    REQUIRE(s.server_.Start());
    RawPipeClient client;
    REQUIRE(client.Connected());
    REQUIRE(client.Send(ApiHello()));
    REQUIRE(OkIs(client.Receive(), true));

    JsonValue bad = Request("subscribe", 2);
    bad.Set("events", JsonValue::MakeStr("replay"));
    REQUIRE(client.Send(bad));
    const JsonValue refused = client.Receive();
    CHECK(OkIs(refused, false));
    CHECK(StrOf(refused, "error") == "bad_request");
    CHECK(!s.hub.Active());

    REQUIRE(client.Send(Subscribe({}, true)));
    const JsonValue reply = client.Receive();
    CHECK(OkIs(reply, true));
    const JsonValue* taken = reply.Find("events");
    REQUIRE(taken);
    CHECK(taken->arr.size() == std::size(kEventNames));
}

TEST_CASE("pipe events: the exit event is flushed before Stop, and a closed client stops listening") {
    EventServer s;
    REQUIRE(s.server_.Start());
    {
        RawPipeClient client;
        REQUIRE(client.Connected());
        REQUIRE(client.Send(ApiHello()));
        REQUIRE(OkIs(client.Receive(), true));
        REQUIRE(client.Send(Subscribe({"exiting"})));
        REQUIRE(OkIs(client.Receive(), true));
        REQUIRE(WaitActive(s.hub));

        s.hub.Publish("exiting", JsonValue::MakeObject());
        s.hub.Close();
        CHECK(s.hub.WaitDrained(2000));
        CHECK(StrOf(client.Receive(), "event") == "exiting");

        auto stopped = std::async(std::launch::async, [&] { s.server_.Stop(); });
        CHECK(stopped.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
        CHECK(client.ServerClosed());
    }
    CHECK(!s.hub.Active());
}

TEST_CASE("pipe events: a client that disconnects unsubscribes") {
    EventServer s;
    REQUIRE(s.server_.Start());
    {
        RawPipeClient client;
        REQUIRE(client.Connected());
        REQUIRE(client.Send(ApiHello()));
        REQUIRE(OkIs(client.Receive(), true));
        REQUIRE(client.Send(Subscribe({"replay"})));
        REQUIRE(OkIs(client.Receive(), true));
        REQUIRE(WaitActive(s.hub));
    }
    for (int i = 0; i < 200 && s.hub.Active(); ++i) std::this_thread::sleep_for(5ms);
    CHECK(!s.hub.Active());
}

namespace {

// Collects what ombra_ui::EngineEvents posts.
class EventSink {
public:
    void Post(ombra_ui::EngineEvent e) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            posted_.push_back(e);
        }
        came_.notify_one();
    }
    // Waits for `want`, keeping every event up to it in `seen`.
    bool WaitFor(ombra_ui::EngineEvent want) {
        const auto                   until = Clock::now() + 3s;
        std::unique_lock<std::mutex> lock(mutex_);
        for (;;) {
            if (!came_.wait_until(lock, until, [&] { return !posted_.empty(); })) return false;
            seen.push_back(posted_.front());
            posted_.erase(posted_.begin());
            if (seen.back() == want) return true;
        }
    }
    std::vector<ombra_ui::EngineEvent> seen;

private:
    std::mutex                         mutex_;
    std::condition_variable            came_;
    std::vector<ombra_ui::EngineEvent> posted_;
};

}  // namespace

TEST_CASE("overlay events: subscribes, hears batched events, and reconnects after the engine goes") {
    using ombra_ui::EngineEvent;
    EventSink sink;
    ombra_ui::EngineEvents events;
    {
        EventServer s;
        REQUIRE(s.server_.Start());
        events.Start([&](EngineEvent e) { sink.Post(e); });
        REQUIRE(sink.WaitFor(EngineEvent::kConnected));
        REQUIRE(WaitActive(s.hub));

        // Raised together they can arrive in one read: none may be lost.
        JsonValue on = JsonValue::MakeObject();
        on.Set("replay", JsonValue::MakeBool(true));
        s.hub.Publish("clip_saved", JsonValue::MakeObject());  // not subscribed
        s.hub.Publish("replay", on);
        s.hub.Publish("recording_started", JsonValue::MakeObject());
        s.hub.Publish("game_end", JsonValue::MakeObject());
        s.hub.Publish("encoder", JsonValue::MakeObject());  // Auto's pick, for the preset labels
        REQUIRE(sink.WaitFor(EngineEvent::kEncoder));
        CHECK(sink.seen == std::vector<EngineEvent>{EngineEvent::kConnected, EngineEvent::kReplay,
                                                    EngineEvent::kRecording, EngineEvent::kGame,
                                                    EngineEvent::kEncoder});
        s.server_.Stop();
        CHECK(sink.WaitFor(EngineEvent::kLost));
    }
    // An engine back again: subscribed anew.
    sink.seen.clear();
    EventServer again;
    REQUIRE(again.server_.Start());
    CHECK(sink.WaitFor(EngineEvent::kConnected));
    CHECK(WaitActive(again.hub));

    // Stop returns at once, though the worker sits in a read.
    const auto before = Clock::now();
    events.Stop();
    CHECK(Clock::now() - before < 1s);
    CHECK(!events.Running());
}

namespace {

PipeCaller AddonRecord(AddonScopes scopes) {
    PipeCaller caller;
    caller.addon        = "motion-blur";
    caller.app          = "Motion Blur";
    caller.pid          = 4242;
    caller.exe          = L"C:\\addons\\motion-blur\\1.0.0\\blur.exe";
    caller.addon_scopes = scopes;
    caller.command_line = true;  // ServeAddon must clear it whatever the record says
    return caller;
}

// Answers API requests with who the transport says is calling.
class AddonServer {
public:
    AddonServer()
        : server_([](const JsonValue&, const PipeCaller&) { return JsonValue::MakeObject(); },
                  [this](const JsonValue&, const PipeCaller& caller) {
                      api.fetch_add(1);
                      JsonValue resp = JsonValue::MakeObject();
                      resp.Set("app", JsonValue::MakeStr(caller.app));
                      resp.Set("addon", JsonValue::MakeStr(caller.addon));
                      resp.Set("pid", JsonValue::MakeNum(caller.pid));
                      resp.Set("command_line", JsonValue::MakeBool(caller.command_line));
                      return resp;
                  },
                  nullptr, &hub) {}

    EventHub         hub;
    std::atomic<int> api{0};
    PipeServer       server_;
};

}  // namespace

TEST_CASE("pipe server: an add-on is refused before the server starts and after it stops") {
    AddonServer server;
    HandedOver  early;
    REQUIRE(early.client != WakeEvent::kNoHandle);
    CHECK_FALSE(server.server_.ServeAddon(early.server, AddonRecord(AddonScopes{})));
    RawPipeClient::CloseEnd(early.client);
    REQUIRE(server.server_.Start());
    server.server_.Stop();
    HandedOver late;
    REQUIRE(late.client != WakeEvent::kNoHandle);
    CHECK_FALSE(server.server_.ServeAddon(late.server, AddonRecord(AddonScopes{})));
    RawPipeClient::CloseEnd(late.client);
}

TEST_CASE("pipe server: each connection has a number of its own, told when it ends") {
    std::mutex            mutex;
    std::vector<uint64_t> asked, ended;
    PipeServer server([](const JsonValue&, const PipeCaller&) { return JsonValue::MakeObject(); },
                      [&](const JsonValue&, const PipeCaller& caller) {
                          std::lock_guard<std::mutex> lock(mutex);
                          asked.push_back(caller.connection);
                          return JsonValue::MakeObject();
                      });
    server.SetConnectionEnded([&](uint64_t connection) {
        std::lock_guard<std::mutex> lock(mutex);
        ended.push_back(connection);
    });
    REQUIRE(server.Start());
    const auto ended_count = [&] { std::lock_guard<std::mutex> lock(mutex); return ended.size(); };
    HandedOver pair;
    REQUIRE(pair.client != WakeEvent::kNoHandle);
    REQUIRE(server.ServeAddon(pair.server, AddonRecord(AddonScopes(AddonScope::kClips))));
    auto addon = std::make_unique<RawPipeClient>(pair.client);
    auto tool  = std::make_unique<RawPipeClient>();
    REQUIRE(tool->Connected());
    REQUIRE(addon->Send(ApiHello()));
    REQUIRE(OkIs(addon->Receive(), true));
    REQUIRE(tool->Send(ApiHello()));
    REQUIRE(OkIs(tool->Receive(), true));
    for (RawPipeClient* client : {addon.get(), tool.get(), addon.get()}) {
        REQUIRE(client->Send(Request("clip", 2)));
        REQUIRE(OkIs(client->Receive(), true));
    }
    REQUIRE(asked.size() == 3);
    CHECK(asked[0] != 0);
    CHECK(asked[1] != 0);
    CHECK(asked[0] != asked[1]);
    CHECK(asked[2] == asked[0]);
    CHECK(ended_count() == 0);
    addon.reset();
    for (int i = 0; i < 200 && ended_count() < 1; ++i) std::this_thread::sleep_for(5ms);
    REQUIRE(ended_count() == 1);
    CHECK(ended[0] == asked[0]);
    server.Stop();  // the engine's exit ends the rest
    REQUIRE(ended_count() == 2);
    CHECK(ended[1] == asked[1]);
}

TEST_CASE("pipe addons: a handed-over connection is the add-on its launch record says, never the command line") {
    AddonServer s;
    REQUIRE(s.server_.Start());
    HandedOver pair;
    REQUIRE(pair.client != WakeEvent::kNoHandle);
    REQUIRE(s.server_.ServeAddon(pair.server, AddonRecord(AddonScopes(AddonScope::kObserve))));
    RawPipeClient client(pair.client);

    // The kernel sees this process as the client, which the command-line gate admits: the record
    // wins, and the hello's "app" is ignored.
    REQUIRE(client.Send(ApiHello(kApiVersionMax, "Ombra Command Line")));
    REQUIRE(OkIs(client.Receive(), true));
    REQUIRE(client.Send(Request("status", 2)));
    const JsonValue status = client.Receive();
    CHECK(OkIs(status, true));
    CHECK(StrOf(status, "app") == "Motion Blur");
    CHECK(StrOf(status, "addon") == "motion-blur");
    CHECK(NumOf(status, "pid") == 4242);
    const JsonValue* command_line = status.Find("command_line");
    REQUIRE(command_line);
    CHECK_FALSE(command_line->b);

    // Acting commands are the command line's alone: the transport refuses them before the handler.
    for (const char* type : {"clip", "clip_release", "marker", "record_start", "exit", "made_up"}) {
        CAPTURE(type);
        REQUIRE(client.Send(Request(type, 3)));
        const JsonValue reply = client.Receive();
        CHECK(OkIs(reply, false));
        CHECK(StrOf(reply, "error") == "not_allowed");
    }
    CHECK(s.api.load() == 1);

    REQUIRE(client.Send(Subscribe({"replay"})));
    CHECK(OkIs(client.Receive(), true));
}

TEST_CASE("pipe addons: without the observe scope, status and events are refused") {
    AddonServer s;
    REQUIRE(s.server_.Start());
    HandedOver pair;
    REQUIRE(pair.client != WakeEvent::kNoHandle);
    REQUIRE(s.server_.ServeAddon(pair.server, AddonRecord(AddonScopes(AddonScope::kClips))));
    RawPipeClient client(pair.client);
    REQUIRE(client.Send(ApiHello()));
    REQUIRE(OkIs(client.Receive(), true));
    for (const JsonValue& request : {Request("status", 2), Subscribe({"replay"})}) {
        REQUIRE(client.Send(request));
        const JsonValue reply = client.Receive();
        CHECK(OkIs(reply, false));
        CHECK(StrOf(reply, "error") == "not_allowed");
    }
    CHECK(s.api.load() == 0);
    CHECK_FALSE(s.hub.Active());
    REQUIRE(client.Send(Request("clip_release", 3)));  // the clips scope's
    CHECK(OkIs(client.Receive(), true));
}

TEST_CASE("pipe addons: the internal surface is refused, and app places aren't used") {
    AddonServer s;
    s.server_.SetCommandLineGate([](uint32_t, const std::wstring&) { return false; });  // this test is an app
    REQUIRE(s.server_.Start());
    {
        HandedOver pair;
        REQUIRE(pair.client != WakeEvent::kNoHandle);
        REQUIRE(s.server_.ServeAddon(pair.server, AddonRecord(AddonScopes(AddonScope::kObserve))));
        RawPipeClient client(pair.client);
        REQUIRE(client.Send(Hello()));
        const JsonValue reply = client.Receive();
        CHECK(OkIs(reply, false));
        CHECK(StrOf(reply, "error") == "not_allowed");
        CHECK(client.ServerClosed());
    }

    // Every app place taken: an add-on still connects.
    std::vector<std::unique_ptr<RawPipeClient>> apps;
    for (int i = 0; i < kMaxApiClients; ++i) {
        apps.push_back(std::make_unique<RawPipeClient>());
        REQUIRE(apps.back()->Connected());
        REQUIRE(apps.back()->Send(ApiHello()));
        REQUIRE(OkIs(apps.back()->Receive(), true));
    }
    HandedOver pair;
    REQUIRE(pair.client != WakeEvent::kNoHandle);
    REQUIRE(s.server_.ServeAddon(pair.server, AddonRecord(AddonScopes(AddonScope::kObserve))));
    RawPipeClient addon(pair.client);
    REQUIRE(addon.Send(ApiHello()));
    CHECK(OkIs(addon.Receive(), true));
}

TEST_CASE("pipe addons: a stopped server takes no add-on and closes its connection") {
    AddonServer s;
    REQUIRE(s.server_.Start());
    s.server_.Stop();
    HandedOver pair;
    REQUIRE(pair.client != WakeEvent::kNoHandle);
    CHECK_FALSE(s.server_.ServeAddon(pair.server, AddonRecord(0)));
    RawPipeClient client(pair.client);
    CHECK(client.ServerClosed());
}

TEST_CASE("pipe addons: a launch record without an id is refused, not served as this process") {
    AddonServer s;
    REQUIRE(s.server_.Start());
    HandedOver pair;
    REQUIRE(pair.client != WakeEvent::kNoHandle);
    PipeCaller record = AddonRecord(static_cast<AddonScopes>(AddonScope::kObserve));
    record.addon.clear();
    CHECK_FALSE(s.server_.ServeAddon(pair.server, record));
    RawPipeClient client(pair.client);
    CHECK(client.ServerClosed());
}

}  // namespace ombra::test
