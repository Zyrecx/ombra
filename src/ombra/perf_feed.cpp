#include "ombra/perf_feed.h"

#include "ombra/encode_target.h"
#include "ombra/log.h"
#include "ombra/util.h"

#include <winternl.h>
#include <d3dkmthk.h>

#include <algorithm>
#include <cwchar>
#include <utility>

namespace ombra {

namespace {

constexpr uint32_t kMaxNodes = 64;

bool SameNode(const GpuNode& a, const GpuNode& b) { return a.node == b.node && SameLuid(a.adapter, b.adapter); }

class WindowsPerfSource final : public PerfSource {
public:
    std::unique_ptr<Game> Open(DWORD pid, const std::wstring& exe) override;
    std::optional<uint64_t> NodeBusy(const GpuNode& node) override;
    GpuSensors Sensors(const LUID& adapter) override;
    int64_t Now() override {
        LARGE_INTEGER freq, now;
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&now);
        return static_cast<int64_t>(static_cast<double>(now.QuadPart) * 1e7 / static_cast<double>(freq.QuadPart));
    }
};

struct Adapter {
    LUID              luid{};
    std::vector<bool> draws;             // per node: a 3D engine
    bool              answered = false;  // for this game: it uses this GPU
};

bool NodeDraws(D3DKMT_HANDLE adapter, uint32_t node) {
    D3DKMT_NODEMETADATA     data{};
    D3DKMT_QUERYADAPTERINFO q{};
    data.NodeOrdinalAndAdapterIndex = node;
    q.hAdapter                      = adapter;
    q.Type                          = KMTQAITYPE_NODEMETADATA;
    q.pPrivateDriverData            = &data;
    q.PrivateDriverDataSize         = sizeof(data);
    return D3DKMTQueryAdapterInfo(&q) < 0 || data.NodeData.EngineType == DXGK_ENGINE_TYPE_3D;
}

// Every GPU with its nodes.
std::vector<Adapter> Adapters() {
    std::vector<Adapter>   out;
    D3DKMT_ENUMADAPTERS2   all{};
    if (D3DKMTEnumAdapters2(&all) < 0 || !all.NumAdapters) return out;
    std::vector<D3DKMT_ADAPTERINFO> infos(all.NumAdapters);
    all.pAdapters = infos.data();
    if (D3DKMTEnumAdapters2(&all) < 0) return out;
    for (ULONG i = 0; i < all.NumAdapters; ++i) {
        D3DKMT_QUERYSTATISTICS q{};
        q.Type        = D3DKMT_QUERYSTATISTICS_ADAPTER;
        q.AdapterLuid = infos[i].AdapterLuid;
        if (D3DKMTQueryStatistics(&q) >= 0) {
            Adapter a{infos[i].AdapterLuid, {}, false};
            const uint32_t nodes = (std::min)(static_cast<uint32_t>(q.QueryResult.AdapterInformation.NodeCount), kMaxNodes);
            for (uint32_t node = 0; node < nodes; ++node) a.draws.push_back(NodeDraws(infos[i].hAdapter, node));
            out.push_back(std::move(a));
        }
        D3DKMT_CLOSEADAPTER close{infos[i].hAdapter};
        D3DKMTCloseAdapter(&close);
    }
    return out;
}

class WindowsGame final : public PerfSource::Game {
public:
    explicit WindowsGame(HANDLE process) : process_(process) {}
    ~WindowsGame() override { CloseHandle(process_); }
    bool Read(std::vector<NodeCounters>& out) override {
        out.clear();
        DWORD exit = 0;
        if (!GetExitCodeProcess(process_, &exit) || exit != STILL_ACTIVE) return false;
        if (adapters_.empty()) adapters_ = Adapters();
        bool gone = false;
        for (Adapter& a : adapters_) {
            const size_t before = out.size();
            for (uint32_t node = 0; node < a.draws.size(); ++node) {
                D3DKMT_QUERYSTATISTICS q{};
                q.Type                    = D3DKMT_QUERYSTATISTICS_PROCESS_NODE;
                q.AdapterLuid             = a.luid;
                q.hProcess                = process_;
                q.QueryProcessNode.NodeId = node;
                if (D3DKMTQueryStatistics(&q) < 0) continue;  // also a GPU the game has no device on
                const auto& n = q.QueryResult.ProcessNodeInformation;
                out.push_back({{a.luid, node},
                               n.PacketStatistics.QueuePacket[D3DKMT_SoftwareCommandBuffer].PacketSubmited,
                               static_cast<uint64_t>(n.RunningTime.QuadPart), a.draws[node]});
            }
            const bool answers = out.size() > before;
            gone |= a.answered && !answers;
            a.answered = answers;
        }
        // A GPU left or was reset (its LUID is another now), or the game hasn't set one up yet.
        if (gone || out.empty()) adapters_.clear();
        return true;
    }

private:
    const HANDLE         process_;
    std::vector<Adapter> adapters_;
};

// An anti-cheat may let the process be opened but take rights off the handle.
bool HasRight(HANDLE process, ACCESS_MASK right) {
    PUBLIC_OBJECT_BASIC_INFORMATION info{};
    return NtQueryObject(process, ObjectBasicInformation, &info, sizeof(info), nullptr) < 0 || (info.GrantedAccess & right) == right;
}

std::unique_ptr<PerfSource::Game> WindowsPerfSource::Open(DWORD pid, const std::wstring& exe) {
    if (!pid) return nullptr;
    // The statistics want PROCESS_QUERY_INFORMATION; the limited right is refused.
    const HANDLE process = OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, pid);
    if (!process) {
        Log::Info("numbers: the game's process can't be read (%lu)", GetLastError());
        return nullptr;
    }
    auto game = std::make_unique<WindowsGame>(process);
    // Its id may be another program's by now.
    if (const std::wstring path = ProcessImagePath(process); _wcsicmp(path.c_str(), exe.c_str()) != 0) return nullptr;
    // Not told by reading them: Windows refuses that too until the game has set up its GPU.
    if (!HasRight(process, PROCESS_QUERY_INFORMATION)) {
        Log::Info("numbers: the right to read the game's counters was taken away");
        return nullptr;
    }
    return game;
}

std::optional<uint64_t> WindowsPerfSource::NodeBusy(const GpuNode& node) {
    D3DKMT_QUERYSTATISTICS q{};
    q.Type             = D3DKMT_QUERYSTATISTICS_NODE;
    q.AdapterLuid      = node.adapter;
    q.QueryNode.NodeId = node.node;
    if (D3DKMTQueryStatistics(&q) < 0) return std::nullopt;
    return static_cast<uint64_t>(q.QueryResult.NodeInformation.GlobalInformation.RunningTime.QuadPart);
}

GpuSensors WindowsPerfSource::Sensors(const LUID& adapter) {
    GpuSensors               out;
    D3DKMT_OPENADAPTERFROMLUID open{adapter};
    if (D3DKMTOpenAdapterFromLuid(&open) < 0) return out;
    D3DKMT_ADAPTER_PERFDATA data{};
    D3DKMT_QUERYADAPTERINFO q{};
    q.hAdapter              = open.hAdapter;
    q.Type                  = KMTQAITYPE_ADAPTERPERFDATA;
    q.pPrivateDriverData    = &data;
    q.PrivateDriverDataSize = sizeof(data);
    if (D3DKMTQueryAdapterInfo(&q) >= 0) {  // a driver leaves 0 in what it doesn't report
        if (data.Temperature) out.temp = data.Temperature / 10.0;
        if (data.Power) out.power = data.Power / 10.0;
        if (data.MemoryFrequency) out.memory_clock = static_cast<double>(data.MemoryFrequency) / 1e6;
    }
    D3DKMT_CLOSEADAPTER close{open.hAdapter};
    D3DKMTCloseAdapter(&close);
    return out;
}

}  // namespace

std::unique_ptr<PerfSource> MakeWindowsPerfSource() { return std::make_unique<WindowsPerfSource>(); }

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

PerfFeed::PerfFeed(std::unique_ptr<PerfSource> source, Publish publish, Dropped dropped, DWORD period_ms)
    : source_(std::move(source)), publish_(std::move(publish)), dropped_(std::move(dropped)), period_ms_(period_ms) {}

PerfFeed::~PerfFeed() { Stop(); }

std::shared_ptr<PerfFeed::Game> PerfFeed::OpenGame(uint64_t session, DWORD pid, const std::wstring& exe) {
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
    if (!timer_) timer_ = CreateThreadpoolTimer(&PerfFeed::OnTimer, this, nullptr);
    if (!timer_) {
        Log::Warn("numbers: no thread pool: none are read");
        return;
    }
    if (idle && !ticking_) ArmLocked(0);
}

void PerfFeed::Drop(uint64_t run_id) {
    std::shared_ptr<Game> last;  // closed outside the lock
    std::lock_guard<std::mutex> lock(mutex_);
    if (const auto it = clients_.find(run_id); it != clients_.end()) {
        last = std::move(it->second.game);
        clients_.erase(it);
    }
    if (clients_.empty() && timer_) SetThreadpoolTimer(timer_, nullptr, 0, 0);
}

void PerfFeed::Stop() {
    PTP_TIMER timer = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopped_ = true;
        clients_.clear();
        timer = std::exchange(timer_, nullptr);
    }
    if (!timer) return;
    SetThreadpoolTimer(timer, nullptr, 0, 0);
    WaitForThreadpoolTimerCallbacks(timer, TRUE);
    CloseThreadpoolTimer(timer);
}

size_t PerfFeed::Clients() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return clients_.size();
}

void PerfFeed::ArmLocked(DWORD ms) {
    ULARGE_INTEGER due{};
    due.QuadPart = static_cast<ULONGLONG>(-(static_cast<LONGLONG>(ms) * 10000));
    FILETIME at{due.LowPart, due.HighPart};
    SetThreadpoolTimer(timer_, &at, 0, 0);
}

void CALLBACK PerfFeed::OnTimer(PTP_CALLBACK_INSTANCE, void* context, PTP_TIMER) {
    static_cast<PerfFeed*>(context)->Tick();
}

// The first numbers come this soon after an add-on asks, so a panel that comes back with its game isn't empty for
// a second. Shorter, and one frame more or less would show: +-4 fps at any rate with this.
// A game read for the first time gets its GPU load one read later: the first tells which GPU it is on.
static constexpr DWORD kFirstMs = 250;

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
    if (!clients_.empty() && timer_) ArmLocked(any ? period_ms_ : (std::min)(kFirstMs, period_ms_));
}

}  // namespace ombra
