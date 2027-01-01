// The performance numbers an add-on can ask for (protocol.h "numbers"): the game's frame rate, its
// GPU's load, temperature, power and memory clock, and the frames Ombra's clips lose.
//
// Costs nothing unless used: no read, thread or handle until a running add-on asks, only the numbers
// asked for, once a second for everyone together, and the timer rests once the last one is gone.
//
// On Windows the frame rate needs no admin rights and nothing inside the game: it counts the packets each
// process queues per GPU node (D3DKMTQueryStatistics), and every Present queues one software packet.
#pragma once

#include "ombra/gpu_types.h"
#include "ombra/pool_timer.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace ombra {

enum class PerfNumber : uint32_t {
    kFps            = 1u << 0,  // the game's presents a second
    kGpuLoad        = 1u << 1,  // percent, of the engine the game renders on, every process counted
    kGpuTemp        = 1u << 2,  // Celsius
    kGpuPower       = 1u << 3,  // percent of what the GPU may draw, as the system reports it
    kGpuMemoryClock = 1u << 4,  // MHz
    kDropped        = 1u << 5,  // frames Ombra's clips lost over the last kDroppedSeconds
};
using PerfNumbers = uint32_t;  // PerfNumber bits
inline constexpr PerfNumbers kGamePerfNumbers = 0x1f;  // read from the game or its GPU
inline constexpr double      kDroppedSeconds  = 10;

struct PerfNumberName {
    PerfNumber  number;
    const char* name;
};
inline constexpr PerfNumberName kPerfNumberNames[] = {
    {PerfNumber::kFps, "fps"},
    {PerfNumber::kGpuLoad, "gpu_load"},
    {PerfNumber::kGpuTemp, "gpu_temp"},
    {PerfNumber::kGpuPower, "gpu_power"},
    {PerfNumber::kGpuMemoryClock, "gpu_memory_clock"},
    {PerfNumber::kDropped, "dropped"},
};
std::optional<PerfNumber> PerfNumberOf(const std::string& name);
inline bool HasNumber(PerfNumbers set, PerfNumber n) { return (set & static_cast<uint32_t>(n)) != 0; }

// One reading. What couldn't be read is absent, never 0.
struct PerfReading {
    std::optional<double> fps, gpu_load, gpu_temp, gpu_power, gpu_memory_clock, dropped;
};

struct GpuNode {
    AdapterId adapter{};
    uint32_t  node = 0;
};

// One process's counters on one GPU node. Both only ever grow while it runs.
struct NodeCounters {
    GpuNode  at;
    uint32_t presents = 0;  // wraps
    uint64_t busy     = 0;  // GPU time, 100 ns
    bool     draws    = true;  // a 3D engine, not one that copies, computes or encodes
};

struct GpuSensors {
    std::optional<double> temp, power, memory_clock;
};

// What the system is asked, apart so tests can answer. Called from one thread at a time, except Open.
class PerfSource {
public:
    // A game's process, opened to read its counters.
    class Game {
    public:
        virtual ~Game() = default;
        // False: it ended. True with nothing in `out`: it hasn't set up a GPU yet.
        virtual bool Read(std::vector<NodeCounters>& out) = 0;
    };
    virtual ~PerfSource() = default;
    // Null: it isn't `exe` any more, or may not be read. Any thread.
    virtual std::unique_ptr<Game> Open(uint32_t pid, const std::wstring& exe) = 0;
    // The time every process kept `node` busy so far, 100 ns.
    virtual std::optional<uint64_t> NodeBusy(const GpuNode& node) = 0;
    virtual GpuSensors Sensors(const AdapterId& adapter) = 0;
    virtual int64_t Now() = 0;  // 100 ns
};
std::unique_ptr<PerfSource> MakePerfSource();

// Turns one game's counters into numbers: every value but the sensors is a difference of two reads.
class GamePerfReader {
public:
    explicit GamePerfReader(std::unique_ptr<PerfSource::Game> game) : game_(std::move(game)) {}
    // The game's numbers in `want` since the last call; the first call only starts counting.
    void Read(PerfSource& source, PerfNumbers want, PerfReading& out);

private:
    std::unique_ptr<PerfSource::Game> game_;
    std::vector<NodeCounters>         last_;
    int64_t                           last_at_  = 0;
    bool                              presents_ = false;  // it was seen to present, so 0 fps means 0
    std::optional<GpuNode>            render_;            // where it renders
    std::optional<uint64_t>           render_busy_;       // NodeBusy(render_) at last_at_
};

// Who asked for what, and the one timer that serves them.
class PerfFeed {
public:
    // Raised on the timer's thread, under the feed's lock: it must not call back into the feed.
    using Publish = std::function<void(const std::string& addon, PerfNumbers want, const PerfReading& reading)>;
    // `dropped`: frames lost over the last kDroppedSeconds; nothing while nothing records.
    using Dropped = std::function<std::optional<double>()>;

    // One game as the feed reads it, shared by the add-ons that ask about it.
    struct Game;

    PerfFeed(std::unique_ptr<PerfSource> source, Publish publish, Dropped dropped, uint32_t period_ms = 1000);
    ~PerfFeed();
    PerfFeed(const PerfFeed&) = delete;
    PerfFeed& operator=(const PerfFeed&) = delete;

    // The game with `session`, shared while anyone holds it. One that couldn't be opened is tried again
    // at the next call. Opens the process, so not under a lock others wait on.
    std::shared_ptr<Game> OpenGame(uint64_t session, uint32_t pid, const std::wstring& exe);
    static bool Readable(const Game& game);

    // Sends `addon` the numbers in `want` from now on, instead of what run `run_id` asked before. 0: none.
    // `game` may be null when `want` has none of kGamePerfNumbers.
    void Set(uint64_t run_id, const std::string& addon, std::shared_ptr<Game> game, PerfNumbers want);
    // Nothing is published for `run_id` once this returns. Never waits for a read.
    void Drop(uint64_t run_id);
    // Ends the timer, waiting for a read under way. Nothing is taken after it.
    void Stop();

    size_t Clients() const;

private:
    struct Client {
        std::string           addon;
        std::shared_ptr<Game> game;
        PerfNumbers           want = 0;
        bool                  fresh = true;  // no reading yet: the next one only starts its counting
    };
    void Tick();

    const std::unique_ptr<PerfSource> source_;
    const Publish                     publish_;
    const Dropped                     dropped_;
    const uint32_t                    period_ms_;

    mutable std::mutex                      mutex_;  // never held across a read
    std::map<uint64_t, Client>              clients_;  // by run id
    std::map<uint64_t, std::weak_ptr<Game>> games_;    // by session
    std::unique_ptr<PoolTimer>              timer_;              // made by the first Set, kept until Stop
    bool                                    ticking_ = false;    // a read is under way, and arms the next
    bool                                    stopped_ = false;
};

}  // namespace ombra
