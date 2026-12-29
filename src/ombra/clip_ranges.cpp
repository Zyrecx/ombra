#include "ombra/clip_ranges.h"

#include <algorithm>

namespace ombra {

std::vector<ClipRange> CleanRanges(std::vector<ClipRange> ranges, double clip_end_s, double min_s) {
    std::sort(ranges.begin(), ranges.end(),
              [](const ClipRange& a, const ClipRange& b) { return a.start_s < b.start_s; });
    std::vector<ClipRange> out;
    for (ClipRange r : ranges) {
        r.start_s = (std::max)(r.start_s, 0.0);
        r.end_s   = (std::min)(r.end_s, clip_end_s);
        if (!(r.end_s > r.start_s)) continue;
        // Split points are the same double on both sides; a millisecond covers one written as text.
        if (!out.empty() && r.start_s <= out.back().end_s + 0.001) out.back().end_s = (std::max)(out.back().end_s, r.end_s);
        else out.push_back(r);
    }
    std::erase_if(out, [&](const ClipRange& r) { return r.end_s - r.start_s < min_s; });
    return out;
}

double RangesLength(const std::vector<ClipRange>& ranges) {
    double total = 0.0;
    for (const ClipRange& r : ranges) total += r.end_s - r.start_s;
    return total;
}

double SourceToOutput(const std::vector<ClipRange>& ranges, double source_s) {
    double before = 0.0;
    for (const ClipRange& r : ranges) {
        if (source_s < r.start_s) break;
        if (source_s < r.end_s) return before + (source_s - r.start_s);
        before += r.end_s - r.start_s;
    }
    return before;
}

double OutputToSource(const std::vector<ClipRange>& ranges, double output_s) {
    if (ranges.empty()) return 0.0;
    double left = (std::max)(output_s, 0.0);
    for (const ClipRange& r : ranges) {
        const double length = r.end_s - r.start_s;
        if (left < length) return r.start_s + left;
        left -= length;
    }
    return ranges.back().end_s;
}

}  // namespace ombra
