// The desktop's permission to record a monitor, through its portal (ScreenCast), and the stream it then gives.
// It lives as long as the engine, not as a capture source does: sources are rebuilt often, and a new
// permission can mean a dialog on the screen.
#pragma once

#include <cstdint>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

typedef struct _GDBusConnection GDBusConnection;

namespace ombra {

class Portal;

class ScreenCast {
public:
    enum class State {
        Idle,
        Asking,   // maybe with the desktop's dialog on the screen: no time limit
        Live,
        Refused,  // by the person, or ended by them ("stop sharing"). Stays so until AskAgain.
        Failed,   // no portal, or it stopped: the next Want tries again
    };
    struct Wanted {
        std::string monitor;         // config.h's MonitorSpec::device. The dialog can't be told which: it is what the
                                     // remembered permission is filed under
        bool        cursor = true;
        bool        operator==(const Wanted&) const = default;
    };
    struct Status {
        State       state = State::Idle;
        std::string reason;    // Refused, Failed
        uint32_t    node = 0;  // Live: the PipeWire node
        uint32_t    session = 0;  // counts sessions: another one means the node is another stream
    };

    // `tokens`: the file that remembers permissions. `bus_address`: for tests, empty is the session bus.
    explicit ScreenCast(std::wstring tokens, std::string bus_address = {});
    ~ScreenCast();
    ScreenCast(const ScreenCast&) = delete;
    ScreenCast& operator=(const ScreenCast&) = delete;

    // Asks for it unless that is what runs already, then waits up to `wait_ms` for an answer. One thread calls it.
    Status Want(const Wanted& wanted, uint32_t wait_ms);
    Status Now() const;
    // After Refused: the person asked for recording again, so the next Want may show the dialog.
    void AskAgain();

    // A connection to PipeWire that sees only this stream; the caller's to close. One per capture source.
    // -1 with `error` set.
    int OpenRemote(std::string& error) const;

private:
    void Run();
    void Start(const Wanted& wanted, uint32_t revision);  // on the thread
    void End();                                            // on the thread
    void Set(Status status, uint32_t revision);
    std::string LoadToken(const std::string& monitor) const;
    void        SaveToken(const std::string& monitor, const std::string& token) const;

    const std::wstring            tokens_;
    const std::unique_ptr<Portal> portal_;

    mutable std::mutex      mutex_;
    std::condition_variable changed_;
    bool                    stop_     = false;
    std::optional<Wanted>   wanted_;
    uint32_t                revision_ = 0;  // moves with each new ask
    Status                  status_;
    std::string             handle_;                // the live session's
    GDBusConnection*        connection_ = nullptr;  // the live session's

    bool        closed_ = false;  // on the thread
    std::thread thread_;
};

}  // namespace ombra
