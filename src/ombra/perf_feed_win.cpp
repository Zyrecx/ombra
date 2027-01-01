#include "ombra/perf_feed.h"

#include "ombra/log.h"
#include "ombra/util.h"

#include <windows.h>
#include <winternl.h>
#include <d3dkmthk.h>

#include <algorithm>
#include <cwchar>
#include <utility>

namespace ombra {

namespace {

constexpr uint32_t kMaxNodes = 64;

class WindowsPerfSource final : public PerfSource {
public:
    std::unique_ptr<Game> Open(uint32_t pid, const std::wstring& exe) override;
    std::optional<uint64_t> NodeBusy(const GpuNode& node) override;
    GpuSensors Sensors(const LUID& adapter) override;
    int64_t Now() override {
        return static_cast<int64_t>(static_cast<double>(QpcNow()) * 1e7 / static_cast<double>(QpcFrequency()));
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

std::unique_ptr<PerfSource::Game> WindowsPerfSource::Open(uint32_t pid, const std::wstring& exe) {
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

std::unique_ptr<PerfSource> MakePerfSource() { return std::make_unique<WindowsPerfSource>(); }

}  // namespace ombra
