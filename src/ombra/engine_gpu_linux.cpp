// TODO: no GPU is looked for yet, so nothing records.
#include "ombra/engine_gpu.h"

namespace ombra {

std::optional<int> RunEncoderProbeMode(int, wchar_t**) { return std::nullopt; }
std::optional<int> RunGpuToolMode(int, wchar_t**, const Config&, const std::string&) { return std::nullopt; }
EngineGpuStart     StartEngineGpus(const Config&, const std::string&, bool) { return {}; }

}  // namespace ombra
