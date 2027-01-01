// TODO: no per-process GPU load is read on Linux yet, so no thread runs and no program has any.
#include "ombra/gpuwatch.h"

namespace ombra {

GpuLoadWatcher::GpuLoadWatcher() = default;
GpuLoadWatcher::~GpuLoadWatcher() = default;

double GpuLoadWatcher::Utilization3D(uint32_t) const { return 0.0; }
bool   GpuLoadWatcher::RenderAdapter(uint32_t, AdapterId*) const { return false; }

}  // namespace ombra
