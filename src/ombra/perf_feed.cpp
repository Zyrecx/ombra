#include "ombra/perf_feed.h"

#include "ombra/encode_target.h"
#include "ombra/log.h"

#include <algorithm>
#include <utility>

namespace ombra {

namespace {

bool SameNode(const GpuNode& a, const GpuNode& b) { return a.node == b.node && SameLuid(a.adapter, b.adapter); }

}  // namespace

std::optional<PerfNumber> PerfNumberOf(const std::string& name) {
    for (const PerfNumberName& n : kPerfNumberNames)
        if (name == n.name) return n.number;
    return std::nullopt;
}

void GamePerfReader::Read(PerfSource& source, PerfNumbers want, PerfReading& out) {
    if (!(want & kGamePerfNumbers) || !game_) {
        last_.clear();  // counted from anew when it is wanted again
        render_busy_.reset();
        return;
    }
    std::vector<NodeCounters> now;
    const int64_t             at = source.Now();
    if (!game_->Read(now)) {
        last_.clear();
        render_busy_.reset();
        return;
    }
    const int64_t elapsed = at - last_at_;
    const bool    counted = !last_.empty() && elapsed > 0;
    uint32_t               presents = 0;  // on the node that got most: a frame is one packet there
    uint64_t               busiest = 0, current = 0;
    std::optional<GpuNode> render;
    for (const NodeCounters& n : now) {
        presents_ |= n.presents != 0;
        const auto before = std::find_if(last_.begin(), last_.end(), [&](const NodeCounters& l) { return SameNode(l.at, n.at); });
        if (before == last_.end()) continue;
        presents = (std::max)(presents, n.presents - before->presents);
        // Presents can be queued on the GPU that owns the display, so where it renders is told by the
        // work: the 3D node it kept busy longest.
        if (!n.draws || n.busy <= before->busy) continue;
        const uint64_t busy = n.busy - before->busy;
        if (render_ && SameNode(*render_, n.at)) current = busy;
        if (busy > busiest) {
            busiest = busy;
            render  = n.at;
        }
    }
    if (current && current >= busiest / 2) render = render_;  // two close ones don't take turns
    last_    = std::move(now);
    last_at_ = at;
    if (counted && presents_ && HasNumber(want, PerfNumber::kFps)) out.fps = presents * 1e7 / static_cast<double>(elapsed);
    if (render && (!render_ || !SameNode(*render_, *render))) {
        render_ = render;
        render_busy_.reset();
    }
    // Not while it draws nothing (minimized): its GPU may sleep, and asking would wake it.
    if (!render) {
        render_busy_.reset();
        return;
    }
    if (HasNumber(want, PerfNumber::kGpuLoad)) {
        const std::optional<uint64_t> busy = source.NodeBusy(*render_);
        if (busy && render_busy_ && *busy >= *render_busy_)
            out.gpu_load = (std::min)(100.0, static_cast<double>(*busy - *render_busy_) * 100.0 / static_cast<double>(elapsed));
        render_busy_ = busy;
    } else {
        render_busy_.reset();
    }
    if (HasNumber(want, PerfNumber::kGpuTemp) || HasNumber(want, PerfNumber::kGpuPower) ||
        HasNumber(want, PerfNumber::kGpuMemoryClock)) {
        const GpuSensors s = source.Sensors(render_->adapter);
        if (HasNumber(want, PerfNumber::kGpuTemp)) out.gpu_temp = s.temp;
        if (HasNumber(want, PerfNumber::kGpuPower)) out.gpu_power = s.power;
        if (HasNumber(want, PerfNumber::kGpuMemoryClock)) out.gpu_memory_clock = s.memory_clock;
    }
}

struct PerfFeed::Game {
    Game(std::unique_ptr<PerfSource::Game> game) : readable(game != nullptr), reader(std::move(game)) {}
    const bool     readable;
    GamePerfReader reader;  // the tick's
};

PerfFeed::PerfFeed(std::unique_ptr<PerfSource> source, Publish publish, Dropped dropped, uint32_t period_ms)
    : source_(std::move(source)), publish_(std::move(publish)), dropped_(std::move(dropped)), period_ms_(period_ms) {}

PerfFeed::~PerfFeed() { Stop(); }

std::shared_ptr<PerfFeed::Game> PerfFeed::OpenGame(uint64_t session, uint32_t pid, const std::wstring& exe) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (const auto it = games_.find(session); it != games_.end())
            if (std::shared_ptr<Game> game = it->second.lock()) return game;
    }
    auto game = std::make_shared<Game>(source_->Open(pid, exe));
    if (!game->readable) return game;
    std::lock_guard<std::mutex> lock(mutex_);
    std::erase_if(games_, [](const auto& g) { return g.second.expired(); });
    // Another add-on may have opened it meanwhile: both read the one.
    if (std::shared_ptr<Game> other = games_[session].lock()) return other;
    games_[session] = game;
    return game;
}

bool PerfFeed::Readable(const Game& game) { return game.readable; }

void PerfFeed::Set(uint64_t run_id, const std::string& addon, std::shared_ptr<Game> game, PerfNumbers want) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopped_) return;
    if (!want) {
        clients_.erase(run_id);
        return;
    }
    // Asking again about the same game goes on counting, so an add-on that asks often still gets events.
    const auto had = clients_.find(run_id);
    const auto unread = [](const std::shared_ptr<Game>& g) { return !g || !g->readable; };  // nothing to count
    const bool same   = had != clients_.end() && (had->second.game == game || (unread(had->second.game) && unread(game)));
    const bool fresh  = !same || had->second.fresh;
    const bool idle   = clients_.empty() || !timer_;
    clients_[run_id] = Client{addon, std::move(game), want, fresh};
    if (!timer_) timer_ = PoolTimer::Create([this] { Tick(); });
    if (!timer_) {
        Log::Warn("numbers: no timer: none are read");
        return;
    }
    if (idle && !ticking_) timer_->Arm(0);
}

void PerfFeed::Drop(uint64_t run_id) {
    std::shared_ptr<Game> last;  // closed outside the lock
    std::lock_guard<std::mutex> lock(mutex_);
    if (const auto it = clients_.find(run_id); it != clients_.end()) {
        last = std::move(it->second.game);
        clients_.erase(it);
    }
    if (clients_.empty() && timer_) timer_->Disarm();
}

void PerfFeed::Stop() {
    std::unique_ptr<PoolTimer> timer;  // its end waits for a read: not under the lock
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopped_ = true;
        clients_.clear();
        timer = std::move(timer_);
    }
}

size_t PerfFeed::Clients() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return clients_.size();
}

// The first numbers come this soon after an add-on asks, so a panel that comes back with its game isn't empty for
// a second. Shorter, and one frame more or less would show: +-4 fps at any rate with this.
// A game read for the first time gets its GPU load one read later: the first tells which GPU it is on.
static constexpr uint32_t kFirstMs = 250;

void PerfFeed::Tick() {
    struct GameRead {
        std::shared_ptr<Game> game;
        PerfNumbers           want = 0;
        PerfReading           reading;
    };
    std::vector<GameRead> reads;
    PerfNumbers           all = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_ || ticking_ || clients_.empty()) return;
        ticking_ = true;
        for (const auto& [run, c] : clients_) {
            all |= c.want;
            auto it = std::find_if(reads.begin(), reads.end(), [&](const GameRead& r) { return r.game == c.game; });
            if (it == reads.end()) it = reads.insert(reads.end(), GameRead{c.game, 0, {}});
            it->want |= c.want;
        }
    }
    for (GameRead& r : reads)
        if (r.game) r.game->reader.Read(*source_, r.want, r.reading);
    const std::optional<double> dropped = HasNumber(all, PerfNumber::kDropped) && dropped_ ? dropped_() : std::nullopt;

    std::lock_guard<std::mutex> lock(mutex_);
    ticking_ = false;
    if (stopped_) return;
    bool any = false;  // sent: the others' numbers keep their full second
    for (auto& [run, c] : clients_) {
        const auto it = std::find_if(reads.begin(), reads.end(), [&](const GameRead& r) { return r.game == c.game; });
        if (it == reads.end() || std::exchange(c.fresh, false)) continue;
        const auto  only = [&](PerfNumber n, const std::optional<double>& v) { return HasNumber(c.want, n) ? v : std::nullopt; };
        PerfReading mine;
        mine.fps              = only(PerfNumber::kFps, it->reading.fps);
        mine.gpu_load         = only(PerfNumber::kGpuLoad, it->reading.gpu_load);
        mine.gpu_temp         = only(PerfNumber::kGpuTemp, it->reading.gpu_temp);
        mine.gpu_power        = only(PerfNumber::kGpuPower, it->reading.gpu_power);
        mine.gpu_memory_clock = only(PerfNumber::kGpuMemoryClock, it->reading.gpu_memory_clock);
        mine.dropped          = only(PerfNumber::kDropped, dropped);
        publish_(c.addon, c.want, mine);
        any = true;
    }
    if (!clients_.empty() && timer_) timer_->Arm(any ? period_ms_ : (std::min)(kFirstMs, period_ms_));
}

}  // namespace ombra
