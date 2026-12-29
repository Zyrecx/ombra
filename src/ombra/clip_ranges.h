// The parts of a clip an edit keeps, in source order, and the two clocks they give: the source's
// (what the timeline shows) and the output's (what a save plays, with the parts joined). One place
// for the preview, the length shown and every writer, so they can't disagree.
#pragma once

#include <vector>

namespace ombra {

struct ClipRange {
    double start_s = 0.0;
    double end_s   = 0.0;
    bool operator==(const ClipRange&) const = default;
};

// `ranges` sorted and cut to [0, clip_end_s), overlapping or touching ones merged (parts split but
// both kept play straight through), any shorter than `min_s` dropped.
std::vector<ClipRange> CleanRanges(std::vector<ClipRange> ranges, double clip_end_s, double min_s);

double RangesLength(const std::vector<ClipRange>& ranges);

// Both take CleanRanges' output. A source time in a removed part gives the join it sits at.
double SourceToOutput(const std::vector<ClipRange>& ranges, double source_s);
// An output time on a join gives the later part's start; one past the end, the last part's end.
double OutputToSource(const std::vector<ClipRange>& ranges, double output_s);

}  // namespace ombra
