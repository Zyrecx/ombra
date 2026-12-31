#include "ombra/ring.h"

#include "ombra/die.h"
#include "ombra/files.h"
#include "ombra/log.h"
#include "ombra/util.h"

#include <algorithm>
#include <cstring>

namespace ombra {

RamArena::RamArena(size_t physical_bytes) : size_(physical_bytes) {
    if (physical_bytes == 0) return;
    base_ = Reserve(physical_bytes);
    if (!base_) die("RamArena: could not reserve address space for the ring");
    chunk_committed_.assign((physical_bytes + kCommitChunk - 1) / kCommitChunk, false);
}

RamArena::~RamArena() {
    if (base_) Unreserve(base_, size_);
}

bool RamArena::EnsureCommitted(size_t offset, size_t size) {
    while (size > 0) {
        const size_t chunk = offset / kCommitChunk;
        if (!chunk_committed_[chunk]) {
            if (!CommitPages(base_ + chunk * kCommitChunk, ChunkBytes(chunk))) return false;
            chunk_committed_[chunk] = true;
            committed_ += ChunkBytes(chunk);
        }
        const size_t step = (std::min)(size, chunk * kCommitChunk + ChunkBytes(chunk) - offset);
        size  -= step;
        offset = (offset + step) % size_;
    }
    return true;
}

size_t RamArena::UncommittedBytesIn(size_t offset, size_t size) const {
    size_t missing = 0;
    while (size > 0) {
        const size_t chunk = offset / kCommitChunk;
        if (!chunk_committed_[chunk]) missing += ChunkBytes(chunk);
        const size_t step = (std::min)(size, chunk * kCommitChunk + ChunkBytes(chunk) - offset);
        size  -= step;
        offset = (offset + step) % size_;
    }
    return missing;
}

size_t RamArena::DecommitFree(size_t begin, size_t length, size_t max_chunks) {
    if (size_ == 0 || length == 0) return 0;
    // The first chunk boundary at or after `begin`, as a distance into the range.
    size_t chunk = (begin + kCommitChunk - 1) / kCommitChunk;
    size_t dist  = (std::min)(chunk * kCommitChunk, size_) - begin;
    if (chunk == chunk_committed_.size()) chunk = 0;
    size_t freed = 0, count = 0;
    for (size_t seen = 0; seen < chunk_committed_.size() && count < max_chunks; ++seen) {
        const size_t bytes = ChunkBytes(chunk);
        if (dist + bytes > length) break;
        if (chunk_committed_[chunk]) {
            DecommitPages(base_ + chunk * kCommitChunk, bytes);
            chunk_committed_[chunk] = false;
            committed_ -= bytes;
            freed += bytes;
            ++count;
        }
        dist += bytes;
        chunk = (chunk + 1) % chunk_committed_.size();
    }
    return freed;
}

void RamArena::Decommit() {
    if (base_ && committed_ > 0) DecommitPages(base_, size_);
    chunk_committed_.assign(chunk_committed_.size(), false);
    committed_ = 0;
}

bool RamArena::Write(size_t offset, const uint8_t* data, size_t size) {
    const size_t first_chunk = (std::min)(size, size_ - offset);
    std::memcpy(base_ + offset, data, first_chunk);
    if (first_chunk < size) std::memcpy(base_, data + first_chunk, size - first_chunk);
    return true;
}

bool RamArena::ReadInto(size_t offset, size_t length, std::vector<uint8_t>& out) const {
    out.resize(length);
    const size_t first_chunk = (std::min)(length, size_ - offset);
    std::memcpy(out.data(), base_ + offset, first_chunk);
    if (first_chunk < length)
        std::memcpy(out.data() + first_chunk, base_, length - first_chunk);
    return true;
}

bool CheckRingFile(const std::wstring& file_path, size_t physical_bytes, std::string* error) {
    const auto     existing = LookAtFile(file_path);
    const uint64_t kept     = existing && !existing->folder ? existing->bytes : 0;
    // It probes beside the file, not the file itself: the running ring may hold that one open.
    const FolderCheck check = CheckFolder(file_path, physical_bytes > kept ? physical_bytes - kept : 0);
    if (check.refusal.empty()) return true;
    if (!error) return false;
    if (check.refusal == "no_folder") {
        *error = "couldn't create the buffer's folder";
    } else if (check.refusal == "no_volume") {
        *error = "couldn't read the free space of the buffer's disk";
    } else if (check.refusal == "full") {
        *error = "the buffer needs " + std::to_string(physical_bytes / (1024 * 1024)) + " MB and its disk has " +
                 std::to_string((check.free_bytes + kept) / (1024 * 1024)) + " MB free";
    } else {
        *error = "can't write to the buffer's folder";
    }
    return false;
}

void Ring::Init(size_t capacity_bytes, size_t overshoot_bytes) {
    std::unique_lock<std::mutex> lock(mutex_);
    WaitForReadersLocked(lock);
    arena_.reset();  // release any prior (e.g. file) arena before building the new one
    InitLocked(std::make_unique<RamArena>(capacity_bytes + overshoot_bytes), capacity_bytes);  // physical size; capacity_ is the soft budget
}

bool Ring::Init(size_t capacity_bytes, size_t overshoot_bytes, const std::wstring& file_path) {
    std::unique_lock<std::mutex> lock(mutex_);
    WaitForReadersLocked(lock);
    arena_.reset();  // close/unmap any prior arena (same file_path) before the new one truncates it
    std::string error;
    std::unique_ptr<IRingArena> arena = CreateFileArena(file_path, capacity_bytes + overshoot_bytes, &error);
    const bool on_file = arena != nullptr;
    if (!on_file) {
        Log::Warn("ring: can't use buffer.file_path (%s); keeping the buffer in RAM", error.c_str());
        arena = std::make_unique<RamArena>(capacity_bytes + overshoot_bytes);
    }
    InitLocked(std::move(arena), capacity_bytes);
    storage_lost_ = !on_file;
    return on_file;
}

// A tailing reader would otherwise hold Init until its clip's end: it sees kClosing at its next
// Follow and finishes with what it has.
void Ring::WaitForReadersLocked(std::unique_lock<std::mutex>& lock) {
    ++closing_;
    pin_released_.wait(lock, [this] { return readers_.empty(); });
    --closing_;
}

void Ring::InitWithArena(std::unique_ptr<IRingArena> arena, size_t capacity_bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    arena_.reset();
    InitLocked(std::move(arena), capacity_bytes);
}

void Ring::InitLocked(std::unique_ptr<IRingArena> arena, size_t capacity_bytes) {
    overshoot_           = arena->Size() - capacity_bytes;
    arena_               = std::move(arena);
    capacity_            = capacity_bytes;
    capped_              = false;
    dropping_gop_        = false;
    released_            = false;
    storage_lost_        = false;
    read_failed_         = false;
    last_append_qpc_     = 0;
    live_bytes_          = 0;
    write_pos_           = 0;
    descriptors_.clear();
    barriers_.clear();
    truncate_qpc_ = (std::numeric_limits<int64_t>::min)();
    for (Reader& r : readers_) r.broken = true;  // InitWithArena doesn't wait: its offsets are gone
}

void Ring::ReleaseLocked() {
    descriptors_.clear();
    // Every barrier cut something now gone. The params that matter next arrive with the barrier
    // the supervisor drops when it re-arms (its disarm latched one).
    barriers_.clear();
    truncate_qpc_ = (std::numeric_limits<int64_t>::min)();
    live_bytes_   = 0;
    write_pos_    = 0;
    dropping_gop_ = false;
    arena_->Decommit();
    capped_    = false;
    released_  = true;
}

bool Ring::ReleaseIfIdle(int64_t now_qpc) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (released_ || !readers_.empty() || max_age_qpc_ <= 0 || !arena_) return false;
    if (now_qpc - last_append_qpc_ < max_age_qpc_) return false;
    ReleaseLocked();
    return true;
}

bool Ring::Release() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!readers_.empty() || !arena_) return false;
    if (!released_) ReleaseLocked();
    return true;
}

bool Ring::Released() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return released_;
}

std::optional<Ring::Span> Ring::HeldSpan() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (descriptors_.empty()) return std::nullopt;
    return Span{descriptors_.front().qpc, descriptors_.back().qpc};
}

size_t Ring::CommittedBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return arena_ ? arena_->CommittedBytes() : 0;
}

bool Ring::CommitCapped() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return capped_;
}

bool Ring::TakeStorageLost() {
    std::unique_ptr<IRingArena> lost;
    bool was_lost;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        lost = std::move(lost_arena_);
        was_lost = storage_lost_;
        storage_lost_ = false;
    }
    return was_lost;
}

// The bytes are gone with the drive, so everything that describes them goes too. Same size, so
// nothing the pipeline computed from the ring changes; the newest params stay for the next save,
// as EvictLocked would have promoted them. A held pin breaks: its offsets mean nothing in the new
// arena, and reading them would write a corrupt clip rather than fail. Runs on the pacer's path, but
// only once: a reserve, no commit, no log.
void Ring::MoveToRamLocked() {
    for (auto it = barriers_.rbegin(); it != barriers_.rend(); ++it) {
        if (it->params) { base_segment_params_ = it->params; break; }
    }
    barriers_.clear();
    truncate_qpc_ = (std::numeric_limits<int64_t>::min)();
    descriptors_.clear();
    live_bytes_ = 0;
    write_pos_  = 0;
    capped_     = false;
    read_failed_ = false;
    for (Reader& r : readers_) r.broken = true;
    const size_t physical = arena_->Size();
    lost_arena_ = std::move(arena_);
    arena_ = std::make_unique<RamArena>(physical);
    storage_lost_ = true;
}

Ring::Reader* Ring::FindReaderLocked(uint64_t id) {
    for (Reader& r : readers_)
        if (r.id == id) return &r;
    return nullptr;
}

int64_t Ring::ProtectedFromLocked() const {
    int64_t from = (std::numeric_limits<int64_t>::max)();
    for (const Reader& r : readers_)
        if (!r.broken) from = (std::min)(from, r.start_qpc);
    return from;
}

// The one holding eviction back goes first: a reader behind it is closer to live and still fits.
// Ties break together, as one reader would have.
void Ring::BreakOldestReaderLocked() {
    const int64_t oldest = ProtectedFromLocked();
    for (Reader& r : readers_)
        if (!r.broken && r.start_qpc == oldest) r.broken = true;
}

// Frees one whole GOP from the front — the leading keyframe and everything up to, not including,
// the next keyframe — unless a live pin still needs it. Never evicts a partial GOP: if a pin's
// boundary falls mid-GOP, stops there and leaves the rest for a later call once the pin lifts.
// Append() calls this in a loop until enough room is freed or eviction stalls.
void Ring::EvictLocked() {
    if (descriptors_.empty()) return;
    const int64_t protected_from = ProtectedFromLocked();
    if (descriptors_.front().qpc >= protected_from) return;  // would strand pinned data

    do {
        const auto& d = descriptors_.front();
        live_bytes_ -= d.length;
        descriptors_.pop_front();
    } while (!descriptors_.empty() && !descriptors_.front().is_keyframe &&
             descriptors_.front().qpc < protected_from);

    // A barrier with no surviving descriptor before it can no longer clamp anything a future Pin()
    // would otherwise reach — see Barrier()'s comment. If the ring emptied out entirely, every
    // barrier is dead the same way.
    const int64_t oldest_surviving_qpc =
        descriptors_.empty() ? (std::numeric_limits<int64_t>::max)() : descriptors_.front().qpc;
    // A barrier a reader hasn't reached yet stays, even with everything before it gone: a tailing
    // pin caught up to the cut must still see it (RingPin::Follow), or it would run on into the
    // next segment with this one's parameters.
    while (!barriers_.empty() && barriers_.front().qpc < oldest_surviving_qpc &&
           barriers_.front().qpc < protected_from) {
        // Everything before this barrier is gone, so every surviving descriptor now belongs to the
        // segment it started — promote its params before dropping it, or a save after a long
        // enough wrap would mux the *previous* segment's SPS/PPS.
        if (barriers_.front().params) base_segment_params_ = barriers_.front().params;
        barriers_.pop_front();
    }
}

// Drops front GOPs that no save can reach: a GOP whose *next* keyframe is at or before the cutoff
// lies entirely before it, and Pin() starts at a keyframe >= its floor. Runs once per keyframe, so
// the scan to the next keyframe (one GOP) is amortized over the GOP's ticks.
void Ring::EvictAgedLocked(int64_t newest_qpc) {
    const int64_t cutoff = newest_qpc - max_age_qpc_;
    while (!descriptors_.empty() && descriptors_.front().qpc < cutoff) {
        size_t next_kf = 1;
        while (next_kf < descriptors_.size() && !descriptors_[next_kf].is_keyframe) ++next_kf;
        if (next_kf == descriptors_.size() || descriptors_[next_kf].qpc > cutoff) return;
        const size_t before = descriptors_.size();
        EvictLocked();
        if (descriptors_.size() == before) return;  // a pin holds it
    }
}

void Ring::SetMaxAge(int64_t qpc_ticks) {
    std::lock_guard<std::mutex> lock(mutex_);
    max_age_qpc_ = (std::max)(int64_t{0}, qpc_ticks);
}

int64_t Ring::MaxAge() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return max_age_qpc_;
}

void Ring::Barrier(int64_t qpc, std::shared_ptr<const SegmentParams> params, BarrierKind kind) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto at = std::upper_bound(barriers_.begin(), barriers_.end(), qpc,
                                     [](int64_t q, const BarrierRec& b) { return q < b.qpc; });
    barriers_.insert(at, BarrierRec{qpc, std::move(params), kind});
}

void Ring::Truncate(int64_t qpc) {
    std::lock_guard<std::mutex> lock(mutex_);
    truncate_qpc_ = (std::max)(truncate_qpc_, qpc);
}

int64_t Ring::TruncateQpc() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return truncate_qpc_;
}

void Ring::SetBaseSegmentParams(std::shared_ptr<const SegmentParams> params) {
    std::lock_guard<std::mutex> lock(mutex_);
    base_segment_params_ = std::move(params);
}

size_t Ring::BarrierCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return barriers_.size();
}

void Ring::Append(const uint8_t* data, size_t size, int64_t qpc, uint64_t index, bool is_keyframe,
                  bool repeated) {
    std::lock_guard<std::mutex> lock(mutex_);
    released_        = false;
    last_append_qpc_ = qpc;
    if (read_failed_) {
        MoveToRamLocked();
        dropping_gop_ = true;  // this AU's GOP started in the lost arena
    }
    if (is_keyframe) dropping_gop_ = false;
    if (dropping_gop_) return;
    if (size > arena_->Size()) die("Ring::Append: access unit larger than the ring's entire physical arena");

    // Evict toward the soft budget first; a pin can block this short of the target.
    while (live_bytes_ + size > capacity_) {
        const size_t before = descriptors_.size();
        EvictLocked();
        if (descriptors_.size() == before) break;  // pin (or an empty ring) blocked further eviction
    }
    // Past the soft budget and still not enough room (pin blocked eviction): overshoot into the
    // physical headroom rather than drop a frame. A physical-capacity overflow (a reader fell
    // further behind than the headroom allows) breaks the oldest pin, one at a time until the AU
    // fits: those saves fail, newer readers and the engine keep going.
    while (arena_->Size() - live_bytes_ < size && !descriptors_.empty()) {
        const size_t before = descriptors_.size();
        EvictLocked();
        if (descriptors_.size() == before) BreakOldestReaderLocked();
    }

    if (!arena_->EnsureCommitted(write_pos_, size) && !ReclaimCommitLocked(size)) {
        dropping_gop_ = true;  // nothing to reuse (empty or pinned): drop this GOP, retry at the next keyframe
        return;
    }

    if (!arena_->Write(write_pos_, data, size)) {
        MoveToRamLocked();
        // Only a keyframe can start the new arena; anything else references footage just lost.
        if (!is_keyframe || !arena_->EnsureCommitted(0, size) || !arena_->Write(0, data, size)) {
            dropping_gop_ = true;
            return;
        }
    }

    if (repeated) ++repeated_total_;
    AuDescriptor desc{qpc, index, write_pos_, size, is_keyframe, repeated, repeated_total_};
    write_pos_ = (write_pos_ + size) % arena_->Size();
    live_bytes_ += size;
    descriptors_.push_back(desc);
    if (is_keyframe && max_age_qpc_ > 0) EvictAgedLocked(qpc);
}

FrameHealth Ring::GetFrameHealth(int64_t min_qpc) const {
    std::lock_guard<std::mutex> lock(mutex_);
    FrameHealth h;
    // Tick indices restart with each pipeline generation, and every generation starts at a barrier:
    // within the newest barrier's segment they are one rising count.
    if (!barriers_.empty()) min_qpc = (std::max)(min_qpc, barriers_.back().qpc);
    const auto first = std::lower_bound(descriptors_.begin(), descriptors_.end(), min_qpc,
                                        [](const AuDescriptor& d, int64_t q) { return d.qpc < q; });
    if (first == descriptors_.end()) return h;
    const AuDescriptor& a = *first;
    const AuDescriptor& b = descriptors_.back();
    h.frames    = static_cast<uint64_t>(descriptors_.end() - first);
    h.repeated  = static_cast<uint32_t>(b.repeated_total - a.repeated_total) + (a.repeated ? 1u : 0u);
    const uint64_t ticks = b.index >= a.index ? b.index - a.index + 1 : h.frames;
    h.dropped   = ticks > h.frames ? ticks - h.frames : 0;
    h.first_qpc = a.qpc;
    h.last_qpc  = b.qpc;
    return h;
}

// The system refused a commit: evict the oldest GOPs until a whole chunk outside the write is
// free, hand it back and commit again. Commit stays what the ring already had, and the GOPs it
// evicted are footage the write would have overtaken first anyway.
bool Ring::ReclaimCommitLocked(size_t size) {
    capped_ = true;
    for (;;) {
        const size_t free_bytes = arena_->Size() - live_bytes_;
        if (free_bytes > size &&
            arena_->DecommitFree((write_pos_ + size) % arena_->Size(), free_bytes - size, SIZE_MAX) > 0)
            return arena_->EnsureCommitted(write_pos_, size);
        const size_t before = descriptors_.size();
        EvictLocked();
        if (descriptors_.size() == before) return false;  // empty, or a pin holds the rest
    }
}

size_t Ring::TrimCommitted() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!arena_ || released_) return 0;
    // Free space runs from write_pos_ to the oldest live byte; keep the next chunk the write needs.
    const size_t free_bytes = arena_->Size() - live_bytes_;
    if (free_bytes <= RamArena::kCommitChunk) return 0;
    return arena_->DecommitFree((write_pos_ + RamArena::kCommitChunk) % arena_->Size(),
                                free_bytes - RamArena::kCommitChunk, 1);
}

RingPin Ring::Pin(int64_t min_qpc, int64_t max_qpc, TruncateFloor truncate) {
    std::lock_guard<std::mutex> lock(mutex_);
    return PinSegmentLocked(barriers_.size(), min_qpc, max_qpc, /*covering=*/false, truncate);
}

RingPin Ring::PinCovering(int64_t min_qpc, int64_t max_qpc, TruncateFloor truncate) {
    std::lock_guard<std::mutex> lock(mutex_);
    return PinSegmentLocked(barriers_.size(), min_qpc, max_qpc, /*covering=*/true, truncate);
}

std::vector<RingPin> Ring::PinSegments(int64_t min_qpc, int64_t max_qpc, bool covering, TruncateFloor truncate) {
    // Before the lock: should the vector throw, its pins let go through Unpin, which takes the mutex.
    std::vector<RingPin> pins;
    std::lock_guard<std::mutex> lock(mutex_);
    size_t segment = barriers_.size();
    while (segment > 0 && barriers_[segment - 1].kind == BarrierKind::kInterruption) --segment;
    pins.reserve(barriers_.size() - segment + 1);
    for (; segment <= barriers_.size(); ++segment) {
        // A window that opens after this segment's last frame, in the gap before the next one or while
        // recording is down: covering would bring in a GOP from outside it.
        const int64_t from  = segment == 0 ? min_qpc : (std::max)(min_qpc, barriers_[segment - 1].qpc);
        const int64_t to    = segment == barriers_.size() ? max_qpc : (std::min)(max_qpc, barriers_[segment].qpc);
        const auto    first = std::lower_bound(descriptors_.begin(), descriptors_.end(), from,
                                               [](const AuDescriptor& d, int64_t q) { return d.qpc < q; });
        if (first == descriptors_.end() || first->qpc >= to) continue;
        RingPin pin = PinSegmentLocked(segment, min_qpc, max_qpc, covering, truncate);
        if (!pin.empty()) pins.push_back(std::move(pin));
    }
    return pins;
}

// Segment 0 is the footage before the first barrier; segment n starts at barriers_[n - 1].
RingPin Ring::PinSegmentLocked(size_t segment, int64_t min_qpc, int64_t max_qpc, bool covering,
                               TruncateFloor truncate) {
    RingPin pin;

    // The window never reaches out of its segment (nor before the truncate cut, when asked): clamp
    // the requested floor up to the segment's start before searching. If nothing survives at or
    // after it, the loop below finds no keyframe and the pin is empty, same as any other
    // out-of-range request; that's correct, not a bug to special-case.
    const int64_t segment_start =
        segment == 0 ? (std::numeric_limits<int64_t>::min)() : barriers_[segment - 1].qpc;
    int64_t floor_qpc = segment_start;
    if (truncate == TruncateFloor::kRespect) floor_qpc = (std::max)(floor_qpc, truncate_qpc_);
    min_qpc = (std::max)(min_qpc, floor_qpc);
    if (segment < barriers_.size()) max_qpc = (std::min)(max_qpc, barriers_[segment].qpc);

    // Walking back past a null only matters for callers that drop bare barriers with no params at
    // all (the synthetic ring tests).
    pin.params_ = base_segment_params_;
    for (size_t i = segment; i > 0; --i) {
        if (barriers_[i - 1].params) { pin.params_ = barriers_[i - 1].params; break; }
    }

    // T_start = oldest keyframe with qpc >= min_qpc; covering: the newest keyframe at or before it,
    // if one lies inside the segment.
    auto start = descriptors_.end();
    auto covering_start = descriptors_.end();
    for (auto it = descriptors_.begin(); it != descriptors_.end(); ++it) {
        if (!it->is_keyframe) continue;
        if (it->qpc >= min_qpc) { start = it; break; }
        if (it->qpc >= floor_qpc) covering_start = it;
    }
    if (covering && covering_start != descriptors_.end() && (start == descriptors_.end() || start->qpc > min_qpc))
        start = covering_start;
    if (start == descriptors_.end()) return pin;  // nothing in range — buffer shorter than requested

    auto end = start;
    while (end != descriptors_.end() && end->qpc < max_qpc) ++end;
    if (end == start) return pin;  // max_qpc at or before the first keyframe: nothing to hold

    pin.segment_floor_ = segment_start;
    pin.aus_.assign(start, end);
    pin.tail_qpc_ = pin.aus_.back().qpc;
    readers_.push_back(Reader{next_reader_id_, start->qpc, false});
    // Last: were anything above to throw, letting go of the pin would take the mutex held here.
    pin.id_   = next_reader_id_++;
    pin.ring_ = this;
    return pin;
}

void Ring::Unpin(uint64_t id) {
    bool last = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = readers_.begin(); it != readers_.end(); ++it) {
            if (it->id == id) { readers_.erase(it); break; }
        }
        last = readers_.empty();
    }
    if (last) pin_released_.notify_all();
}

void Ring::ReleasePinnedThrough(uint64_t id, int64_t qpc) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (Reader* r = FindReaderLocked(id)) r->start_qpc = (std::max)(r->start_qpc, qpc + 1);
}

bool Ring::ReadPinned(uint64_t id, const AuDescriptor& d, std::vector<uint8_t>& out) {
    std::lock_guard<std::mutex> lock(mutex_);
    const Reader* r = FindReaderLocked(id);
    if (!r || r->broken || d.qpc < r->start_qpc) return false;  // released: may be overwritten
    if (!arena_->ReadInto(d.offset, d.length, out)) {
        read_failed_ = true;
        return false;
    }
    return true;
}

TailState Ring::FollowPinned(RingPin& pin, int64_t until, std::vector<AuDescriptor>& fresh) {
    fresh.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    const Reader* r = FindReaderLocked(pin.id_);
    if (!r || r->broken) return TailState::kBroken;

    // The first barrier after the pin's segment began; descriptors and barriers are in qpc order,
    // and a barrier is dropped after its segment's last AU and before the next one's first.
    const auto cut = std::upper_bound(barriers_.begin(), barriers_.end(), pin.segment_floor_,
                                      [](int64_t q, const BarrierRec& b) { return q < b.qpc; });
    const int64_t limit = cut == barriers_.end() ? until : (std::min)(until, cut->qpc);
    auto it = std::upper_bound(descriptors_.begin(), descriptors_.end(), pin.tail_qpc_,
                               [](int64_t q, const AuDescriptor& d) { return q < d.qpc; });
    for (; it != descriptors_.end() && it->qpc < limit; ++it) fresh.push_back(*it);
    if (!fresh.empty()) pin.tail_qpc_ = fresh.back().qpc;

    if (cut != barriers_.end() && cut->qpc < until) return TailState::kSegmentEnded;
    if (!descriptors_.empty() && descriptors_.back().qpc >= until) return TailState::kReached;
    if (closing_ > 0) return TailState::kClosing;
    return TailState::kOpen;
}

bool Ring::IsPinned() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return !readers_.empty();
}

bool Ring::Closing() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return closing_ > 0;
}

size_t Ring::Capacity() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return capacity_;
}

RingPin::RingPin(RingPin&& other) noexcept { *this = std::move(other); }

RingPin& RingPin::operator=(RingPin&& other) noexcept {
    if (this != &other) {
        Unpin();
        ring_   = other.ring_;
        id_     = other.id_;
        aus_    = std::move(other.aus_);
        params_ = std::move(other.params_);
        segment_floor_ = other.segment_floor_;
        tail_qpc_      = other.tail_qpc_;
        other.ring_ = nullptr;
        other.id_   = 0;
        other.aus_.clear();
    }
    return *this;
}

bool RingPin::ReadInto(const AuDescriptor& d, std::vector<uint8_t>& out) const {
    return ring_ && ring_->ReadPinned(id_, d, out);
}

void RingPin::ReleaseThrough(const AuDescriptor& d) {
    if (ring_) ring_->ReleasePinnedThrough(id_, d.qpc);
}

TailState RingPin::Follow(int64_t until, std::vector<AuDescriptor>& fresh) {
    if (!ring_) {
        fresh.clear();
        return TailState::kBroken;
    }
    return ring_->FollowPinned(*this, until, fresh);
}

void RingPin::Unpin() {
    if (!ring_) return;
    ring_->Unpin(id_);
    ring_ = nullptr;
}

}  // namespace ombra
