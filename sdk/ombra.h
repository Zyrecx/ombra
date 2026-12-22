// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Ombra contributors
//
// ombra.h: write an Ombra add-on in C++. One header, no dependencies beyond Windows and, for the
// frame pass, D3D11 (link d3d11.lib and dxgi.lib; MSVC picks them up from the pragmas below).
// C++17 or later, with floating-point <charconv> (MSVC 2019 16.4, GCC 11, libc++ 20). Define OMBRA_NO_FRAME_PASS before including it to leave D3D11 out.
//
// Ombra starts your add-on and hands it an open connection; it never connects by itself. A clip
// action, the whole program:
//
//     int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
//         ombra::Connection ombra;
//         ombra::Run run;
//         if (!ombra.Open() || !ombra.Hello(&run)) return 1;
//         ombra::FramePass pass;
//         if (!pass.Start(ombra, {"Mirrored"})) return 1;
//         // ...create shaders on pass.Device() (Run must start within 10 s)...
//         return pass.Run([&](const ombra::Frame& f) {
//             // f.input and f.output are yours only inside this call.
//             pass.Context()->CopyResource(f.output, f.input);
//             return ombra::FrameAnswer::kHandBack;
//         }) ? 0 : 1;
//     }
//
// Every call blocks. Nothing here is thread-safe: use a Connection from one thread at a time.
// The wire protocol under it (newline-delimited JSON) is documented in README.md beside this file;
// Request() reaches any request this header has no helper for.
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#ifndef OMBRA_NO_FRAME_PASS
#include <d3d11_1.h>
#include <dxgi1_4.h>
#if defined(_MSC_VER)
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#endif
#endif

#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <deque>
#include <functional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace ombra {

// The API version this header speaks. Put it in addon.json's "api".
inline constexpr int kApiVersion = 1;

// ---------------------------------------------------------------------------------------------
// Json: just enough JSON for Ombra's messages.

class Json {
public:
    enum class Type { kNull, kBool, kNumber, kString, kArray, kObject };

    Json() = default;
    Json(std::nullptr_t) {}
    Json(bool b) : type_(Type::kBool), bool_(b) {}
    template <class T, std::enable_if_t<std::is_arithmetic_v<T> && !std::is_same_v<T, bool>, int> = 0>
    Json(T n) : type_(Type::kNumber), num_(static_cast<double>(n)) {}
    Json(const char* s) : type_(Type::kString), str_(s) {}
    Json(std::string s) : type_(Type::kString), str_(std::move(s)) {}
    Json(std::string_view s) : type_(Type::kString), str_(s) {}

    static Json Object() { Json j; j.type_ = Type::kObject; return j; }
    static Json Array() { Json j; j.type_ = Type::kArray; return j; }

    Type type() const { return type_; }
    bool IsNull() const { return type_ == Type::kNull; }
    bool IsBool() const { return type_ == Type::kBool; }
    bool IsNumber() const { return type_ == Type::kNumber; }
    bool IsString() const { return type_ == Type::kString; }
    bool IsArray() const { return type_ == Type::kArray; }
    bool IsObject() const { return type_ == Type::kObject; }

    // The value, or `fallback` when it is of another type.
    bool               Bool(bool fallback = false) const { return IsBool() ? bool_ : fallback; }
    double             Number(double fallback = 0) const { return IsNumber() ? num_ : fallback; }
    const std::string& String() const { return IsString() ? str_ : Empty().str_; }

    // A member (objects) or an element (arrays); null when there is none.
    const Json& operator[](std::string_view key) const {
        if (IsObject())
            for (const auto& m : members_)
                if (m.first == key) return m.second;
        return Empty();
    }
    const Json& operator[](size_t i) const { return IsArray() && i < items_.size() ? items_[i] : Empty(); }
    bool        Has(std::string_view key) const { return IsObject() && !(*this)[key].IsNull(); }
    size_t      size() const { return IsArray() ? items_.size() : IsObject() ? members_.size() : 0; }
    const std::vector<Json>&                         Items() const { return items_; }
    const std::vector<std::pair<std::string, Json>>& Members() const { return members_; }

    // Sets a member, replacing one with the same key (turns null into an object).
    Json& Set(std::string_view key, Json value) {
        if (IsNull()) type_ = Type::kObject;
        for (auto& m : members_)
            if (m.first == key) {
                m.second = std::move(value);
                return *this;
            }
        members_.emplace_back(std::string(key), std::move(value));
        return *this;
    }
    // Appends an element (turns null into an array).
    Json& Push(Json value) {
        if (IsNull()) type_ = Type::kArray;
        items_.push_back(std::move(value));
        return *this;
    }

    // Compact, on one line.
    std::string Dump() const {
        std::string out;
        DumpTo(out);
        return out;
    }
    // Parses one JSON value; false with `error` set when `text` isn't one.
    static bool Parse(std::string_view text, Json& out, std::string* error = nullptr) {
        Parser p{text};
        out = Json();
        if (p.Value(out, 0)) {
            p.Space();
            if (p.pos == text.size()) return true;
            p.error = "text after the value";
        }
        if (error) *error = p.error + " at byte " + std::to_string(p.pos);
        out = Json();
        return false;
    }

private:
    static const Json& Empty() {
        static const Json empty;
        return empty;
    }

    static void DumpString(const std::string& s, std::string& out) {
        out += '"';
        for (const unsigned char c : s) {
            switch (c) {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (c < 0x20) {
                        char buf[8];
                        std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                        out += buf;
                    } else {
                        out += static_cast<char>(c);
                    }
            }
        }
        out += '"';
    }

    void DumpTo(std::string& out) const {
        switch (type_) {
            case Type::kNull: out += "null"; break;
            case Type::kBool: out += bool_ ? "true" : "false"; break;
            case Type::kNumber: {
                if (!std::isfinite(num_)) {
                    out += "null";
                } else if (num_ == std::floor(num_) && std::fabs(num_) < 9007199254740992.0) {
                    out += std::to_string(static_cast<int64_t>(num_));
                } else {
                    // The shortest text that reads back the same; never the locale's decimal comma.
                    char       buf[32];
                    const auto r = std::to_chars(buf, buf + sizeof(buf), num_);
                    out.append(buf, r.ptr);
                }
                break;
            }
            case Type::kString: DumpString(str_, out); break;
            case Type::kArray:
                out += '[';
                for (size_t i = 0; i < items_.size(); ++i) {
                    if (i) out += ',';
                    items_[i].DumpTo(out);
                }
                out += ']';
                break;
            case Type::kObject:
                out += '{';
                for (size_t i = 0; i < members_.size(); ++i) {
                    if (i) out += ',';
                    DumpString(members_[i].first, out);
                    out += ':';
                    members_[i].second.DumpTo(out);
                }
                out += '}';
                break;
        }
    }

    struct Parser {
        std::string_view text;
        size_t           pos = 0;
        std::string      error;

        void Space() {
            while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\n' || text[pos] == '\r'))
                ++pos;
        }
        bool Fail(const char* why) {
            if (error.empty()) error = why;
            return false;
        }
        bool Literal(std::string_view word) {
            if (text.substr(pos, word.size()) != word) return Fail("unknown word");
            pos += word.size();
            return true;
        }
        bool Hex4(uint32_t& v) {
            if (pos + 4 > text.size()) return Fail("short \\u escape");
            v = 0;
            for (int i = 0; i < 4; ++i) {
                const char c = text[pos++];
                v <<= 4;
                if (c >= '0' && c <= '9') v |= c - '0';
                else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
                else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
                else return Fail("bad \\u escape");
            }
            return true;
        }
        static void Utf8(uint32_t cp, std::string& out) {
            if (cp < 0x80) {
                out += static_cast<char>(cp);
            } else if (cp < 0x800) {
                out += static_cast<char>(0xC0 | (cp >> 6));
                out += static_cast<char>(0x80 | (cp & 0x3F));
            } else if (cp < 0x10000) {
                out += static_cast<char>(0xE0 | (cp >> 12));
                out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                out += static_cast<char>(0x80 | (cp & 0x3F));
            } else {
                out += static_cast<char>(0xF0 | (cp >> 18));
                out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
                out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                out += static_cast<char>(0x80 | (cp & 0x3F));
            }
        }
        bool String(std::string& out) {
            ++pos;  // the opening quote
            while (pos < text.size()) {
                const char c = text[pos++];
                if (c == '"') return true;
                if (static_cast<unsigned char>(c) < 0x20) return Fail("control character in a string");
                if (c != '\\') {
                    out += c;
                    continue;
                }
                if (pos >= text.size()) break;
                switch (text[pos++]) {
                    case '"': out += '"'; break;
                    case '\\': out += '\\'; break;
                    case '/': out += '/'; break;
                    case 'b': out += '\b'; break;
                    case 'f': out += '\f'; break;
                    case 'n': out += '\n'; break;
                    case 'r': out += '\r'; break;
                    case 't': out += '\t'; break;
                    case 'u': {
                        uint32_t cp = 0;
                        if (!Hex4(cp)) return false;
                        if (cp >= 0xD800 && cp <= 0xDBFF && text.substr(pos, 2) == "\\u") {
                            pos += 2;
                            uint32_t low = 0;
                            if (!Hex4(low)) return false;
                            if (low >= 0xDC00 && low <= 0xDFFF) {
                                cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                            } else {
                                Utf8(0xFFFD, out);
                                cp = low;
                            }
                        }
                        if (cp >= 0xD800 && cp <= 0xDFFF) cp = 0xFFFD;  // a lone surrogate
                        Utf8(cp, out);
                        break;
                    }
                    default: return Fail("bad escape");
                }
            }
            return Fail("unterminated string");
        }
        bool Number(double& out) {
            const size_t start = pos;
            if (pos < text.size() && text[pos] == '-') ++pos;
            const size_t digits = pos;
            while (pos < text.size() && ((text[pos] >= '0' && text[pos] <= '9') || text[pos] == '.' ||
                                         text[pos] == 'e' || text[pos] == 'E' || text[pos] == '+' || text[pos] == '-'))
                ++pos;
            if (pos == digits) return Fail("expected a value");
            const char* first = text.data() + start;  // from_chars ignores the locale; strtod doesn't
            const char* last  = text.data() + pos;
            const auto  r     = std::from_chars(first, last, out);
            if (r.ec != std::errc() || r.ptr != last) return Fail("bad number");
            return true;
        }
        bool Value(Json& out, int depth) {
            if (depth > 64) return Fail("nested too deep");
            Space();
            if (pos >= text.size()) return Fail("expected a value");
            switch (text[pos]) {
                case 'n': return Literal("null");
                case 't': out = Json(true); return Literal("true");
                case 'f': out = Json(false); return Literal("false");
                case '"': out = Json(""); return String(out.str_);
                case '[': {
                    ++pos;
                    out = Array();
                    Space();
                    if (pos < text.size() && text[pos] == ']') return ++pos, true;
                    for (;;) {
                        Json item;
                        if (!Value(item, depth + 1)) return false;
                        out.items_.push_back(std::move(item));
                        Space();
                        if (pos < text.size() && text[pos] == ',') { ++pos; continue; }
                        if (pos < text.size() && text[pos] == ']') return ++pos, true;
                        return Fail("expected , or ]");
                    }
                }
                case '{': {
                    ++pos;
                    out = Object();
                    Space();
                    if (pos < text.size() && text[pos] == '}') return ++pos, true;
                    for (;;) {
                        Space();
                        if (pos >= text.size() || text[pos] != '"') return Fail("expected a key");
                        std::string key;
                        if (!String(key)) return false;
                        Space();
                        if (pos >= text.size() || text[pos] != ':') return Fail("expected :");
                        ++pos;
                        Json value;
                        if (!Value(value, depth + 1)) return false;
                        out.Set(key, std::move(value));
                        Space();
                        if (pos < text.size() && text[pos] == ',') { ++pos; continue; }
                        if (pos < text.size() && text[pos] == '}') return ++pos, true;
                        return Fail("expected , or }");
                    }
                }
                default: {
                    double n = 0;
                    if (!Number(n)) return false;
                    out = Json(n);
                    return true;
                }
            }
        }
    };

    Type                                      type_ = Type::kNull;
    bool                                      bool_ = false;
    double                                    num_  = 0;
    std::string                               str_;
    std::vector<Json>                         items_;
    std::vector<std::pair<std::string, Json>> members_;
};

// UTF-8 <-> UTF-16, for paths.
inline std::wstring Widen(std::string_view s) {
    if (s.empty()) return {};
    const int    n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}
inline std::string Narrow(std::wstring_view w) {
    if (w.empty()) return {};
    const int   n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

namespace detail {

// Newline-delimited JSON over a byte pipe.
class Lines {
public:
    explicit Lines(HANDLE pipe = nullptr) : pipe_(pipe) {}
    HANDLE pipe() const { return pipe_; }
    void   Close() {
        if (pipe_) CloseHandle(pipe_);
        pipe_ = nullptr;
    }
    bool Send(const Json& message) {
        if (!pipe_) return false;
        const std::string data  = message.Dump() + "\n";
        DWORD             wrote = 0;
        return WriteFile(pipe_, data.data(), static_cast<DWORD>(data.size()), &wrote, nullptr) && wrote == data.size();
    }
    // Whether Receive has something to read; false too when the pipe broke (`broken`).
    bool Ready(bool& broken) {
        DWORD waiting = 0;
        broken        = !pipe_ || !PeekNamedPipe(pipe_, nullptr, 0, nullptr, &waiting, nullptr);
        return pending_.find('\n') != std::string::npos || waiting > 0;
    }
    // The next message; false when the pipe broke or sent something that isn't JSON.
    bool Receive(Json& message) {
        if (!pipe_) return false;
        for (;;) {
            const size_t nl = pending_.find('\n');
            if (nl != std::string::npos) {
                const bool ok = Json::Parse(std::string_view(pending_).substr(0, nl), message);
                pending_.erase(0, nl + 1);
                return ok && message.IsObject();
            }
            char  buf[4096];
            DWORD got = 0;
            if (!ReadFile(pipe_, buf, sizeof(buf), &got, nullptr) || got == 0) return false;
            pending_.append(buf, got);
        }
    }

private:
    HANDLE      pipe_ = nullptr;
    std::string pending_;
};

inline HANDLE HandleOf(const Json& value) {
    return value.IsNumber() ? reinterpret_cast<HANDLE>(static_cast<uintptr_t>(value.Number())) : nullptr;
}

}  // namespace detail

// ---------------------------------------------------------------------------------------------
// Connection: the add-on's line to Ombra.

// Why Ombra started the add-on, from the hello's reply.
struct Run {
    std::string trigger;  // "clip_action" or "game"
    std::string action;   // clip_action: its id from addon.json
    std::string path;     // clip_action: the clip (with scope clip_read), for showing; open it with ReadClip
    std::string game;     // game: its exe's name, "cs2.exe"
    std::string name;     // game: what the user's Games list calls it
};

// The clip a clip action was started for (ReadClip).
struct ClipInfo {
    std::string              path;
    HANDLE                   file = nullptr;  // read only, yours to close (the path itself won't open
                                              // for a confined add-on)
    std::string              codec;           // "h264", "hevc", "av1"
    int                      width = 0, height = 0;
    double                   fps      = 0;
    double                   duration = 0;    // seconds
    std::vector<std::string> audio_tracks;
};

class Connection {
public:
    Connection() = default;
    ~Connection() { link_.Close(); }
    Connection(const Connection&)            = delete;
    Connection& operator=(const Connection&) = delete;

    // Takes the connection Ombra handed this process (`--ombra-pipe=<n>` on its command line).
    // False when it was started some other way.
    bool Open() {
        const wchar_t* arg = std::wcsstr(GetCommandLineW(), L"--ombra-pipe=");
        if (!arg) return Failed("not_started_by_ombra", "no --ombra-pipe= on the command line");
        return Open(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(std::wcstoull(arg + 13, nullptr, 10))));
    }
    // Takes `pipe` (closed with the Connection).
    bool Open(HANDLE pipe) {
        link_.Close();
        link_ = detail::Lines(pipe);
        return pipe ? true : Failed("not_started_by_ombra", "no connection");
    }

    // Says hello; must come first. `run` gets why Ombra started the add-on.
    bool Hello(Run* run = nullptr) {
        Json hello = Json::Object();
        hello.Set("type", "hello").Set("id", next_id_++).Set("api", kApiVersion);
        Json reply;
        if (!link_.Send(hello) || !link_.Receive(reply)) return Failed("disconnected", "Ombra closed the connection");
        if (!Ok(reply)) return Failed(reply["error"].String(), reply["message"].String());
        engine_   = reply["engine"].String();
        language_ = reply["language"].String();
        if (reply["settings"].IsObject()) settings_ = reply["settings"];
        if (run) {
            const Json& r = reply["run"];
            run->trigger  = r["trigger"].String();
            run->action   = r["action"].String();
            run->path     = r["path"].String();
            run->game     = r["game"].String();
            run->name     = r["name"].String();
        }
        return true;
    }
    // Ombra's version, after Hello.
    const std::string& EngineVersion() const { return engine_; }
    // The add-on's settings, after Hello: {"<setting id>": value} for each setting addon.json
    // declares (an info setting has none), the user's value or its default. A "settings" event
    // (NextEvent) means the user saved new values mid-run; this already holds them then.
    const Json& Settings() const { return settings_; }
    // The language Ombra shows ("en", "pt-BR", ...), after Hello: what the user reads in it.
    const std::string& Language() const { return language_; }

    // Sends {"type":type, "id", ...fields} and returns the reply. A broken connection answers
    // {"ok":false, "error":"disconnected"}. Events that arrive first are kept for NextEvent.
    Json Request(std::string_view type, Json fields = Json::Object()) {
        const int id = next_id_++;
        fields.Set("type", Json(type)).Set("id", id);
        if (link_.Send(fields)) {
            Json message;
            while (link_.Receive(message)) {
                if (message["type"].String() == "event") {
                    TakeSettings(message);
                    events_.push_back(std::move(message));
                    continue;
                }
                if (message["id"].Number(-1) != id) continue;  // not ours (no request is pipelined)
                if (!Ok(message)) Failed(message["error"].String(), message["message"].String());
                return message;
            }
        }
        Failed("disconnected", "Ombra closed the connection");
        Json broken = Json::Object();
        broken.Set("ok", false).Set("error", "disconnected");
        return broken;
    }
    // A reply that isn't a refusal.
    static bool Ok(const Json& reply) { return reply["ok"].Bool(true) && reply.IsObject(); }

    // The next event if one has arrived, without waiting for it: for an add-on with something of its
    // own to wait on. False when none has, with ErrorCode() empty, or when the connection closed
    // ("disconnected"): exit then.
    bool PollEvent(Json& event) {
        for (;;) {
            if (!events_.empty()) return NextEvent(event);
            bool broken = false;
            if (!link_.Ready(broken))
                return broken ? Failed("disconnected", "Ombra closed the connection") : Failed("", "");
            if (!link_.Receive(event)) return Failed("disconnected", "Ombra closed the connection");
            if (event["type"].String() != "event") continue;
            TakeSettings(event);
            return true;
        }
    }

    // Blocks for the next event ("settings", "stopping", and those a "subscribe" request asked for);
    // false when the connection closed.
    bool NextEvent(Json& event) {
        if (!events_.empty()) {
            event = std::move(events_.front());
            events_.pop_front();
            return true;
        }
        while (link_.Receive(event)) {
            if (event["type"].String() != "event") continue;
            TakeSettings(event);
            return true;
        }
        return Failed("disconnected", "Ombra closed the connection");
    }

    // Scope clips: marks the moment `seconds_ago` in what Ombra keeps; every file that covers it gets
    // the marker. `kind`: generic, kill, death, assist, win, loss, objective, highlight, round_start
    // or round_end. `label`: at most 64 characters. Errors: replay_off (nothing is being kept),
    // too_many_markers.
    bool Mark(std::string_view kind, std::string_view label = {}, double seconds_ago = 0, bool important = false) {
        Json fields = Json::Object();
        fields.Set("kind", Json(kind));
        if (!label.empty()) fields.Set("label", Json(label));
        if (seconds_ago > 0) fields.Set("at", -seconds_ago);
        if (important) fields.Set("important", true);
        return Ok(Request("marker", std::move(fields)));
    }
    // Scope clips: saves the last `before` seconds and the next `after` as a clip. Returns at once;
    // asking again before `after` has passed makes that clip longer instead of saving another.
    // Error: replay_off.
    bool SaveClip(double before, double after = 0, std::string_view title = {}) {
        Json fields = Json::Object();
        fields.Set("before", before).Set("after", after);
        if (!title.empty()) fields.Set("title", Json(title));
        return Ok(Request("clip", std::move(fields)));
    }

    // Scope clip_read: the clip this run is for, opened read only.
    bool ReadClip(ClipInfo& clip) {
        const Json reply = Request("clip_read");
        if (!Ok(reply)) return false;
        clip.path     = reply["path"].String();
        clip.file     = detail::HandleOf(reply["handle"]);
        clip.codec    = reply["codec"].String();
        clip.width    = static_cast<int>(reply["width"].Number());
        clip.height   = static_cast<int>(reply["height"].Number());
        clip.fps      = reply["fps"].Number();
        clip.duration = reply["duration"].Number();
        clip.audio_tracks.clear();
        for (const Json& t : reply["audio_tracks"].Items()) clip.audio_tracks.push_back(t.String());
        return clip.file ? true : Failed("failed", "no handle in clip_read's reply");
    }
    // Scope clip_write: a new hidden file beside the clip, read and write, yours to close before
    // FinishClip. `label` (1-32 bytes, empty: the add-on's name) ends the new clip's name:
    // "<clip> (<label>).mp4". One per run.
    HANDLE WriteClip(std::string_view label = {}) {
        Json fields = Json::Object();
        if (!label.empty()) fields.Set("label", Json(label));
        const Json reply = Request("clip_write", std::move(fields));
        return Ok(reply) ? detail::HandleOf(reply["handle"]) : nullptr;
    }
    // Scope clip_write: checks the written file is a clip and lists it in Clips beside its source.
    // `path` gets its path. Errors: still_open (close the handle first), not_a_clip (deleted).
    bool FinishClip(std::string* path = nullptr) {
        const Json reply = Request("clip_write_finish");
        if (!Ok(reply)) return false;
        if (path) *path = reply["path"].String();
        return true;
    }
    // Scope progress: what the clip's progress shows. `fraction` 0..1, or negative for none;
    // `text` at most 128 bytes. The user may cancel, which ends the add-on's process at once.
    bool Progress(double fraction, std::string_view text = {}) {
        Json fields = Json::Object();
        if (fraction >= 0) fields.Set("fraction", fraction < 1 ? fraction : 1.0);
        if (!text.empty()) fields.Set("text", Json(text));
        return Ok(Request("progress", std::move(fields)));
    }
    // Lines into Ombra's log, named after the add-on (no scope needed). Each line is cut at 1000
    // bytes; Ombra's log keeps the first 500 lines of a run. A developer's add-on's lines also
    // show in `ombra addon run` and on its card.
    bool Log(std::string_view text) {
        Json fields = Json::Object();
        fields.Set("text", Json(text));
        return Ok(Request("log", std::move(fields)));
    }
    // Why this run failed, in one short sentence for the user (no scope needed): Ombra's failure
    // toast shows it under your add-on's name instead of "See the log". Write it in Language(),
    // plain text, at most 120 bytes; a later call replaces it. It is shown only if the process
    // then exits with a non-zero code: return one right after (a crash shows no sentence).
    bool Fail(std::string_view sentence) {
        Json fields = Json::Object();
        fields.Set("text", Json(sentence));
        return Ok(Request("fail", std::move(fields)));
    }

    // The last failure: a stable code ("not_allowed", "busy", "disconnected", ...) and a sentence.
    const std::string& ErrorCode() const { return error_code_; }
    const std::string& ErrorMessage() const { return error_message_; }

private:
    friend class FramePass;
    bool Failed(std::string code, std::string message) {
        error_code_    = std::move(code);
        error_message_ = std::move(message);
        return false;
    }
    void TakeSettings(const Json& event) {
        if (event["event"].String() == "settings" && event["settings"].IsObject()) settings_ = event["settings"];
    }

    detail::Lines    link_;
    int              next_id_ = 1;
    std::string      engine_, language_;
    Json             settings_ = Json::Object();
    std::deque<Json> events_;
    std::string      error_code_, error_message_;
};

#ifndef OMBRA_NO_FRAME_PASS

// ---------------------------------------------------------------------------------------------
// FramePass: change a clip's frames on the GPU (scopes clip_read and clip_write).
//
// Ombra decodes the run's clip and hands each frame to the add-on as a BGRA texture; for each one
// the add-on hands back one frame or none, and Ombra encodes those into a new clip beside the
// source, keeping its audio and markers. The new clip runs at `fps` frames a second (at most the
// source's), one frame every 1/fps from the source time of the first frame handed back: hand
// back none for the first frames and the clip starts later, audio with it.

struct FramePassOptions {
    std::string label;    // ends the new clip's name, as WriteClip's; empty: the add-on's name
    int         fps = 0;  // the new clip's frame rate, whole, at most the source's; 0: the source's
};

// One decoded frame, and where to draw a frame to hand back. Both textures are Width() x Height()
// BGRA, usable as shader resources and render targets, and only during the callback: copy what
// you need to keep before returning. Views made on them once stay valid for the whole pass.
struct Frame {
    ID3D11Texture2D* input  = nullptr;  // the decoded frame; leave it unchanged
    ID3D11Texture2D* output = nullptr;  // what kHandBack sends to the encoder
    int              index  = 0;        // from 0
    double           time   = 0;        // seconds in the source clip
};

// What a callback answers.
enum class FrameAnswer {
    kHandBack,  // encode what is in output now
    kSkip,      // nothing for this frame (after the last one: nothing more held)
    kStop,      // end the pass: the new clip is discarded
};

class FramePass {
public:
    FramePass() = default;
    ~FramePass() { Release(); }
    FramePass(const FramePass&)            = delete;
    FramePass& operator=(const FramePass&) = delete;

    // Asks Ombra for the pass and makes a D3D11 device on the GPU that decodes, holding both
    // textures. Then Run must follow within 10 s: Ombra waits that long for each answer.
    bool Start(Connection& ombra, const FramePassOptions& options = {}) {
        Release();
        ombra_ = &ombra;
        Json fields = Json::Object();
        if (!options.label.empty()) fields.Set("label", Json(options.label));
        if (options.fps > 0) fields.Set("fps", options.fps);
        const Json reply = ombra.Request("frame_pass", std::move(fields));
        if (!Connection::Ok(reply)) return Fail(ombra.ErrorCode(), ombra.ErrorMessage());
        link_ = detail::Lines(detail::HandleOf(reply["handle"]));
        if (!link_.pipe()) return Fail("failed", "no handle in frame_pass's reply");

        Json open;
        if (!link_.Receive(open) || open["type"].String() != "open") return Fail("failed", "the exporter didn't open");
        width_   = static_cast<int>(open["width"].Number());
        height_  = static_cast<int>(open["height"].Number());
        fps_     = open["fps"].Number();
        out_fps_ = open["out_fps"].Number();
        frames_  = static_cast<int64_t>(open["frames"].Number());

        const uint64_t luid_num = std::strtoull(open["adapter"].String().c_str(), nullptr, 16);
        const LUID     luid{static_cast<DWORD>(luid_num & 0xFFFFFFFFu), static_cast<LONG>(luid_num >> 32)};
        IDXGIFactory4* factory = nullptr;
        IDXGIAdapter*  adapter = nullptr;
        HRESULT        hr      = CreateDXGIFactory1(__uuidof(IDXGIFactory4), reinterpret_cast<void**>(&factory));
        if (SUCCEEDED(hr)) hr = factory->EnumAdapterByLuid(luid, __uuidof(IDXGIAdapter), reinterpret_cast<void**>(&adapter));
        if (SUCCEEDED(hr))
            hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                   D3D11_SDK_VERSION, &device_, nullptr, &context_);
        if (adapter) adapter->Release();
        if (factory) factory->Release();
        if (FAILED(hr)) return Fail("failed", "no D3D11 device on the clip's GPU");

        ID3D11Device1* device1 = nullptr;
        hr = device_->QueryInterface(__uuidof(ID3D11Device1), reinterpret_cast<void**>(&device1));
        if (SUCCEEDED(hr))
            hr = device1->OpenSharedResource1(detail::HandleOf(open["input"]), __uuidof(ID3D11Texture2D),
                                              reinterpret_cast<void**>(&input_));
        if (SUCCEEDED(hr))
            hr = device1->OpenSharedResource1(detail::HandleOf(open["output"]), __uuidof(ID3D11Texture2D),
                                              reinterpret_cast<void**>(&output_));
        if (device1) device1->Release();
        // The handles were duplicated into this process for us; the textures hold what they need.
        CloseHandle(detail::HandleOf(open["input"]));
        CloseHandle(detail::HandleOf(open["output"]));
        if (SUCCEEDED(hr)) hr = input_->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(&in_mutex_));
        if (SUCCEEDED(hr)) hr = output_->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(&out_mutex_));
        if (FAILED(hr)) return Fail("failed", "couldn't open the shared frames");
        return true;
    }

    // After Start: the device and its immediate context (the pass's, released with it).
    ID3D11Device*        Device() const { return device_; }
    ID3D11DeviceContext* Context() const { return context_; }
    int                  Width() const { return width_; }
    int                  Height() const { return height_; }
    double               SourceFps() const { return fps_; }
    double               Fps() const { return out_fps_; }      // the new clip's
    int64_t              FrameCount() const { return frames_; }  // about how many come in

    // Called for each frame in order.
    using FrameFn = std::function<FrameAnswer(const Frame&)>;
    // Called after the last frame with the output texture, again after each kHandBack (at most
    // SourceFps() times): frames the add-on still holds. kSkip when none is left.
    using FlushFn = std::function<FrameAnswer(ID3D11Texture2D* output)>;

    // Runs every frame through `on_frame`, then `on_flush`, waits for Ombra to finish encoding,
    // and lists the new clip in Clips (FinishClip); `path` gets its path. False when anything
    // failed or a callback stopped it; ErrorCode()/ErrorMessage() say why.
    bool Run(const FrameFn& on_frame, const FlushFn& on_flush = nullptr, std::string* path = nullptr) {
        if (!device_) return Fail("failed", "Start didn't succeed");
        Json open = Json::Object();
        if (!link_.Send(open.Set("type", "open"))) return Broken();
        for (;;) {
            Json message;
            if (!link_.Receive(message)) return Broken();
            const std::string& type = message["type"].String();
            if (type == "frame") {
                if (in_mutex_->AcquireSync(1, kWaitMs) != S_OK) return Abort("the frame didn't arrive");
                if (out_mutex_->AcquireSync(0, kWaitMs) != S_OK) {
                    in_mutex_->ReleaseSync(0);
                    return Abort("the output frame wasn't free");
                }
                const Frame frame{input_, output_, static_cast<int>(message["index"].Number()), message["time"].Number()};
                const FrameAnswer answer = on_frame(frame);
                in_mutex_->ReleaseSync(0);
                if (!Answer("frame", answer)) return false;
            } else if (type == "end") {
                if (out_mutex_->AcquireSync(0, kWaitMs) != S_OK) return Abort("the output frame wasn't free");
                if (!Answer("end", on_flush ? on_flush(output_) : FrameAnswer::kSkip)) return false;
            } else if (type == "done") {
                link_.Close();  // before finishing: Ombra waits for the exporter to exit
                return ombra_->FinishClip(path) ? true : Fail(ombra_->ErrorCode(), ombra_->ErrorMessage());
            } else if (type == "error") {
                link_.Close();
                return Fail("failed", message["message"].String());
            } else {
                return Abort("unknown message from the exporter");
            }
        }
    }

    const std::string& ErrorCode() const { return error_code_; }
    const std::string& ErrorMessage() const { return error_message_; }

private:
    static constexpr DWORD kWaitMs = 10000;  // Ombra's own limit for each answer and texture

    // Gives the output texture back (to the encoder with kHandBack) and answers.
    bool Answer(const char* type, FrameAnswer answer) {
        const bool hand_back = answer == FrameAnswer::kHandBack;
        out_mutex_->ReleaseSync(hand_back ? 1 : 0);
        if (answer == FrameAnswer::kStop) return Abort("the add-on stopped the pass");
        Json message = Json::Object();
        message.Set("type", type).Set("output", hand_back);
        return link_.Send(message) ? true : Broken();
    }
    bool Abort(std::string why) {
        link_.Close();  // the exporter fails the clip; finishing then deletes it
        return Fail("failed", std::move(why));
    }
    bool Broken() {
        link_.Close();
        return Fail("disconnected", "the exporter closed the frame pipe");
    }
    bool Fail(std::string code, std::string message) {
        error_code_    = std::move(code);
        error_message_ = std::move(message);
        if (ombra_) ombra_->Failed(error_code_, error_message_);
        return false;
    }
    template <class T>
    static void Drop(T*& p) {
        if (p) p->Release();
        p = nullptr;
    }
    void Release() {
        link_.Close();
        Drop(in_mutex_);
        Drop(out_mutex_);
        Drop(input_);
        Drop(output_);
        Drop(context_);
        Drop(device_);
    }

    Connection*          ombra_     = nullptr;
    detail::Lines        link_;
    ID3D11Device*        device_    = nullptr;
    ID3D11DeviceContext* context_   = nullptr;
    ID3D11Texture2D*     input_     = nullptr;
    ID3D11Texture2D*     output_    = nullptr;
    IDXGIKeyedMutex*     in_mutex_  = nullptr;
    IDXGIKeyedMutex*     out_mutex_ = nullptr;
    int                  width_ = 0, height_ = 0;
    double               fps_ = 0, out_fps_ = 0;
    int64_t              frames_ = 0;
    std::string          error_code_, error_message_;
};

#endif  // OMBRA_NO_FRAME_PASS

}  // namespace ombra
