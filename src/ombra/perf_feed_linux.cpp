#include "ombra/perf_feed.h"

#include "ombra/util.h"

namespace ombra {

namespace {

// TODO: read the game's and its GPU's numbers. Until then every game is one that can't be read, and only
// the lost frames are known.
class LinuxPerfSource final : public PerfSource {
public:
    std::unique_ptr<Game> Open(uint32_t, const std::wstring&) override { return nullptr; }
    std::optional<uint64_t> NodeBusy(const GpuNode&) override { return std::nullopt; }
    GpuSensors Sensors(const AdapterId&) override { return {}; }
    int64_t Now() override {
        return static_cast<int64_t>(static_cast<double>(QpcNow()) * 1e7 / static_cast<double>(QpcFrequency()));
    }
};

}  // namespace

std::unique_ptr<PerfSource> MakePerfSource() { return std::make_unique<LinuxPerfSource>(); }

}  // namespace ombra
