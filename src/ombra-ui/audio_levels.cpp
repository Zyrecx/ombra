#include "ombra-ui/audio_levels.h"

#include <cmath>
#include <utility>

namespace ombra_ui {

namespace {

LevelReaderFactory& Factory() {
    static LevelReaderFactory f;
    return f;
}

}  // namespace

void SetLevelReaderFactory(LevelReaderFactory factory) { Factory() = std::move(factory); }

std::unique_ptr<LevelReader> MakeLevelReader() {
    return Factory() ? Factory()() : nullptr;
}

float PeakToDb(float linear) {
    return linear > 0.0f ? 20.0f * std::log10(linear) : -INFINITY;
}

}  // namespace ombra_ui
