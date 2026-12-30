// Adapted from OBS Studio's plugins/obs-outputs/mp4-mux.c (tag 30.2.3), Copyright (C) 2024 Dennis
// Sädtler <dennis@obsproject.com>, GPL-2.0-or-later. The box-writing algorithm (ftyp/moov/mvhd/trak/mdia/
// minf/stbl/stsd/avc1/avcC/stts/stsc/stsz/stco/stss) is ported near-verbatim; the byte-writer
// helpers (write_box/write_box_size/write_fullbox and the s_wbNN big-endian primitives) mirror
// OBS's serializer.h/array-serializer.c, whose original author is Lain Bailey <lain@obsproject.com>
// under a permissive ISC-style notice.
//
// Saves are written in one pass (the footage is already encoded in the Ring), straight to the
// plain layout. Clips and recordings use Mp4FragmentedWriter, a port of OBS's hybrid MP4: the
// fragmented moof/mfhd/traf/tfhd/tfdt/trun writer (mp4_flush_fragment), mvex/trex, and the
// finalize that appends the full moov and turns the placeholder after ftyp into an mdat header
// (mp4_mux_finalise). Fragment sizing and the per-chunk sample tables are Ombra's. The chapter track
// (text trak, gmhd, tref/chap, and the TEXT_STUB_HEADER / CHAPTER_PKT_FOOTER bytes from
// mp4-mux-internal.h) is ported too. Not ported: OBS's mdta metadata boxes. Audio tracks, the audio
// edit list, Nero `chpl` and the freeform metadata tag are Ombra's own.
#include "ombra/mux.h"
#include "ombra/brand.h"

#include "ombra/av1.h"
#include "ombra/clip_file.h"
#include "ombra/files.h"
#include "ombra/hevc.h"
#include "ombra/die.h"
#include "ombra/log.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>

namespace ombra {

namespace {

// Mirrors OBS's array_output_write (array-serializer.c): writing at a position inside the
// existing buffer overwrites in place (extending if the write runs past the end); writing at or
// past the end appends. That's what lets write_box_size() go back and patch a box's size field
// after its contents are known, without needing a real seekable file handle.
class ByteWriter {
public:
    size_t Pos() const { return pos_; }
    void   Seek(size_t p) { pos_ = p; }

    void WriteBytes(const void* data, size_t n) {
        if (pos_ < buf_.size()) {
            const size_t new_size = pos_ + n;
            if (new_size > buf_.size()) buf_.resize(new_size);
            std::memcpy(buf_.data() + pos_, data, n);
        } else {
            buf_.insert(buf_.end(), static_cast<const uint8_t*>(data),
                        static_cast<const uint8_t*>(data) + n);
        }
        pos_ += n;
    }

    void W8(uint8_t v) { WriteBytes(&v, 1); }
    void WB16(uint16_t v) { uint8_t b[2] = {uint8_t(v >> 8), uint8_t(v)}; WriteBytes(b, 2); }
    void WB24(uint32_t v) { uint8_t b[3] = {uint8_t(v >> 16), uint8_t(v >> 8), uint8_t(v)}; WriteBytes(b, 3); }
    void WB32(uint32_t v) {
        uint8_t b[4] = {uint8_t(v >> 24), uint8_t(v >> 16), uint8_t(v >> 8), uint8_t(v)};
        WriteBytes(b, 4);
    }
    void WB64(uint64_t v) { WB32(uint32_t(v >> 32)); WB32(uint32_t(v)); }

    const std::vector<uint8_t>& Data() const { return buf_; }

private:
    std::vector<uint8_t> buf_;
    size_t                pos_ = 0;
};

// 4.2 Box header with size and char[4] name. Assumes size <= UINT32_MAX (largesize's 64-bit form
// isn't needed at clip lengths).
void WriteBox(ByteWriter& w, uint32_t size, const char name[4]) {
    w.WB32(size);
    w.WriteBytes(name, 4);
}

// Patches the box's 4-byte size field at `start` with (current pos - start); returns that size.
size_t WriteBoxSize(ByteWriter& w, size_t start) {
    const size_t end  = w.Pos();
    const size_t size = end - start;
    w.Seek(start);
    w.WB32(static_cast<uint32_t>(size));
    w.Seek(end);
    return size;
}

// 4.2 FullBox extended header: u8 version, u24 flags.
void WriteFullBox(ByteWriter& w, uint32_t size, const char name[4], uint8_t version, uint32_t flags) {
    WriteBox(w, size, name);
    w.W8(version);
    w.WB24(flags);
}

// ISO/IEC 14496-12 §8.2.2.1 unity transformation matrix.
constexpr int32_t kUnityMatrix[9] = {
    0x00010000, 0, 0,
    0, 0x00010000, 0,
    0, 0, 0x40000000,
};

// One Annex-B NAL's span within the source buffer (start code excluded, NAL header byte included).
struct NalSpan {
    size_t offset;
    size_t length;
};

// Scans Annex-B (3- or 4-byte start codes) for NAL boundaries. Safe against both lengths mixed in
// the same buffer — Encoder::SequenceParams() and NVENC's per-frame output both use 4-byte codes,
// but this doesn't assume that.
// First start code at or after `from`: returns where it begins and sets `len` (3, or 4 for
// 00 00 00 01), or returns `size` if there is none. memchr finds the 0x01 byte: a byte-at-a-time
// scan was most of the mux's CPU time on a 200 MB save.
size_t FindStartCode(const uint8_t* d, size_t size, size_t from, size_t& len) {
    size_t q = from + 2;
    while (q < size) {
        const void* hit = std::memchr(d + q, 1, size - q);
        if (!hit) break;
        q = static_cast<size_t>(static_cast<const uint8_t*>(hit) - d);
        if (d[q - 1] == 0 && d[q - 2] == 0) {
            if (q >= from + 3 && d[q - 3] == 0) {
                len = 4;
                return q - 3;
            }
            len = 3;
            return q - 2;
        }
        ++q;
    }
    len = 0;
    return size;
}

std::vector<NalSpan> SplitAnnexB(const uint8_t* data, size_t size) {
    std::vector<NalSpan> nals;
    size_t len = 0;
    size_t sc  = FindStartCode(data, size, 0, len);
    if (sc == size) return nals;
    size_t nal_start = sc + len;
    for (;;) {
        sc = FindStartCode(data, size, nal_start, len);
        if (sc == size) break;
        nals.push_back({nal_start, sc - nal_start});
        nal_start = sc + len;
    }
    if (nal_start < size) nals.push_back({nal_start, size - nal_start});
    return nals;
}

uint8_t NalType(const uint8_t* data, const NalSpan& n) { return data[n.offset] & 0x1F; }

// ISO/IEC 14496-12 §8.4.2: mdhd's language field packs a 3-letter ISO-639-2 code as 3x5 bits
// (bit 15 reserved as 0), each letter offset from 0x60. "und" -> 21956, which is the literal this
// file used to hardcode before per-track language became a thing. Falls back to "und" for
// anything that isn't exactly 3 lowercase ASCII letters.
uint16_t PackIso639Lang(const std::string& code) {
    auto valid = code.size() == 3 && code[0] >= 'a' && code[0] <= 'z' && code[1] >= 'a' &&
                 code[1] <= 'z' && code[2] >= 'a' && code[2] <= 'z';
    const std::string& c = valid ? code : std::string("und");
    return static_cast<uint16_t>(((c[0] - 0x60) << 10) | ((c[1] - 0x60) << 5) | (c[2] - 0x60));
}

}  // namespace

// ISO/IEC 14496-15 §5.2.4.1 AVCDecoderConfigurationRecord: one SPS + one PPS, 4-byte NAL lengths
// (matches the length prefixes ConvertAnnexBSample below writes into every sample). Exported in
// mux.h for mux_tests.cpp.
std::vector<uint8_t> BuildAvcC(const std::vector<uint8_t>& sps_pps_annexb) {
    auto nals = SplitAnnexB(sps_pps_annexb.data(), sps_pps_annexb.size());
    const NalSpan* sps = nullptr;
    const NalSpan* pps = nullptr;
    for (const auto& n : nals) {
        const uint8_t t = NalType(sps_pps_annexb.data(), n);
        if (t == 7 && !sps) sps = &n;
        else if (t == 8 && !pps) pps = &n;
    }
    // An empty result fails the save (MuxWriteMp4), never the process: a trim reads this from a
    // file on disk, and a die() here would also take down a resident engine mid-save.
    if (!sps || !pps) {
        Log::Error("mux: codec header did not contain both an SPS and a PPS NAL");
        return {};
    }
    // profile_idc/constraint_flags/level_idc live at sps_data[1..3]; a malformed or truncated SPS
    // NAL (e.g. consecutive Annex-B start codes producing a zero-length span) would read past its
    // own declared length here.
    if (sps->length < 4) {
        Log::Error("mux: SPS NAL is too short to contain a profile/level");
        return {};
    }

    const uint8_t* sps_data = sps_pps_annexb.data() + sps->offset;

    std::vector<uint8_t> out;
    out.push_back(1);                // configurationVersion
    out.push_back(sps_data[1]);      // AVCProfileIndication
    out.push_back(sps_data[2]);      // profile_compatibility
    out.push_back(sps_data[3]);      // AVCLevelIndication
    out.push_back(0xFF);             // reserved(6)=111111, lengthSizeMinusOne(2)=3 (4-byte lengths)
    out.push_back(0xE1);             // reserved(3)=111, numOfSequenceParameterSets(5)=1
    out.push_back(uint8_t(sps->length >> 8));
    out.push_back(uint8_t(sps->length));
    out.insert(out.end(), sps_pps_annexb.begin() + sps->offset, sps_pps_annexb.begin() + sps->offset + sps->length);
    out.push_back(1);                // numOfPictureParameterSets
    out.push_back(uint8_t(pps->length >> 8));
    out.push_back(uint8_t(pps->length));
    out.insert(out.end(), sps_pps_annexb.begin() + pps->offset, sps_pps_annexb.begin() + pps->offset + pps->length);
    return out;
}

// ISO/IEC 14496-15 §8.3.3.1 HEVCDecoderConfigurationRecord: every VPS, SPS and PPS of the header,
// in that order, array_completeness 1 (hvc1: samples carry none, WriteVideoSample drops them), and
// the general profile/tier/level, chroma format and bit depths from the first SPS (an encoder's VPS
// carries the same profile). Reserved bits are 1 as the record's syntax defines them.
// avgFrameRate, constantFrameRate, min_spatial_segmentation_idc and parallelismType are 0
// (unspecified). Other arrays (SEI) are not carried. Tests compare the bytes with ffmpeg's record
// for the same stream.
std::vector<uint8_t> BuildHvcC(const std::vector<uint8_t>& vps_sps_pps_annexb) {
    const uint8_t*         d = vps_sps_pps_annexb.data();
    std::vector<NalSpan>   sets[3];  // VPS, SPS, PPS
    for (const NalSpan& n : SplitAnnexB(d, vps_sps_pps_annexb.size())) {
        if (n.length < 2 || n.length > 0xFFFF) continue;
        const uint8_t t = HevcNalType(d[n.offset]);
        if (t >= kHevcNalVps && t <= kHevcNalPps) sets[t - kHevcNalVps].push_back(n);
    }
    HevcSpsInfo sps;
    if (sets[0].empty() || sets[1].empty() || sets[2].empty() ||
        !ParseHevcSps(d + sets[1][0].offset, sets[1][0].length, sps)) {
        Log::Error("mux: HEVC codec header lacks a VPS, SPS or PPS, or its SPS doesn't parse");
        return {};
    }

    std::vector<uint8_t> out;
    auto w8  = [&](uint32_t v) { out.push_back(uint8_t(v)); };
    auto w16 = [&](uint32_t v) { w8(v >> 8); w8(v); };
    auto w32 = [&](uint32_t v) { w16(v >> 16); w16(v); };
    w8(1);  // configurationVersion
    w8(uint32_t(sps.profile_space) << 6 | uint32_t(sps.tier) << 5 | sps.profile_idc);
    w32(sps.profile_compatibility);
    w32(uint32_t(sps.constraint_flags >> 16));
    w16(uint32_t(sps.constraint_flags));
    w8(sps.level_idc);
    w16(0xF000);  // reserved(4), min_spatial_segmentation_idc(12) = 0
    w8(0xFC);     // reserved(6), parallelismType(2) = 0
    w8(0xFC | sps.chroma_format_idc);
    w8(0xF8 | sps.bit_depth_luma_minus8);
    w8(0xF8 | sps.bit_depth_chroma_minus8);
    w16(0);       // avgFrameRate
    // constantFrameRate(2) = 0, numTemporalLayers(3), temporalIdNested(1), lengthSizeMinusOne(2) = 3
    w8(uint32_t(sps.max_sub_layers & 7) << 3 | uint32_t(sps.temporal_id_nested) << 2 | 3);
    w8(3);        // numOfArrays
    for (uint8_t i = 0; i < 3; ++i) {
        w8(0x80 | (kHevcNalVps + i));  // array_completeness 1, reserved 0, NAL_unit_type
        w16(uint32_t(sets[i].size()));
        for (const NalSpan& n : sets[i]) {
            w16(uint32_t(n.length));
            out.insert(out.end(), d + n.offset, d + n.offset + n.length);
        }
    }
    return out;
}

// Converts one AU's Annex-B NALs into length-prefixed form for the mdat, at mux time
// (ring.h's contract stays a raw-Annex-B byte store). Drops SPS/PPS NALs:
// NVENC's repeatSPSPPS=1 puts them in-band on every IDR (encoder.h), but avcC above already
// carries them once; duplicating them into every keyframe sample is non-standard and some strict
// parsers reject it. Everything else (slice data, SEI, AUD if present) passes through unchanged.
void ConvertAnnexBSample(const std::vector<uint8_t>& annexb, std::vector<uint8_t>& out) {
    auto nals = SplitAnnexB(annexb.data(), annexb.size());
    for (const auto& n : nals) {
        const uint8_t t = NalType(annexb.data(), n);
        if (t == 7 || t == 8) continue;  // SPS / PPS
        uint8_t len_be[4] = {
            uint8_t(n.length >> 24), uint8_t(n.length >> 16), uint8_t(n.length >> 8), uint8_t(n.length),
        };
        out.insert(out.end(), len_be, len_be + 4);
        out.insert(out.end(), annexb.begin() + n.offset, annexb.begin() + n.offset + n.length);
    }
}

namespace {

// --- moov box tree, video-only, single track, non-fragmented -----------------------------------

struct TrackTiming {
    uint32_t              timescale = 0;  // == fps: one CFR tick is exactly one timescale unit
    uint64_t              duration  = 0;  // total ticks
    std::vector<uint32_t> sample_sizes;
    std::vector<uint32_t> sync_samples;   // 1-indexed sample numbers that are keyframes
    struct DeltaRun { uint32_t count, delta; };
    std::vector<DeltaRun> deltas;         // run-length compressed, per 8.6.1.2
    uint64_t               mdat_data_offset = 0;  // absolute file offset of first sample byte
    uint64_t               total_sample_bytes = 0;
    // A fragmented write's chunks, one per fragment the track had samples in. `chunked` false: one
    // chunk at mdat_data_offset holding every sample.
    struct Chunk { uint64_t offset; uint32_t samples; };
    std::vector<Chunk>     chunks;
    bool                   chunked = false;
};

// 12.1.3 Visual Sample Entry (shared header all codec-specific sample entries start with).
void WriteVisualSampleEntry(ByteWriter& w, uint32_t width, uint32_t height) {
    for (int i = 0; i < 6; ++i) w.W8(0);  // reserved
    w.WB16(1);                            // data_reference_index

    w.WB16(0); w.WB16(0);                 // pre_defined, reserved
    w.WB32(0); w.WB32(0); w.WB32(0);      // pre_defined[3]
    w.WB16(uint16_t(width));
    w.WB16(uint16_t(height));
    w.WB32(0x00480000);                   // horizresolution 72dpi
    w.WB32(0x00480000);                   // vertresolution 72dpi
    w.WB32(0);                            // reserved
    w.WB16(1);                            // frame_count

    uint8_t compressor_name[32] = {0};    // pascal string, we leave it empty (length byte 0)
    w.WriteBytes(compressor_name, sizeof(compressor_name));

    w.WB16(0x0018);  // depth
    w.WB16(0xFFFF);  // pre_defined = -1
}

// 12.1.5 Colour information. Hardcoded to bt709 limited range: matches the VUI Encoder::Open()
// bakes into the SPS itself — this box is a second, MP4-level copy of the
// same signal for players that read colr instead of parsing the SPS's VUI.
void WriteColr(ByteWriter& w) {
    WriteBox(w, 19, "colr");
    w.WriteBytes("nclx", 4);
    w.WB16(1);  // colour_primaries = BT.709
    w.WB16(1);  // transfer_characteristics = BT.709
    w.WB16(1);  // matrix_coefficients = BT.709
    w.W8(0);    // full_range_flag = 0 (tv/limited) + 7 reserved bits
}

void WritePasp(ByteWriter& w) {
    WriteBox(w, 16, "pasp");
    w.WB32(1);  // hSpacing
    w.WB32(1);  // vSpacing
}

// The codec-specific half of the video sample entry: ISO/IEC 14496-15 §5.4.2.1 AVCSampleEntry
// ('avc1' + 'avcC') or AV1-ISOBMFF §2.2 AV1SampleEntry ('av01' + 'av1C'). Both carry colr and pasp.
struct VideoEntry {
    const char*          fourcc;
    const char*          config_box;
    std::vector<uint8_t> config;
    MuxPicture           picture;  // resolved: never 0, at most the coded size
};

// 12.1.4 Clean aperture: the top-left `pic_w` x `pic_h` of the coded picture. The offsets are from
// the coded picture's centre, in halves so an odd difference stays exact.
void WriteClap(ByteWriter& w, uint32_t width, uint32_t height, MuxPicture pic) {
    WriteBox(w, 40, "clap");
    w.WB32(pic.width);  w.WB32(1);
    w.WB32(pic.height); w.WB32(1);
    w.WB32(static_cast<uint32_t>(static_cast<int32_t>(pic.width) - static_cast<int32_t>(width)));   w.WB32(2);
    w.WB32(static_cast<uint32_t>(static_cast<int32_t>(pic.height) - static_cast<int32_t>(height))); w.WB32(2);
}

void WriteVideoSampleEntry(ByteWriter& w, uint32_t width, uint32_t height, const VideoEntry& entry) {
    const size_t start = w.Pos();
    WriteBox(w, 0, entry.fourcc);
    WriteVisualSampleEntry(w, width, height);
    WriteBox(w, static_cast<uint32_t>(entry.config.size() + 8), entry.config_box);
    w.WriteBytes(entry.config.data(), entry.config.size());
    WriteColr(w);
    if (entry.picture.width != width || entry.picture.height != height) WriteClap(w, width, height, entry.picture);
    WritePasp(w);
    WriteBoxSize(w, start);
}

void WriteStsd(ByteWriter& w, uint32_t width, uint32_t height, const VideoEntry& entry) {
    const size_t start = w.Pos();
    WriteFullBox(w, 0, "stsd", 0, 0);
    w.WB32(1);  // entry_count
    WriteVideoSampleEntry(w, width, height, entry);
    WriteBoxSize(w, start);
}

// 8.6.1.2 Decoding Time to Sample Box.
void WriteStts(ByteWriter& w, const TrackTiming& t) {
    const size_t start = w.Pos();
    WriteFullBox(w, 0, "stts", 0, 0);
    w.WB32(static_cast<uint32_t>(t.deltas.size()));
    for (const auto& d : t.deltas) { w.WB32(d.count); w.WB32(d.delta); }
    WriteBoxSize(w, start);
}

// 8.6.2 Sync Sample Box (keyframes).
void WriteStss(ByteWriter& w, const TrackTiming& t) {
    const size_t start = w.Pos();
    WriteFullBox(w, 0, "stss", 0, 0);
    w.WB32(static_cast<uint32_t>(t.sync_samples.size()));
    for (uint32_t s : t.sync_samples) w.WB32(s);
    WriteBoxSize(w, start);
}

// 8.7.4 Sample To Chunk Box. A save holds each track in one chunk: a single-entry table. A
// fragmented write has a chunk per fragment, run-length compressed by samples per chunk.
void WriteStsc(ByteWriter& w, const TrackTiming& t) {
    const size_t start = w.Pos();
    WriteFullBox(w, 0, "stsc", 0, 0);
    if (!t.chunked) {
        w.WB32(1);  // entry_count
        w.WB32(1);  // first_chunk
        w.WB32(static_cast<uint32_t>(t.sample_sizes.size()));  // samples_per_chunk
        w.WB32(1);  // sample_description_index
        WriteBoxSize(w, start);
        return;
    }
    const size_t count_pos = w.Pos();
    w.WB32(0);
    uint32_t entries = 0;
    for (size_t i = 0; i < t.chunks.size(); ++i) {
        if (i > 0 && t.chunks[i].samples == t.chunks[i - 1].samples) continue;
        w.WB32(static_cast<uint32_t>(i + 1));  // first_chunk, 1-indexed
        w.WB32(t.chunks[i].samples);
        w.WB32(1);                             // sample_description_index
        ++entries;
    }
    const size_t end = w.Pos();
    w.Seek(count_pos);
    w.WB32(entries);
    w.Seek(end);
    WriteBoxSize(w, start);
}

// 8.7.3 Sample Size Box.
void WriteStsz(ByteWriter& w, const TrackTiming& t) {
    const size_t start = w.Pos();
    WriteFullBox(w, 0, "stsz", 0, 0);
    w.WB32(0);  // sample_size = 0 -> explicit per-sample table follows
    w.WB32(static_cast<uint32_t>(t.sample_sizes.size()));
    for (uint32_t sz : t.sample_sizes) w.WB32(sz);
    WriteBoxSize(w, start);
}

// 8.7.5 Chunk Offset Box; co64 once a chunk starts past 4 GB.
void WriteStco(ByteWriter& w, const TrackTiming& t) {
    const size_t start = w.Pos();
    if (!t.chunked) {
        const bool wide = t.mdat_data_offset > UINT32_MAX;
        WriteFullBox(w, 0, wide ? "co64" : "stco", 0, 0);
        w.WB32(1);  // entry_count — one chunk
        if (wide) w.WB64(t.mdat_data_offset);
        else w.WB32(static_cast<uint32_t>(t.mdat_data_offset));
        WriteBoxSize(w, start);
        return;
    }
    const bool wide = !t.chunks.empty() && t.chunks.back().offset > UINT32_MAX;  // offsets rise
    WriteFullBox(w, 0, wide ? "co64" : "stco", 0, 0);
    w.WB32(static_cast<uint32_t>(t.chunks.size()));
    for (const auto& c : t.chunks) {
        if (wide) w.WB64(c.offset);
        else w.WB32(static_cast<uint32_t>(c.offset));
    }
    WriteBoxSize(w, start);
}

void WriteStbl(ByteWriter& w, uint32_t width, uint32_t height, const VideoEntry& entry,
               const TrackTiming& t) {
    const size_t start = w.Pos();
    WriteBox(w, 0, "stbl");
    WriteStsd(w, width, height, entry);
    WriteStts(w, t);
    // A fragmented file's opening moov has no samples: its fragments say which are sync samples.
    if (!t.chunked || !t.sample_sizes.empty()) WriteStss(w, t);
    WriteStsc(w, t);
    WriteStsz(w, t);
    WriteStco(w, t);
    WriteBoxSize(w, start);
}

void WriteUrl(ByteWriter& w) { WriteFullBox(w, 12, "url ", 0, 1); }  // flag 1: data is in this file

void WriteDref(ByteWriter& w) {
    const size_t start = w.Pos();
    WriteFullBox(w, 0, "dref", 0, 0);
    w.WB32(1);  // entry_count
    WriteUrl(w);
    WriteBoxSize(w, start);
}

void WriteDinf(ByteWriter& w) {
    const size_t start = w.Pos();
    WriteBox(w, 0, "dinf");
    WriteDref(w);
    WriteBoxSize(w, start);
}

void WriteVmhd(ByteWriter& w) {
    WriteFullBox(w, 20, "vmhd", 0, 1);
    w.WB16(0); w.WB16(0); w.WB16(0); w.WB16(0);  // graphicsmode, opcolor r/g/b
}

void WriteMinf(ByteWriter& w, uint32_t width, uint32_t height, const VideoEntry& entry,
               const TrackTiming& t) {
    const size_t start = w.Pos();
    WriteBox(w, 0, "minf");
    WriteVmhd(w);
    WriteDinf(w);
    WriteStbl(w, width, height, entry, t);
    WriteBoxSize(w, start);
}

void WriteHdlr(ByteWriter& w) {
    const size_t start = w.Pos();
    WriteFullBox(w, 0, "hdlr", 0, 0);
    w.WB32(0);
    w.WriteBytes("vide", 4);
    w.WB32(0); w.WB32(0); w.WB32(0);
    static const char kName[] = OMBRA_PRODUCT_NAME " Video Handler";
    w.WriteBytes(kName, sizeof(kName));  // includes NUL terminator
    WriteBoxSize(w, start);
}

// 8.4.2 Media Header Box. `lang_packed` defaults to "und" (21956) — see PackIso639Lang.
// Version 1 (64-bit times) once the duration outgrows 32 bits: 48 kHz audio does past 24 hours.
void WriteMdhd(ByteWriter& w, uint64_t creation_time, const TrackTiming& t, uint16_t lang_packed = 21956) {
    if (t.duration > UINT32_MAX) {
        WriteFullBox(w, 44, "mdhd", 1, 0);
        w.WB64(creation_time);
        w.WB64(creation_time);
        w.WB32(t.timescale);
        w.WB64(t.duration);
    } else {
        WriteFullBox(w, 32, "mdhd", 0, 0);
        w.WB32(static_cast<uint32_t>(creation_time));
        w.WB32(static_cast<uint32_t>(creation_time));
        w.WB32(t.timescale);
        w.WB32(static_cast<uint32_t>(t.duration));
    }
    w.WB16(lang_packed);
    w.WB16(0);       // pre_defined
}

void WriteMdia(ByteWriter& w, uint64_t creation_time, uint32_t width, uint32_t height,
               const VideoEntry& entry, const TrackTiming& t) {
    const size_t start = w.Pos();
    WriteBox(w, 0, "mdia");
    WriteMdhd(w, creation_time, t);
    WriteHdlr(w);
    WriteMinf(w, width, height, entry, t);
    WriteBoxSize(w, start);
}

// 8.3.2 Track Header Box.
void WriteTkhd(ByteWriter& w, uint64_t creation_time, uint32_t width, uint32_t height,
               uint64_t movie_duration_ms) {
    WriteFullBox(w, 92, "tkhd", 0, /*flags=*/0x1 | 0x2);  // enabled | in movie
    w.WB32(static_cast<uint32_t>(creation_time));
    w.WB32(static_cast<uint32_t>(creation_time));
    w.WB32(1);  // track_id
    w.WB32(0);  // reserved
    w.WB32(static_cast<uint32_t>(movie_duration_ms));
    w.WB32(0); w.WB32(0);  // reserved[2]
    w.WB16(0);              // layer
    w.WB16(0);              // alternate_group
    w.WB16(0);              // volume (video track)
    w.WB16(0);              // reserved
    for (int32_t v : kUnityMatrix) w.WB32(static_cast<uint32_t>(v));
    w.WB32(width << 16);
    w.WB32(height << 16);
}

// (QTFF) Track reference to the chapter track: what makes players read it as chapters.
void WriteTrefChap(ByteWriter& w, uint32_t chapter_track_id) {
    WriteBox(w, 20, "tref");
    WriteBox(w, 12, "chap");
    w.WB32(chapter_track_id);
}

void WriteTrak(ByteWriter& w, uint64_t creation_time, uint32_t width, uint32_t height,
               const VideoEntry& entry, const TrackTiming& t, uint64_t movie_duration_ms,
               uint32_t chapter_track_id) {
    const size_t start = w.Pos();
    WriteBox(w, 0, "trak");
    // The display size: the clean aperture where there is one.
    WriteTkhd(w, creation_time, entry.picture.width, entry.picture.height, movie_duration_ms);
    if (chapter_track_id) WriteTrefChap(w, chapter_track_id);
    WriteMdia(w, creation_time, width, height, entry, t);
    WriteBoxSize(w, start);
}

// --- audio (mp4a/esds) box tree -----------------------------------------------------------------

// MPEG-4 "expandable class length" (ISO/IEC 14496-1 §8.3.3): high bit = continuation, low 7 bits
// = value. Every length esds writes here is well under 128 (ASC is 2 bytes; the largest is the
// outer ES_Descriptor at ~25 bytes), so a single terminal byte always suffices — dies rather than
// silently truncating if that ever isn't true (e.g. an ASC with SBR/PS extension data, which this
// project's AAC-LC-only encoder never produces, but a future encoder change might).
void WriteDescLen(ByteWriter& w, uint32_t len) {
    if (len >= 0x80)
        die("mux: esds descriptor length needs multi-byte encoding — not implemented (AAC-LC's "
            "ASC and this file's fixed descriptor fields were assumed to always fit in 7 bits)");
    w.W8(static_cast<uint8_t>(len));
}

// ISO/IEC 14496-14 §5.6 ES Descriptor box, carrying the AudioSpecificConfig AacEncoder::Open()
// already verified is raw (not ADTS-wrapped) and MF-negotiated for AAC-LC.
void WriteEsds(ByteWriter& w, const std::vector<uint8_t>& asc, uint32_t bitrate_bps) {
    const size_t start = w.Pos();
    WriteFullBox(w, 0, "esds", 0, 0);

    const uint32_t dec_specific_len = static_cast<uint32_t>(asc.size());
    const uint32_t dec_config_len = 1 /*objectTypeIndication*/ + 1 /*streamType+flags byte*/ +
                                     3 /*bufferSizeDB*/ + 4 /*maxBitrate*/ + 4 /*avgBitrate*/ +
                                     2 /*DecSpecificInfo tag+len*/ + dec_specific_len;
    const uint32_t es_descr_len = 2 /*ES_ID*/ + 1 /*flags*/ +
                                   2 /*DecoderConfigDescr tag+len*/ + dec_config_len +
                                   2 /*SLConfigDescr tag+len*/ + 1 /*SLConfig data*/;

    w.W8(0x03);  // ES_DescrTag
    WriteDescLen(w, es_descr_len);
    w.WB16(0);   // ES_ID (unused when embedded in an MP4 sample entry)
    w.W8(0);     // streamDependenceFlag(1)=0, URL_Flag(1)=0, OCRstreamFlag(1)=0, streamPriority(5)=0

    w.W8(0x04);  // DecoderConfigDescrTag
    WriteDescLen(w, dec_config_len);
    w.W8(0x40);  // objectTypeIndication: MPEG-4 Audio (AAC)
    w.W8(0x15);  // streamType(6)=0x05 (audio)<<2 | upStream(1)=0<<1 | reserved(1)=1
    w.WB24(0);   // bufferSizeDB — informative only; 0 is a common, accepted muxer default
    w.WB32(bitrate_bps);  // maxBitrate
    w.WB32(bitrate_bps);  // avgBitrate — this project doesn't do true VBR AAC, so max==avg

    w.W8(0x05);  // DecSpecificInfoTag
    WriteDescLen(w, dec_specific_len);
    w.WriteBytes(asc.data(), asc.size());

    w.W8(0x06);  // SLConfigDescrTag
    WriteDescLen(w, 1);
    w.W8(0x02);  // predefined = 0x02 (reserved for use in MP4 files)

    WriteBoxSize(w, start);
}

// ISO/IEC 14496-14 §5.6.1 AudioSampleEntry ('mp4a'), built on 14496-12 §12.2.3's base layout.
void WriteMp4a(ByteWriter& w, uint32_t sample_rate, const std::vector<uint8_t>& asc, uint32_t bitrate_bps) {
    const size_t start = w.Pos();
    WriteBox(w, 0, "mp4a");
    for (int i = 0; i < 6; ++i) w.W8(0);  // reserved (SampleEntry base)
    w.WB16(1);                             // data_reference_index
    w.WB32(0); w.WB32(0);                  // reserved[2] (AudioSampleEntry)
    w.WB16(2);                             // channelcount — stereo throughout
    w.WB16(16);                            // samplesize — matches PcmRing's s16 storage
    w.WB16(0);                             // pre_defined
    w.WB16(0);                             // reserved
    w.WB32(sample_rate << 16);             // samplerate, 16.16 fixed point
    WriteEsds(w, asc, bitrate_bps);
    WriteBoxSize(w, start);
}

void WriteStsdAudio(ByteWriter& w, uint32_t sample_rate, const std::vector<uint8_t>& asc, uint32_t bitrate_bps) {
    const size_t start = w.Pos();
    WriteFullBox(w, 0, "stsd", 0, 0);
    w.WB32(1);  // entry_count
    WriteMp4a(w, sample_rate, asc, bitrate_bps);
    WriteBoxSize(w, start);
}

// Audio's stbl omits stss (8.6.2) entirely — its absence means every sample is a random access
// point, which is true for AAC (no analog to H.264's IDR/non-IDR distinction). stts/stsc/stsz/
// stco are the same box shapes as video's, reused as-is against an audio-flavored TrackTiming.
void WriteStblAudio(ByteWriter& w, uint32_t sample_rate, const std::vector<uint8_t>& asc,
                    uint32_t bitrate_bps, const TrackTiming& t) {
    const size_t start = w.Pos();
    WriteBox(w, 0, "stbl");
    WriteStsdAudio(w, sample_rate, asc, bitrate_bps);
    WriteStts(w, t);
    WriteStsc(w, t);
    WriteStsz(w, t);
    WriteStco(w, t);
    WriteBoxSize(w, start);
}

// 8.4.5.2 Sound Media Header Box — audio's analog to WriteVmhd.
void WriteSmhd(ByteWriter& w) {
    WriteFullBox(w, 16, "smhd", 0, 0);
    w.WB16(0);  // balance (centered)
    w.WB16(0);  // reserved
}

void WriteMinfAudio(ByteWriter& w, uint32_t sample_rate, const std::vector<uint8_t>& asc,
                    uint32_t bitrate_bps, const TrackTiming& t) {
    const size_t start = w.Pos();
    WriteBox(w, 0, "minf");
    WriteSmhd(w);
    WriteDinf(w);
    WriteStblAudio(w, sample_rate, asc, bitrate_bps, t);
    WriteBoxSize(w, start);
}

// `name` becomes the track's handler_name — what Premiere/Resolve/Vegas actually display for an
// audio track. This is not cosmetic, do not skip.
void WriteHdlrAudio(ByteWriter& w, const std::string& name) {
    const size_t start = w.Pos();
    WriteFullBox(w, 0, "hdlr", 0, 0);
    w.WB32(0);
    w.WriteBytes("soun", 4);
    w.WB32(0); w.WB32(0); w.WB32(0);
    w.WriteBytes(name.c_str(), name.size() + 1);  // pascal-less cstring, NUL included
    WriteBoxSize(w, start);
}

// WriteMdhd (8.4.2) is reused unchanged for audio — its `timescale`/`duration` come from the
// TrackTiming passed in, which the caller sets to the audio sample rate, not fps.
void WriteMdiaAudio(ByteWriter& w, uint64_t creation_time, uint32_t sample_rate,
                    const std::vector<uint8_t>& asc, uint32_t bitrate_bps, const TrackTiming& t,
                    const std::string& name, uint16_t lang_packed) {
    const size_t start = w.Pos();
    WriteBox(w, 0, "mdia");
    WriteMdhd(w, creation_time, t, lang_packed);
    WriteHdlrAudio(w, name);
    WriteMinfAudio(w, sample_rate, asc, bitrate_bps, t);
    WriteBoxSize(w, start);
}

void WriteTkhdAudio(ByteWriter& w, uint64_t creation_time, uint32_t track_id, uint64_t movie_duration_ms) {
    WriteFullBox(w, 92, "tkhd", 0, /*flags=*/0x1 | 0x2);  // enabled | in movie
    w.WB32(static_cast<uint32_t>(creation_time));
    w.WB32(static_cast<uint32_t>(creation_time));
    w.WB32(track_id);
    w.WB32(0);  // reserved
    w.WB32(static_cast<uint32_t>(movie_duration_ms));
    w.WB32(0); w.WB32(0);   // reserved[2]
    w.WB16(0);               // layer
    w.WB16(0);               // alternate_group
    w.WB16(0x0100);          // volume 1.0 — audio track, unlike video's 0
    w.WB16(0);                // reserved
    for (int32_t v : kUnityMatrix) w.WB32(static_cast<uint32_t>(v));
    w.WB32(0);  // width = 0 for a non-visual track
    w.WB32(0);  // height = 0 for a non-visual track
}

// 8.6.5 Edit List: the track plays from `media_time` samples into its media, for
// `segment_duration_ms`. One edit, rate 1.
void WriteEdts(ByteWriter& w, uint64_t segment_duration_ms, uint32_t media_time) {
    const size_t start = w.Pos();
    WriteBox(w, 0, "edts");
    WriteFullBox(w, 28, "elst", 0, 0);
    w.WB32(1);  // entry_count
    w.WB32(static_cast<uint32_t>(segment_duration_ms));
    w.WB32(media_time);
    w.WB16(1);  // media_rate_integer
    w.WB16(0);  // media_rate_fraction
    WriteBoxSize(w, start);
}

void WriteTrakAudio(ByteWriter& w, uint64_t creation_time, uint32_t track_id, uint32_t sample_rate,
                    const std::vector<uint8_t>& asc, uint32_t bitrate_bps, const TrackTiming& t,
                    uint64_t movie_duration_ms, const std::string& name, uint16_t lang_packed,
                    uint32_t skip_samples) {
    const size_t start = w.Pos();
    WriteBox(w, 0, "trak");
    WriteTkhdAudio(w, creation_time, track_id, movie_duration_ms);
    if (skip_samples > 0) {
        const uint64_t played = t.duration > skip_samples ? t.duration - skip_samples : 0;
        WriteEdts(w, t.timescale ? played * 1000 / t.timescale : 0, skip_samples);
    }
    WriteMdiaAudio(w, creation_time, sample_rate, asc, bitrate_bps, t, name, lang_packed);
    WriteBoxSize(w, start);
}

// --- chapters: QuickTime text track (OBS mp4-mux.c) and Nero chpl -------------------------------

// OBS's TEXT_STUB_HEADER (mp4-mux-internal.h), the sample description FFmpeg writes too: no style,
// one unnamed font.
constexpr uint8_t kTextStubHeader[] = {
    0x00, 0x00, 0x00, 0x01,  // displayFlags
    0x00, 0x00,              // horizontal + vertical justification
    0x00, 0x00, 0x00, 0x00,  // bgColourRed/Green/Blue/Alpha
    0x00, 0x00, 0x00, 0x00,  // defTextBoxTop/Left
    0x00, 0x00, 0x00, 0x00,  // defTextBoxBottom/Right
    0x00, 0x00, 0x00, 0x00,  // startChar + endChar
    0x00, 0x01,              // fontID
    0x00, 0x00,              // fontStyleFlags + fontSize
    0x00, 0x00, 0x00, 0x00,  // fgColourRed/Green/Blue/Alpha
    0x00, 0x00, 0x00, 0x0D, 'f', 't', 'a', 'b',  // FontTableBox
    0x00, 0x01,              // entry count
    0x00, 0x01,              // font ID
    0x00,                    // font name length
};

// OBS's CHAPTER_PKT_FOOTER: an `encd` box saying the sample text is UTF-8.
constexpr uint8_t kChapterSampleFooter[12] = {0x00, 0x00, 0x00, 0x0C, 'e', 'n', 'c', 'd', 0x00, 0x00, 0x01, 0x00};

// A chapter title cut to `max_bytes` without splitting a UTF-8 sequence.
size_t Utf8Prefix(const std::string& s, size_t max_bytes) {
    if (s.size() <= max_bytes) return s.size();
    size_t n = max_bytes;
    while (n > 0 && (static_cast<uint8_t>(s[n]) & 0xC0) == 0x80) --n;
    return n;
}

// The chapters a file gets: sorted, inside the video, with kStartChapter at 0 when none is there.
std::vector<MuxChapter> FileChapters(const MuxMarkers& markers, uint64_t video_ms) {
    std::vector<MuxChapter> out;
    for (const MuxChapter& c : markers.chapters)
        if (c.ms < video_ms) out.push_back(c);
    if (out.empty()) return out;
    std::stable_sort(out.begin(), out.end(), [](const MuxChapter& a, const MuxChapter& b) { return a.ms < b.ms; });
    if (out.front().ms > 0) out.insert(out.begin(), MuxChapter{0, kStartChapter});
    return out;
}

// (QTFF) Base media information header: what a text track has instead of vmhd/smhd.
void WriteGmhd(ByteWriter& w) {
    const size_t start = w.Pos();
    WriteBox(w, 0, "gmhd");
    WriteFullBox(w, 24, "gmin", 0, 0);
    w.WB16(0x40);    // graphics mode
    w.WB16(0x8000);  // opColor r, g, b
    w.WB16(0x8000);
    w.WB16(0x8000);
    w.WB16(0);       // balance
    w.WB16(0);       // reserved
    WriteBox(w, 44, "text");
    w.WB16(0x01);  // identity matrix, not 16.16 fixed point
    for (int i = 0; i < 3; ++i) w.WB32(0);
    w.WB32(0x01);
    for (int i = 0; i < 3; ++i) w.WB32(0);
    w.WB32(0x00004000);
    w.WB16(0);  // undocumented
    WriteBoxSize(w, start);
}

void WriteTrakChapters(ByteWriter& w, uint64_t creation_time, uint32_t track_id, const TrackTiming& t,
                       uint64_t movie_duration_ms) {
    const size_t start = w.Pos();
    WriteBox(w, 0, "trak");
    // Flags: in movie, not enabled, as FFmpeg writes it, or players offer it as a subtitle track.
    WriteFullBox(w, 92, "tkhd", 0, 0x2);
    w.WB32(static_cast<uint32_t>(creation_time));
    w.WB32(static_cast<uint32_t>(creation_time));
    w.WB32(track_id);
    w.WB32(0);  // reserved
    w.WB32(static_cast<uint32_t>(movie_duration_ms));
    w.WB32(0); w.WB32(0);  // reserved[2]
    w.WB16(0); w.WB16(0);  // layer, alternate_group
    w.WB16(0); w.WB16(0);  // volume, reserved
    for (int32_t v : kUnityMatrix) w.WB32(static_cast<uint32_t>(v));
    w.WB32(0); w.WB32(0);  // width, height

    const size_t mdia = w.Pos();
    WriteBox(w, 0, "mdia");
    WriteMdhd(w, creation_time, t);
    {
        const size_t hdlr = w.Pos();
        WriteFullBox(w, 0, "hdlr", 0, 0);
        w.WB32(0);
        w.WriteBytes("text", 4);
        w.WB32(0); w.WB32(0); w.WB32(0);
        static const char kName[] = OMBRA_PRODUCT_NAME " Chapter Handler";
        w.WriteBytes(kName, sizeof(kName));
        WriteBoxSize(w, hdlr);
    }
    const size_t minf = w.Pos();
    WriteBox(w, 0, "minf");
    WriteGmhd(w);
    WriteDinf(w);
    const size_t stbl = w.Pos();
    WriteBox(w, 0, "stbl");
    {
        const size_t stsd = w.Pos();
        WriteFullBox(w, 0, "stsd", 0, 0);
        w.WB32(1);  // entry_count
        const size_t text = w.Pos();
        WriteBox(w, 0, "text");
        w.WB32(0); w.WB16(0);  // reserved[6]
        w.WB16(1);             // data_reference_index
        w.WriteBytes(kTextStubHeader, sizeof(kTextStubHeader));
        WriteBoxSize(w, text);
        WriteBoxSize(w, stsd);
    }
    WriteStts(w, t);
    WriteStsc(w, t);
    WriteStsz(w, t);
    WriteStco(w, t);
    WriteBoxSize(w, stbl);
    WriteBoxSize(w, minf);
    WriteBoxSize(w, mdia);
    WriteBoxSize(w, start);
}

// Nero chapters (`chpl`, FFmpeg's layout): what some Windows players read instead of the chapter
// track. Holds at most 255 chapters of 255 bytes.
void WriteChpl(ByteWriter& w, const std::vector<MuxChapter>& chapters) {
    const size_t start = w.Pos();
    WriteFullBox(w, 0, "chpl", 1, 0);
    w.WB32(0);  // reserved
    const size_t count = (std::min)(chapters.size(), size_t{255});
    w.W8(static_cast<uint8_t>(count));
    for (size_t i = 0; i < count; ++i) {
        w.WB64(chapters[i].ms * 10000);  // 100 ns units
        const size_t len = Utf8Prefix(chapters[i].title, 255);
        w.W8(static_cast<uint8_t>(len));
        w.WriteBytes(chapters[i].title.data(), len);
    }
    WriteBoxSize(w, start);
}

// iTunes-style metadata with one freeform ("----") tag: mean OMBRA_PRODUCT_NAME, name `key`.
void WriteFreeformMeta(ByteWriter& w, const char* key, const std::string& value) {
    const size_t meta = w.Pos();
    WriteFullBox(w, 0, "meta", 0, 0);
    {
        const size_t hdlr = w.Pos();
        WriteFullBox(w, 0, "hdlr", 0, 0);
        w.WB32(0);
        w.WriteBytes("mdir", 4);
        w.WriteBytes("appl", 4);
        w.WB32(0); w.WB32(0);
        w.W8(0);  // empty name
        WriteBoxSize(w, hdlr);
    }
    const size_t ilst = w.Pos();
    WriteBox(w, 0, "ilst");
    const size_t item = w.Pos();
    WriteBox(w, 0, "----");
    const size_t mean = w.Pos();
    WriteFullBox(w, 0, "mean", 0, 0);
    w.WriteBytes(OMBRA_PRODUCT_NAME, sizeof(OMBRA_PRODUCT_NAME) - 1);
    WriteBoxSize(w, mean);
    const size_t name = w.Pos();
    WriteFullBox(w, 0, "name", 0, 0);
    w.WriteBytes(key, std::strlen(key));
    WriteBoxSize(w, name);
    const size_t data = w.Pos();
    WriteBox(w, 0, "data");
    w.WB32(1);  // type: UTF-8
    w.WB32(0);  // locale
    w.WriteBytes(value.data(), value.size());
    WriteBoxSize(w, data);
    WriteBoxSize(w, item);
    WriteBoxSize(w, ilst);
    WriteBoxSize(w, meta);
}

void WriteUdta(ByteWriter& w, const std::vector<MuxChapter>& chapters, const std::string& json) {
    if (chapters.empty() && json.empty()) return;
    const size_t start = w.Pos();
    WriteBox(w, 0, "udta");
    if (!chapters.empty()) WriteChpl(w, chapters);
    if (!json.empty()) WriteFreeformMeta(w, "markers", json);
    WriteBoxSize(w, start);
}

// 8.2.2 Movie Header Box.
void WriteMvhd(ByteWriter& w, uint64_t creation_time, uint64_t movie_duration_ms, uint32_t next_track_id) {
    WriteFullBox(w, 108, "mvhd", 0, 0);
    w.WB32(static_cast<uint32_t>(creation_time));
    w.WB32(static_cast<uint32_t>(creation_time));
    w.WB32(1000);  // movie timescale: milliseconds
    w.WB32(static_cast<uint32_t>(movie_duration_ms));
    w.WB32(0x00010000);  // rate 1.0
    w.WB16(0x0100);       // volume 1.0
    w.WB16(0); w.WB32(0); w.WB32(0);  // reserved
    for (int32_t v : kUnityMatrix) w.WB32(static_cast<uint32_t>(v));
    for (int i = 0; i < 6; ++i) w.WB32(0);  // pre_defined[6]
    w.WB32(next_track_id);
}

// `fragments`: the file has movie fragments at some point (iso6). A fragmented write keeps the
// brand once it's made plain: a plain file is still valid iso6, and the header keeps its size.
void WriteFtyp(ByteWriter& w, VideoCodec codec, bool fragments = false) {
    const size_t start = w.Pos();
    WriteBox(w, 0, "ftyp");
    w.WriteBytes("isom", 4);  // major_brand
    w.WB32(512);               // minor_version
    w.WriteBytes("isom", 4);
    w.WriteBytes("iso2", 4);
    if (fragments) w.WriteBytes("iso6", 4);
    // The codec brand, where one is registered (none for HEVC; FFmpeg writes none either).
    if (codec != VideoCodec::HEVC) w.WriteBytes(codec == VideoCodec::AV1 ? "av01" : "avc1", 4);
    w.WriteBytes("mp41", 4);
    WriteBoxSize(w, start);
}

// Empty `audio` is a video-only file (the default when a save has
// no audio ring or the audio window came up empty). Each entry's TrackTiming's timescale is that
// track's own sample rate, not fps — WriteMdhd (reused for every track) doesn't care which.
struct AudioMoovParams {
    uint32_t                    sample_rate = 48000;
    const std::vector<uint8_t>* asc = nullptr;
    uint32_t                    bitrate_bps = 0;
    const TrackTiming*          timing = nullptr;
    std::string                 name;
    uint16_t                    lang_packed = 21956;  // "und"
    uint32_t                    skip_samples = 0;     // MuxAudioTrack::skip_samples
};

// 8.8.3 Track Extends Box: a fragmented track's defaults, all given per fragment instead.
void WriteTrex(ByteWriter& w, uint32_t track_id) {
    WriteFullBox(w, 32, "trex", 0, 0);
    w.WB32(track_id);
    w.WB32(1);  // default_sample_description_index
    w.WB32(0);  // default_sample_duration
    w.WB32(0);  // default_sample_size
    w.WB32(0);  // default_sample_flags
}

// `chapter_t` null: no chapter track. `fragmented`: a fragmented write's opening moov (empty
// sample tables, mvex), without chapters or the tag, which only the final moov knows.
void WriteMoov(ByteWriter& w, uint64_t creation_time, uint32_t width, uint32_t height,
               const VideoEntry& entry, const TrackTiming& video_t,
               const std::vector<AudioMoovParams>& audio, const TrackTiming* chapter_t,
               const std::vector<MuxChapter>& chapters, const std::string& markers_json,
               bool fragmented = false) {
    auto duration_ms = [](const TrackTiming& t) {
        return t.timescale ? (t.duration * 1000 / t.timescale) : 0;
    };
    uint64_t movie_duration_ms = duration_ms(video_t);
    for (const auto& a : audio) {
        TrackTiming played = *a.timing;
        played.duration    = played.duration > a.skip_samples ? played.duration - a.skip_samples : 0;
        movie_duration_ms  = (std::max)(movie_duration_ms, duration_ms(played));
    }

    const size_t start = w.Pos();
    WriteBox(w, 0, "moov");
    const uint32_t chapter_track_id = chapter_t ? static_cast<uint32_t>(2 + audio.size()) : 0;
    WriteMvhd(w, creation_time, movie_duration_ms, static_cast<uint32_t>(2 + audio.size() + (chapter_t ? 1 : 0)));
    WriteTrak(w, creation_time, width, height, entry, video_t, movie_duration_ms, chapter_track_id);
    for (size_t i = 0; i < audio.size(); ++i) {
        const auto& a = audio[i];
        WriteTrakAudio(w, creation_time, /*track_id=*/static_cast<uint32_t>(2 + i), a.sample_rate,
                       *a.asc, a.bitrate_bps, *a.timing, movie_duration_ms, a.name, a.lang_packed,
                       a.skip_samples);
    }
    if (chapter_t) WriteTrakChapters(w, creation_time, chapter_track_id, *chapter_t, movie_duration_ms);
    if (fragmented) {
        const size_t mvex = w.Pos();
        WriteBox(w, 0, "mvex");
        for (uint32_t id = 1; id <= 1 + audio.size(); ++id) WriteTrex(w, id);
        WriteBoxSize(w, mvex);
    }
    WriteUdta(w, chapters, markers_json);
    WriteBoxSize(w, start);
}

// The mdat goes straight to disk through this in large writes; only ftyp and moov (small) are
// built in memory. Building the whole file in a vector first held the clip twice (the AU copies
// plus the file image) and spent its time growing and copying that vector.
class Mp4FileSink {
public:
    explicit Mp4FileSink(const std::wstring& path) : path_(path), file_(path, DiskFile::Mode::kCreate) {
        ok_ = file_.IsOpen();
        if (ok_) buf_.reserve(kBufferBytes);
    }
    // A file someone else opened and keeps (MuxFile::Open), emptied and written from the start;
    // emptied again instead of deleted on failure.
    struct Borrowed {};
    Mp4FileSink(void* handle, Borrowed) : file_(handle), borrowed_(true) {
        ok_ = file_.IsOpen() && file_.CutTo(0);
        if (ok_) buf_.reserve(kBufferBytes);
    }
    static std::unique_ptr<Mp4FileSink> For(const MuxFile& file) {
        return file.handle ? std::make_unique<Mp4FileSink>(file.handle, Borrowed{}) : std::make_unique<Mp4FileSink>(file.path);
    }
    // An existing file, read and then appended to (Mp4FragmentedWriter::Recover): shared with no
    // one while it's open, kept whatever happens. Appending starts at its end.
    struct Existing {};
    Mp4FileSink(const std::wstring& path, Existing) : path_(path), file_(path, DiskFile::Mode::kUpdate), keep_(true) {
        const std::optional<uint64_t> size = file_.IsOpen() ? file_.Size() : std::nullopt;
        if (!size) return;  // not empty: Recover must say it failed, or no later start tries again
        flushed_ = *size;
        ok_      = file_.SeekTo(flushed_);
    }
    DiskFile::Problem OpenProblem() const { return file_.problem(); }
    // Reads written bytes: [pos, pos + n) within Pos(), nothing buffered. Moves the file pointer:
    // only before the next write, which Truncate puts back.
    bool ReadAt(uint64_t pos, void* dst, size_t n) {
        if (!ok_ || !buf_.empty() || pos > flushed_ || n > flushed_ - pos) return false;
        return file_.ReadAt(pos, dst, n);
    }
    ~Mp4FileSink() {
        if (borrowed_) {
            if (!ok_ && !keep_) file_.CutTo(0);
            return;
        }
        const bool created = file_.IsOpen();
        file_.Close();
        if (created && !ok_ && !keep_) RemoveFile(path_);  // no half-written clip left behind
    }
    Mp4FileSink(const Mp4FileSink&) = delete;
    Mp4FileSink& operator=(const Mp4FileSink&) = delete;

    uint64_t Pos() const { return flushed_ + buf_.size(); }

    void Write(const uint8_t* p, size_t n) {
        if (!ok_) return;
        if (buf_.size() + n > kBufferBytes) {
            Flush();
            if (n >= kBufferBytes) {
                WriteRaw(p, n);
                flushed_ += n;
                return;
            }
        }
        buf_.insert(buf_.end(), p, p + n);
    }
    void Write(const std::vector<uint8_t>& v) { Write(v.data(), v.size()); }

    // Overwrites bytes already written (a box size), then appending continues at the end.
    void Patch(uint64_t pos, const uint8_t* p, size_t n) {
        Flush();
        if (!ok_) return;
        ok_ = file_.SeekTo(pos);
        if (ok_) WriteRaw(p, n);
        if (ok_) ok_ = file_.SeekTo(flushed_);
    }

    // The file is deleted on destruction instead of kept.
    void Discard() {
        ok_   = false;
        keep_ = false;
    }
    // A failed write keeps what reached the file (a fragmented recording plays up to there).
    void KeepOnFailure() { keep_ = true; }
    bool Ok() const { return ok_; }

    bool Finish() {
        Flush();
        return ok_;
    }

    // Hands the buffered bytes to the system, so a crash of this process loses none of them.
    void Flush() {
        if (!ok_ || buf_.empty()) return;
        WriteRaw(buf_.data(), buf_.size());
        flushed_ += buf_.size();
        buf_.clear();
    }

    // Flush, then waits until the bytes and the file's size are on the disk, so a power cut or a
    // system crash loses none of them either.
    bool Sync() {
        Flush();
        if (ok_ && !file_.Sync()) ok_ = false;
        return ok_;
    }

    // Cuts the file back to `pos` (at most what was written) and appends from there.
    bool Truncate(uint64_t pos) {
        if (!file_.IsOpen() || pos > Pos()) return false;
        Flush();
        buf_.clear();
        if (!file_.CutTo(pos)) {
            file_.SeekTo(flushed_);  // still whole (another program has it mapped): appending goes on at its end
            return false;
        }
        flushed_ = pos;
        return true;
    }
    // Writes again after a failed one, once Truncate took what that left off the file.
    void Retry() { ok_ = file_.IsOpen(); }

private:
    static constexpr size_t kBufferBytes = 4u << 20;
    void WriteRaw(const uint8_t* p, size_t n) { ok_ = ok_ && file_.Write(p, n); }

    std::wstring         path_;
    DiskFile             file_;
    bool                 ok_ = false;
    bool                 keep_ = false;
    bool                 borrowed_ = false;  // the handle is the caller's: never closed or deleted
    std::vector<uint8_t> buf_;
    uint64_t             flushed_ = 0;  // bytes already handed to the file
};

// WriteDescLen's single-byte lengths: esds wraps the ASC in ~23 bytes of fixed descriptors.
bool AudioTracksFit(const std::vector<MuxAudioTrack>& tracks) {
    for (const auto& track : tracks) {
        if (track.asc.size() > 100) {
            Log::Error("mux: AudioSpecificConfig of %zu bytes doesn't fit esds' 1-byte lengths", track.asc.size());
            return false;
        }
    }
    return true;
}

// The sample entry and config box names for `codec`. HEVC is hvc1, not hev1: samples carry no
// parameter sets, and Apple's players take only hvc1.
VideoEntry EntryFor(VideoCodec codec, std::vector<uint8_t> config, MuxPicture picture) {
    switch (codec) {
        case VideoCodec::AV1:  return {"av01", "av1C", std::move(config), picture};
        case VideoCodec::HEVC: return {"hvc1", "hvcC", std::move(config), picture};
        default:               return {"avc1", "avcC", std::move(config), picture};
    }
}

// The video sample entry for `codec_header`; its config is empty when the header doesn't parse.
VideoEntry MakeVideoEntry(const std::vector<uint8_t>& codec_header, uint32_t width, uint32_t height,
                          VideoCodec codec, MuxPicture picture) {
    std::vector<uint8_t> config = codec == VideoCodec::AV1    ? BuildAv1C(codec_header.data(), codec_header.size())
                                  : codec == VideoCodec::HEVC ? BuildHvcC(codec_header)
                                                              : BuildAvcC(codec_header);
    VideoEntry entry = EntryFor(codec, std::move(config), {});
    entry.picture.width = picture.width ? (std::min)(picture.width, width) : width;
    entry.picture.height = picture.height ? (std::min)(picture.height, height) : height;
    if (entry.config.empty())
        Log::Error("mux: %s codec header did not parse (%zu bytes)", VideoCodecName(codec), codec_header.size());
    return entry;
}

// One video sample as MP4 stores it, handed to `write` in pieces: H.264's and HEVC's NALs
// length-prefixed without parameter sets (avcC/hvcC carry them), AV1's temporal unit minus the OBUs
// MP4 keeps out of samples (through `obus`, reused). Returns the sample's size; false on a
// malformed AV1 sample.
template <class Write>
bool WriteVideoSample(VideoCodec codec, const std::vector<uint8_t>& annexb, std::vector<uint8_t>& obus,
                      const Write& write, uint32_t& size) {
    size = 0;
    if (codec == VideoCodec::AV1) {
        obus.clear();
        if (!FilterAv1Sample(annexb.data(), annexb.size(), obus)) return false;
        write(obus.data(), obus.size());
        size = static_cast<uint32_t>(obus.size());
        return true;
    }
    const bool hevc = codec == VideoCodec::HEVC;
    for (const auto& n : SplitAnnexB(annexb.data(), annexb.size())) {
        if (n.length == 0) continue;
        if (hevc) {
            const uint8_t type = HevcNalType(annexb[n.offset]);
            if (type >= kHevcNalVps && type <= kHevcNalPps) continue;
        } else {
            const uint8_t type = NalType(annexb.data(), n);
            if (type == 7 || type == 8) continue;  // SPS / PPS
        }
        const uint8_t len_be[4] = {uint8_t(n.length >> 24), uint8_t(n.length >> 16),
                                   uint8_t(n.length >> 8), uint8_t(n.length)};
        write(len_be, 4);
        write(annexb.data() + n.offset, n.length);
        size += static_cast<uint32_t>(4 + n.length);
    }
    return true;
}

// Chapter samples (OBS writes them at the final flush): a 16-bit length, the UTF-8 title, the encd
// footer. Each lasts until the next; the last until the video ends.
TrackTiming WriteChapterSamples(Mp4FileSink& sink, const std::vector<MuxChapter>& chapters, uint64_t video_ms) {
    TrackTiming chapter_t;
    chapter_t.timescale        = 1000;
    chapter_t.duration         = video_ms;
    chapter_t.mdat_data_offset = sink.Pos();
    for (size_t i = 0; i < chapters.size(); ++i) {
        const MuxChapter& c   = chapters[i];
        const size_t      len = Utf8Prefix(c.title, UINT16_MAX);
        const uint8_t     len_be[2] = {uint8_t(len >> 8), uint8_t(len)};
        sink.Write(len_be, 2);
        sink.Write(reinterpret_cast<const uint8_t*>(c.title.data()), len);
        sink.Write(kChapterSampleFooter, sizeof(kChapterSampleFooter));
        chapter_t.sample_sizes.push_back(static_cast<uint32_t>(2 + len + sizeof(kChapterSampleFooter)));
        const uint64_t until = i + 1 < chapters.size() ? chapters[i + 1].ms : video_ms;
        const uint32_t delta = static_cast<uint32_t>(until - c.ms);
        if (!chapter_t.deltas.empty() && chapter_t.deltas.back().delta == delta) chapter_t.deltas.back().count++;
        else chapter_t.deltas.push_back({1, delta});
    }
    return chapter_t;
}

AudioMoovParams MakeAudioMoovParams(const MuxAudioTrack& track, const TrackTiming& timing) {
    AudioMoovParams p;
    p.sample_rate  = track.sample_rate;
    p.asc          = &track.asc;
    p.bitrate_bps  = track.bitrate_bps;  // esds's maxBitrate/avgBitrate: informative, not used to decode
    p.timing       = &timing;
    p.name         = track.name;
    p.lang_packed  = PackIso639Lang(track.language);
    p.skip_samples = track.skip_samples;
    return p;
}

// MP4 timestamps are seconds since 1904-01-01; 2082844800 is the offset to the Unix epoch.
uint64_t Mp4Now() { return static_cast<uint64_t>(std::time(nullptr)) + 2082844800ULL; }

}  // namespace

bool MuxWriteMp4Stream(const MuxFile& file, const std::vector<uint8_t>& codec_header,
                        uint32_t width, uint32_t height, uint32_t fps, const MuxPullSample& next,
                        const MuxTakeTail& take_tail, VideoCodec codec, uint32_t last_sample_ticks,
                        MuxPicture picture) {
    const VideoEntry entry = MakeVideoEntry(codec_header, width, height, codec, picture);
    if (entry.config.empty()) return false;
    const std::unique_ptr<Mp4FileSink> sink_owner = Mp4FileSink::For(file);
    Mp4FileSink&                       sink       = *sink_owner;
    {
        ByteWriter ftyp;
        WriteFtyp(ftyp, codec);
        sink.Write(ftyp.Data());
    }

    // mdat, written before moov so sample offsets are known by construction: box header now (size
    // patched after), then every sample's data back to back in one chunk — video first, then audio
    // (if present). An 8-byte free box goes first (ffmpeg's trick): if the mdat passes 4 GB, the
    // free box and the 32-bit header become one 64-bit mdat header in the same 16 bytes.
    const uint64_t free_start = sink.Pos();
    const uint64_t mdat_start = free_start + 8;
    {
        ByteWriter hdr;
        WriteBox(hdr, 8, "free");
        WriteBox(hdr, 0, "mdat");
        sink.Write(hdr.Data());
    }
    const uint64_t mdat_data_start = sink.Pos();

    TrackTiming t;
    t.timescale         = fps;
    t.mdat_data_offset  = mdat_data_start;

    // stts: per-sample duration in timescale units, run-length compressed as samples arrive.
    // timescale == fps, so one CFR tick's worth of duration is exactly one timescale unit: a
    // tick_index delta of 1 (the normal case) is a duration of 1, with no float rounding anywhere.
    uint64_t total_ticks = 0;
    auto add_delta = [&](uint32_t delta) {
        total_ticks += delta;
        if (!t.deltas.empty() && t.deltas.back().delta == delta) t.deltas.back().count++;
        else t.deltas.push_back({1, delta});
    };

    // H.264, HEVC: ConvertAnnexBSample's conversion, written straight to the sink with no per-sample copy.
    // AV1: the temporal unit minus the OBUs MP4 keeps out of samples, through one reused buffer.
    // Only the sample tables grow (MuxWriteMp4Stream); the bytes go straight to disk.
    std::vector<uint8_t> annexb, obus;
    MuxVideoSample sample;
    uint64_t prev_tick = 0;
    for (size_t i = 0;; ++i) {
        const MuxPull got = next(sample, annexb);
        if (got == MuxPull::kEnd) break;
        if (got == MuxPull::kFail) {
            sink.Discard();
            return false;
        }
        if (i == 0 && !sample.is_keyframe) {
            Log::Error("mux: the first video sample isn't a keyframe");
            sink.Discard();
            return false;
        }
        if (i > 0) {
            // Equal ticks are a zero-duration sample (some imported files have them); a tick going
            // back, or a gap stts can't hold, is a broken source.
            if (sample.tick_index < prev_tick || sample.tick_index - prev_tick > UINT32_MAX) {
                Log::Error("mux: sample %zu's tick %llu can't follow %llu", i,
                           static_cast<unsigned long long>(sample.tick_index),
                           static_cast<unsigned long long>(prev_tick));
                sink.Discard();
                return false;
            }
            add_delta(static_cast<uint32_t>(sample.tick_index - prev_tick));
        }
        prev_tick = sample.tick_index;
        uint32_t sample_size = 0;
        if (!WriteVideoSample(codec, annexb, obus, [&](const uint8_t* p, size_t n) { sink.Write(p, n); },
                              sample_size)) {
            Log::Error("mux: malformed AV1 OBU in sample %zu", i);
            sink.Discard();
            return false;
        }
        t.sample_sizes.push_back(sample_size);
        if (sample.is_keyframe) t.sync_samples.push_back(static_cast<uint32_t>(i + 1));  // 1-indexed
    }
    if (t.sample_sizes.empty()) {
        Log::Error("mux: no video samples");
        sink.Discard();
        return false;
    }

    // Audio and markers are taken only now, so a source still recording hands over everything it
    // collected.
    static const std::vector<MuxAudioTrack> kNoAudio;
    MuxTail tail;
    if (take_tail && !take_tail(tail)) {
        sink.Discard();
        return false;
    }
    // Last sample has no following AU to diff against; the caller says how long it held (one tick
    // unless a trim cut before a gap), so stts entry counts equal the sample count (ISO/IEC 14496-12
    // §8.6.1.2 requires this).
    add_delta(last_sample_ticks ? last_sample_ticks : 1);
    t.duration = total_ticks;

    const std::vector<MuxAudioTrack>& audio_tracks = tail.audio ? *tail.audio : kNoAudio;
    if (!AudioTracksFit(audio_tracks)) {
        sink.Discard();
        return false;
    }

    // N audio tracks, each written back to back
    // into the same mdat the video samples just filled. Every AAC frame is a fixed
    // kSamplesPerFrame-sample duration — unlike video's variable-tick-delta stts, each track's stts
    // is always a single-entry run (one delta, repeated for every sample), since MF's AAC encoder
    // never emits a partial-duration frame. `audio_track_timings` must outlive WriteMoov below —
    // AudioMoovParams::timing points into it, so it's declared before that call and not touched
    // again after.
    constexpr uint32_t kSamplesPerAacFrame = 1024;  // AacEncoder::kSamplesPerFrame
    std::vector<TrackTiming> audio_track_timings(audio_tracks.size());
    for (size_t i = 0; i < audio_tracks.size(); ++i) {
        const auto& track = audio_tracks[i];
        TrackTiming& audio_t = audio_track_timings[i];
        audio_t.timescale        = track.sample_rate;
        audio_t.mdat_data_offset = sink.Pos();
        audio_t.sample_sizes.reserve(track.frames.size());
        for (const auto& frame : track.frames) {
            sink.Write(frame.data);
            audio_t.sample_sizes.push_back(static_cast<uint32_t>(frame.data.size()));
        }
        audio_t.deltas.push_back({static_cast<uint32_t>(track.frames.size()), kSamplesPerAacFrame});
        audio_t.duration = static_cast<uint64_t>(track.frames.size()) * kSamplesPerAacFrame;
    }

    // Chapter samples last.
    const uint64_t video_ms = t.duration * 1000 / fps;
    const std::vector<MuxChapter> chapters = FileChapters(tail.markers, video_ms);
    TrackTiming chapter_t;
    if (!chapters.empty()) chapter_t = WriteChapterSamples(sink, chapters, video_ms);

    const uint64_t mdat_end = sink.Pos();
    if (mdat_end - mdat_start <= UINT32_MAX) {
        const uint32_t size = static_cast<uint32_t>(mdat_end - mdat_start);
        const uint8_t  be[4] = {uint8_t(size >> 24), uint8_t(size >> 16), uint8_t(size >> 8), uint8_t(size)};
        sink.Patch(mdat_start, be, 4);
    } else {
        ByteWriter wide;  // size = 1, then the 64-bit largesize, starting where free was
        wide.WB32(1);
        wide.WriteBytes("mdat", 4);
        wide.WB64(mdat_end - free_start);
        sink.Patch(free_start, wide.Data().data(), wide.Data().size());
    }

    std::vector<AudioMoovParams> audio_moov_params;
    for (size_t i = 0; i < audio_tracks.size(); ++i)
        audio_moov_params.push_back(MakeAudioMoovParams(audio_tracks[i], audio_track_timings[i]));
    ByteWriter moov;
    WriteMoov(moov, Mp4Now(), width, height, entry, t, audio_moov_params,
              chapters.empty() ? nullptr : &chapter_t, chapters, tail.markers.json);
    sink.Write(moov.Data());
    return sink.Finish();
}

bool MuxWriteMp4(const MuxFile& file, const std::vector<uint8_t>& codec_header,
                  uint32_t width, uint32_t height, uint32_t fps,
                  const std::vector<MuxVideoSample>& samples, const MuxReadSample& read,
                  const std::vector<MuxAudioTrack>& audio_tracks, VideoCodec codec,
                  uint32_t last_sample_ticks, MuxPicture picture, const MuxMarkers& markers) {
    if (samples.empty() || !samples.front().is_keyframe)
        die("mux: MuxWriteMp4 called with no AUs, or a range not starting on a keyframe");
    if (!AudioTracksFit(audio_tracks)) return false;  // before any video is written
    size_t i = 0;
    return MuxWriteMp4Stream(
        file, codec_header, width, height, fps,
        [&](MuxVideoSample& sample, std::vector<uint8_t>& bytes) {
            if (i == samples.size()) return MuxPull::kEnd;
            sample = samples[i];
            return read(i++, bytes) ? MuxPull::kSample : MuxPull::kFail;
        },
        [&](MuxTail& tail) {
            tail.audio   = &audio_tracks;
            tail.markers = markers;
            return true;
        },
        codec, last_sample_ticks, picture);
}

bool MuxWriteMp4(const std::wstring& path, const std::vector<uint8_t>& codec_header,
                  uint32_t width, uint32_t height, uint32_t fps, const std::vector<MuxAu>& aus,
                  const std::vector<MuxAudioTrack>& audio_tracks, VideoCodec codec, MuxPicture picture,
                  const MuxMarkers& markers) {
    std::vector<MuxVideoSample> samples;
    samples.reserve(aus.size());
    for (const MuxAu& au : aus) samples.push_back({au.is_keyframe, au.tick_index});
    return MuxWriteMp4(path, codec_header, width, height, fps, samples,
                       MuxReadSample([&](size_t i, std::vector<uint8_t>& out) { out = aus[i].annexb; return true; }),
                       audio_tracks, codec, 1, picture, markers);
}

// --- fragmented write (OBS mp4-mux.c's mp4_flush_fragment / mp4_mux_finalise) --------------------

namespace {

// 8.8.7/8.8.8 flags (OBS mp4-mux-internal.h).
constexpr uint32_t kTfhdBaseDataOffset      = 0x000001;
constexpr uint32_t kTfhdDefaultDuration     = 0x000008;
constexpr uint32_t kTfhdDefaultFlags        = 0x000020;
constexpr uint32_t kTrunDataOffset          = 0x000001;
constexpr uint32_t kTrunSampleDuration      = 0x000100;
constexpr uint32_t kTrunSampleSize          = 0x000200;
constexpr uint32_t kTrunSampleFlags         = 0x000400;
constexpr uint32_t kSampleNonSync           = 0x00010000;
constexpr uint32_t kSampleDependsYes        = 0x01000000;
constexpr uint32_t kSampleDependsNo         = 0x02000000;
constexpr uint32_t kAacFrameSamples         = 1024;  // AacEncoder::kSamplesPerFrame
constexpr uint64_t kPlaceholderBytes        = 16;    // a free box a 64-bit mdat header fits in

void AddDelta(TrackTiming& t, uint32_t delta, uint32_t count = 1) {
    if (!t.deltas.empty() && t.deltas.back().delta == delta) t.deltas.back().count += count;
    else t.deltas.push_back({count, delta});
    t.duration += static_cast<uint64_t>(delta) * count;
}

// Takes a chunked track's newest sample out of its tables; its bytes stay where they are.
void DropLastSample(TrackTiming& t) {
    t.sample_sizes.pop_back();
    t.duration -= t.deltas.back().delta;
    if (--t.deltas.back().count == 0) t.deltas.pop_back();
    if (--t.chunks.back().samples == 0) t.chunks.pop_back();
    if (!t.sync_samples.empty() && t.sync_samples.back() > t.sample_sizes.size()) t.sync_samples.pop_back();
}

}  // namespace

struct Mp4FragmentedWriter::Impl {
    struct PendingVideo {
        uint32_t size = 0;
        uint32_t duration = 0;  // set when the next sample arrives, or by Finish
        bool     keyframe = false;
    };
    struct PendingAudio {
        std::vector<uint32_t> sizes;
        std::vector<uint8_t>  bytes;
    };

    std::unique_ptr<Mp4FileSink> sink;
    VideoEntry                   entry{};
    uint32_t                     width = 0, height = 0, fps = 0;
    VideoCodec                   codec = VideoCodec::H264;
    std::vector<MuxAudioTrack>   audio;  // formats; frames unused
    uint64_t                     placeholder = 0;
    uint32_t                     fragments = 0;
    std::vector<uint64_t>        fragment_ends;  // where each one written ends in the file

    TrackTiming              video;
    std::vector<TrackTiming> audio_t;

    std::vector<PendingVideo> pending_video;
    std::vector<uint8_t>      pending_bytes;
    uint64_t                  pending_ticks = 0;  // durations of the pending samples but the newest
    std::vector<PendingAudio> pending_audio;

    uint64_t             first_tick = 0;
    uint64_t             prev_tick = 0;
    bool                 failed = false;
    bool                 torn = false;  // a failed fragment's bytes are still at the file's end
    bool                 finished = false;
    bool                 has_file = false;
    std::vector<uint8_t> obus;

    void DeleteFile() {
        sink->Discard();
        sink.reset();
        has_file = false;
    }

    void WriteTraf(ByteWriter& w, uint32_t track_id, uint64_t moof_start, uint64_t decode_time,
                   bool is_video, const std::vector<uint32_t>& audio_sizes, std::vector<size_t>& offset_fields) {
        const size_t traf = w.Pos();
        WriteBox(w, 0, "traf");
        const uint32_t tfhd_flags = kTfhdBaseDataOffset | (is_video ? 0 : kTfhdDefaultDuration | kTfhdDefaultFlags);
        WriteFullBox(w, 0, "tfhd", 0, tfhd_flags);
        const size_t tfhd = traf + 8;
        w.WB32(track_id);
        w.WB64(moof_start);  // base_data_offset
        if (!is_video) {
            w.WB32(kAacFrameSamples);  // default_sample_duration
            w.WB32(kSampleDependsNo);  // default_sample_flags
        }
        WriteBoxSize(w, tfhd);

        WriteFullBox(w, 20, "tfdt", 1, 0);
        w.WB64(decode_time);  // baseMediaDecodeTime: the track's duration before this fragment

        const size_t trun = w.Pos();
        const uint32_t trun_flags =
            kTrunDataOffset | kTrunSampleSize | (is_video ? kTrunSampleDuration | kTrunSampleFlags : 0);
        WriteFullBox(w, 0, "trun", 0, trun_flags);
        w.WB32(static_cast<uint32_t>(is_video ? pending_video.size() : audio_sizes.size()));
        offset_fields.push_back(w.Pos());
        w.WB32(0);  // data_offset, patched once the moof's size is known
        if (is_video) {
            for (const PendingVideo& s : pending_video) {
                w.WB32(s.duration);
                w.WB32(s.size);
                w.WB32(s.keyframe ? kSampleDependsNo : kSampleDependsYes | kSampleNonSync);
            }
        } else {
            for (uint32_t size : audio_sizes) w.WB32(size);
        }
        WriteBoxSize(w, trun);
        WriteBoxSize(w, traf);
    }

    // Writes the pending samples as one fragment: moof, then an mdat with the video, then each
    // audio track. Each track's run becomes a chunk of the final moov. Without `with_video`, audio
    // only: the newest video sample's duration isn't known yet.
    bool FlushFragment(bool with_video = true) {
        bool any = with_video && !pending_video.empty();
        for (const PendingAudio& a : pending_audio) any = any || !a.sizes.empty();
        if (!any) return true;
        const bool video_run = with_video && !pending_video.empty();

        const uint64_t moof_start = sink->Pos();
        ByteWriter     moof;
        WriteBox(moof, 0, "moof");
        WriteFullBox(moof, 16, "mfhd", 0, 0);
        moof.WB32(++fragments);  // sequence_number, from 1

        // Each track's run, in mdat order, and the trun field that points at it.
        std::vector<size_t>   offset_fields;
        std::vector<uint64_t> run_offsets;  // from the start of the mdat's data
        uint64_t              data_bytes = 0;
        if (video_run) {
            WriteTraf(moof, 1, moof_start, video.duration, true, {}, offset_fields);
            run_offsets.push_back(data_bytes);
            data_bytes += pending_bytes.size();
        }
        for (size_t i = 0; i < pending_audio.size(); ++i) {
            if (pending_audio[i].sizes.empty()) continue;
            WriteTraf(moof, static_cast<uint32_t>(2 + i), moof_start, audio_t[i].duration, false,
                      pending_audio[i].sizes, offset_fields);
            run_offsets.push_back(data_bytes);
            data_bytes += pending_audio[i].bytes.size();
        }
        const size_t   moof_size  = WriteBoxSize(moof, 0);
        const bool     large      = 8 + data_bytes > UINT32_MAX;
        const uint64_t mdat_hdr   = large ? 16 : 8;
        for (size_t k = 0; k < offset_fields.size(); ++k) {
            moof.Seek(offset_fields[k]);
            moof.WB32(static_cast<uint32_t>(moof_size + mdat_hdr + run_offsets[k]));
        }

        sink->Write(moof.Data());
        ByteWriter mdat;
        if (large) {
            mdat.WB32(1);
            mdat.WriteBytes("mdat", 4);
            mdat.WB64(mdat_hdr + data_bytes);
        } else {
            WriteBox(mdat, static_cast<uint32_t>(mdat_hdr + data_bytes), "mdat");
        }
        sink->Write(mdat.Data());
        const uint64_t data_start = sink->Pos();

        size_t run = 0;
        if (video_run) {
            sink->Write(pending_bytes);
            video.chunks.push_back({data_start + run_offsets[run++], static_cast<uint32_t>(pending_video.size())});
            for (const PendingVideo& s : pending_video) {
                video.sample_sizes.push_back(s.size);
                if (s.keyframe) video.sync_samples.push_back(static_cast<uint32_t>(video.sample_sizes.size()));
                AddDelta(video, s.duration);
            }
        }
        for (size_t i = 0; i < pending_audio.size(); ++i) {
            PendingAudio& a = pending_audio[i];
            if (a.sizes.empty()) continue;
            sink->Write(a.bytes);
            TrackTiming& t = audio_t[i];
            t.chunks.push_back({data_start + run_offsets[run++], static_cast<uint32_t>(a.sizes.size())});
            t.sample_sizes.insert(t.sample_sizes.end(), a.sizes.begin(), a.sizes.end());
            AddDelta(t, kAacFrameSamples, static_cast<uint32_t>(a.sizes.size()));
        }
        if (video_run) {
            pending_video.clear();
            pending_bytes.clear();
            pending_ticks = 0;
        }
        // On the disk before the next fragment starts: a crash, of the engine or of the system,
        // loses at most the fragment being collected.
        if (!sink->Sync()) {
            failed = true;
            torn   = !sink->Truncate(moof_start);  // no torn fragment at the end
            const auto drop = [&](TrackTiming& t) {
                while (!t.chunks.empty() && t.chunks.back().offset >= moof_start) DropLastSample(t);
            };
            drop(video);
            for (TrackTiming& t : audio_t) drop(t);
            --fragments;
            // Its audio stays pending: it may belong before the end Finish cuts to.
        } else {
            fragment_ends.push_back(sink->Pos());
            for (PendingAudio& a : pending_audio) {
                a.sizes.clear();
                a.bytes.clear();
            }
        }
        return !failed;
    }

    // The tick the video on the disk runs to.
    uint64_t EndTick() const { return first_tick + video.duration; }

    // Finish's cut. The file is cut only between fragments, so it stays one that Recover takes
    // whole. False when no video is left.
    bool CutTo(const Cut& cut) {
        const auto newest = [&] { return EndTick() - video.deltas.back().delta; };
        while (!video.sample_sizes.empty() && newest() >= cut.end_tick) DropLastSample(video);
        if (video.sample_sizes.empty()) return false;
        if (EndTick() > cut.end_tick) {  // the last frame is on screen until the end asked for
            const auto held = static_cast<uint32_t>(cut.end_tick - newest());
            video.duration -= video.deltas.back().delta;
            if (--video.deltas.back().count == 0) video.deltas.pop_back();
            AddDelta(video, held);
        }
        for (size_t i = 0; i < audio_t.size() && i < cut.audio_frames.size(); ++i) {
            PendingAudio& p = pending_audio[i];  // empty, unless a write failed
            while (!p.sizes.empty() && audio_t[i].sample_sizes.size() + p.sizes.size() > cut.audio_frames[i]) {
                p.bytes.resize(p.bytes.size() - p.sizes.back());
                p.sizes.pop_back();
            }
            while (audio_t[i].sample_sizes.size() > cut.audio_frames[i]) DropLastSample(audio_t[i]);
        }

        uint64_t last_chunk = video.chunks.back().offset;
        for (const TrackTiming& t : audio_t)
            if (!t.chunks.empty()) last_chunk = (std::max)(last_chunk, t.chunks.back().offset);
        const auto end = std::upper_bound(fragment_ends.begin(), fragment_ends.end(), last_chunk);
        if (end != fragment_ends.end() && *end < sink->Pos()) {
            if (sink->Truncate(*end)) {
                fragment_ends.erase(end + 1, fragment_ends.end());
                fragments = static_cast<uint32_t>(fragment_ends.size());  // the next one's number follows on
            } else {
                Log::Warn("mux: can't take the footage past a clip's end off its file; it stays as unused bytes");
            }
        }
        return true;
    }

    // After the last fragment: the chapter samples, the full moov, and the placeholder turned into
    // the mdat header that covers everything before the moov. False (a write failed) leaves the
    // file fragmented, whole up to its last fragment.
    bool WritePlainTail(const MuxMarkers& markers);
};

Mp4FragmentedWriter::Mp4FragmentedWriter() : impl_(std::make_unique<Impl>()) {}
Mp4FragmentedWriter::~Mp4FragmentedWriter() = default;

bool Mp4FragmentedWriter::Open(const std::wstring& path, const std::vector<uint8_t>& codec_header,
                               uint32_t width, uint32_t height, uint32_t fps, VideoCodec codec,
                               MuxPicture picture, const std::vector<MuxAudioTrack>& audio) {
    Impl& m = *impl_;
    if (m.sink || fps == 0) return false;
    m.entry = MakeVideoEntry(codec_header, width, height, codec, picture);
    if (m.entry.config.empty() || !AudioTracksFit(audio)) return false;
    m.width  = width;
    m.height = height;
    m.fps    = fps;
    m.codec  = codec;
    m.audio  = audio;
    for (MuxAudioTrack& a : m.audio) a.frames.clear();
    m.video.timescale = fps;
    m.video.chunked   = true;
    m.audio_t.assign(m.audio.size(), TrackTiming{});
    for (size_t i = 0; i < m.audio.size(); ++i) {
        m.audio_t[i].timescale = m.audio[i].sample_rate;
        m.audio_t[i].chunked   = true;
    }
    m.pending_audio.assign(m.audio.size(), Impl::PendingAudio{});

    m.sink = std::make_unique<Mp4FileSink>(path);
    if (!m.sink->Ok()) {
        m.sink.reset();
        return false;
    }
    m.sink->KeepOnFailure();
    ByteWriter head;
    WriteFtyp(head, codec, /*fragments=*/true);
    m.placeholder = head.Pos();
    head.WB32(static_cast<uint32_t>(kPlaceholderBytes));
    head.WriteBytes("free", 4);
    head.WB64(0);
    std::vector<AudioMoovParams> params;
    for (size_t i = 0; i < m.audio.size(); ++i) params.push_back(MakeAudioMoovParams(m.audio[i], m.audio_t[i]));
    WriteMoov(head, Mp4Now(), width, height, m.entry, m.video, params, nullptr, {}, {}, /*fragmented=*/true);
    m.sink->Write(head.Data());
    m.sink->Flush();
    if (!m.sink->Ok()) {
        m.DeleteFile();
        return false;
    }
    m.has_file = true;
    return true;
}

bool Mp4FragmentedWriter::AddVideo(const MuxVideoSample& sample, const std::vector<uint8_t>& bytes) {
    Impl& m = *impl_;
    if (!m.sink || m.failed || m.finished) return false;
    const bool first = m.video.sample_sizes.empty() && m.pending_video.empty();
    if (first && !sample.is_keyframe) {
        Log::Error("mux: a recording's first video sample isn't a keyframe");
        m.failed = true;
        return false;
    }
    if (!first) {
        if (sample.tick_index < m.prev_tick || sample.tick_index - m.prev_tick > UINT32_MAX) {
            Log::Error("mux: recording tick %llu can't follow %llu", static_cast<unsigned long long>(sample.tick_index),
                       static_cast<unsigned long long>(m.prev_tick));
            m.failed = true;
            return false;
        }
        const auto delta = static_cast<uint32_t>(sample.tick_index - m.prev_tick);
        m.pending_video.back().duration = delta;
        m.pending_ticks += delta;
        // A fragment a second long, or one GOP when that's shorter: what a crash can lose.
        if (m.pending_ticks >= m.fps || sample.is_keyframe) {
            if (!m.FlushFragment()) return false;
        }
    }
    uint32_t size = 0;
    if (!WriteVideoSample(m.codec, bytes, m.obus,
                          [&](const uint8_t* p, size_t n) { m.pending_bytes.insert(m.pending_bytes.end(), p, p + n); },
                          size)) {
        Log::Error("mux: malformed AV1 OBU in a recording");
        m.failed = true;
        return false;
    }
    m.pending_video.push_back({size, 0, sample.is_keyframe});
    if (first) m.first_tick = sample.tick_index;
    m.prev_tick = sample.tick_index;
    return true;
}

bool Mp4FragmentedWriter::AddAudio(size_t track, const MuxAudioFrame& frame) {
    Impl& m = *impl_;
    if (!m.sink || m.finished || track >= m.pending_audio.size()) return false;
    Impl::PendingAudio& a = m.pending_audio[track];
    a.sizes.push_back(static_cast<uint32_t>(frame.data.size()));
    a.bytes.insert(a.bytes.end(), frame.data.begin(), frame.data.end());
    if (m.failed) return false;  // kept for Finish, whose cut may make room for it
    // Video normally flushes audio along with it; when video stops coming (a stalled capture),
    // audio goes out on its own every couple of seconds instead of piling up.
    const uint64_t pending_samples = static_cast<uint64_t>(a.sizes.size()) * kAacFrameSamples;
    if (pending_samples >= 2ull * m.audio[track].sample_rate) return m.FlushFragment(/*with_video=*/false);
    return true;
}

bool Mp4FragmentedWriter::Finish(uint32_t last_sample_ticks, const MuxMarkers& markers, const Cut& cut) {
    Impl& m = *impl_;
    if (!m.sink || m.finished) return false;
    m.finished = true;
    if (m.video.sample_sizes.empty() && m.pending_video.empty()) {
        m.DeleteFile();  // nothing to play
        return false;
    }
    if (!m.failed) {
        if (!m.pending_video.empty()) m.pending_video.back().duration = last_sample_ticks ? last_sample_ticks : 1;
        m.FlushFragment();
    }
    const bool retry = m.failed;
    if (retry) {
        // Left fragmented as written, unless only video past the cut failed (the disk filled up
        // while a clip was held): the cut makes the room the last audio and the moov need.
        if (m.video.sample_sizes.empty()) {
            m.DeleteFile();  // nothing to play
            return false;
        }
        if (m.torn || m.EndTick() < cut.end_tick) {
            m.sink.reset();
            return false;
        }
        m.sink->Retry();
        m.failed = false;
    }
    if (!m.CutTo(cut)) {
        m.DeleteFile();  // nothing to play
        return false;
    }
    const bool ok = (!retry || m.FlushFragment(/*with_video=*/false)) && m.WritePlainTail(markers);
    m.sink.reset();  // closed either way: nothing holds a file that was left fragmented
    return ok;
}

bool Mp4FragmentedWriter::Impl::WritePlainTail(const MuxMarkers& markers) {
    Impl&          m            = *this;
    Mp4FileSink&   file         = *m.sink;
    const uint64_t fragment_end = file.Pos();
    const uint64_t video_ms     = m.video.duration * 1000 / m.fps;
    const std::vector<MuxChapter> chapters = FileChapters(markers, video_ms);
    TrackTiming chapter_t;
    if (!chapters.empty()) chapter_t = WriteChapterSamples(file, chapters, video_ms);
    const uint64_t data_end = file.Pos();

    // A track that never got a frame isn't in the plain file.
    std::vector<AudioMoovParams> params;
    for (size_t i = 0; i < m.audio.size(); ++i)
        if (!m.audio_t[i].sample_sizes.empty()) params.push_back(MakeAudioMoovParams(m.audio[i], m.audio_t[i]));
    ByteWriter moov;
    WriteMoov(moov, Mp4Now(), m.width, m.height, m.entry, m.video, params, chapters.empty() ? nullptr : &chapter_t,
              chapters, markers.json);
    file.Write(moov.Data());
    // On the disk before the placeholder turns into the mdat that points at it: a power cut
    // between the two must not leave a header promising a moov the disk never got.
    file.Sync();
    if (!file.Ok()) {
        // Out of room for the moov: back to the fragmented file, whole up to its last fragment.
        file.Truncate(fragment_end);
        return false;
    }

    // The placeholder becomes the header of one mdat holding everything up to the moov: the opening
    // moov and every moof inside it are opaque data to a reader of the plain file.
    ByteWriter     hdr;
    const uint64_t size = data_end - m.placeholder;
    if (size > UINT32_MAX) {
        hdr.WB32(1);
        hdr.WriteBytes("mdat", 4);
        hdr.WB64(size);
    } else {
        WriteBox(hdr, static_cast<uint32_t>(size), "mdat");
    }
    file.Patch(m.placeholder, hdr.Data().data(), hdr.Data().size());
    if (!file.Sync()) {
        file.Truncate(fragment_end);  // not two moovs
        return false;
    }
    return true;
}

void Mp4FragmentedWriter::Discard() {
    Impl& m = *impl_;
    if (!m.sink) return;  // never opened, or finished
    m.DeleteFile();
    m.finished = true;
}

bool Mp4FragmentedWriter::HasFile() const { return impl_->has_file; }

uint64_t Mp4FragmentedWriter::FileBytes() const {
    const Impl& m = *impl_;
    if (!m.sink) return 0;
    uint64_t bytes = m.sink->Pos() + m.pending_bytes.size();
    for (const auto& a : m.pending_audio) bytes += a.bytes.size();
    return bytes;
}

uint64_t Mp4FragmentedWriter::VideoTicks() const {
    const Impl& m = *impl_;
    return m.video.duration + m.pending_ticks;
}

uint64_t Mp4FragmentedWriter::DurableTicks() const {
    const Impl& m = *impl_;
    return m.failed ? 0 : m.video.duration;
}

const char* Mp4FragmentedWriter::RecoveryName(Recovery r) {
    switch (r) {
    case Recovery::kRecovered:    return "recovered";
    case Recovery::kAlreadyPlain: return "already_plain";
    case Recovery::kNoVideo:      return "no_video";
    case Recovery::kNotOurs:      return "not_ours";
    case Recovery::kInUse:        return "in_use";
    case Recovery::kMissing:      return "missing";
    case Recovery::kFailed:       return "failed";
    }
    return "?";
}

// --- recovery: an abandoned fragmented recording made plain ---------------------------------------

namespace {

// Big-endian reads from a buffer that fail (and stay failed) past its end.
struct BeReader {
    const uint8_t* p;
    size_t         n;
    size_t         pos = 0;
    bool           ok  = true;
    bool Need(size_t k) {
        if (!ok || k > n - pos) ok = false;
        return ok;
    }
    uint32_t U32() {
        if (!Need(4)) return 0;
        const uint32_t v = (uint32_t{p[pos]} << 24) | (uint32_t{p[pos + 1]} << 16) | (uint32_t{p[pos + 2]} << 8) | p[pos + 3];
        pos += 4;
        return v;
    }
    uint64_t U64() {
        const uint64_t hi = U32();
        return (hi << 32) | U32();
    }
};

// A box header at `pos`, wholly before `end`. Size 0 ("to the end of the file") counts as torn:
// this writer never writes it.
struct BoxHead {
    uint64_t size = 0;
    uint32_t hdr  = 8;
    char     type[4] = {};
    bool Is(const char* t) const { return std::memcmp(type, t, 4) == 0; }
};
bool ReadBoxHead(Mp4FileSink& f, uint64_t pos, uint64_t end, BoxHead& h) {
    uint8_t b[16];
    if (pos > end || end - pos < 8 || !f.ReadAt(pos, b, 8)) return false;
    h.size = (uint64_t{b[0]} << 24) | (uint64_t{b[1]} << 16) | (uint64_t{b[2]} << 8) | b[3];
    std::memcpy(h.type, b + 4, 4);
    h.hdr = 8;
    if (h.size == 1) {
        if (end - pos < 16 || !f.ReadAt(pos + 8, b + 8, 8)) return false;
        h.size = 0;
        for (int i = 8; i < 16; ++i) h.size = (h.size << 8) | b[i];
        h.hdr = 16;
    }
    return h.size >= h.hdr && h.size <= end - pos;
}

// A video sample as FlushFragment wrote it, checked byte by byte: H.264 or HEVC length-prefixed
// NALs with sizes adding up, or AV1 OBUs.
bool VideoSampleWellFormed(VideoCodec codec, const uint8_t* p, size_t n) {
    if (codec == VideoCodec::AV1) return Av1SampleWellFormed(p, n);
    const bool hevc = codec == VideoCodec::HEVC;
    if (n == 0) return false;
    while (n > 0) {
        if (n < 5) return false;
        const uint32_t len = (uint32_t{p[0]} << 24) | (uint32_t{p[1]} << 16) | (uint32_t{p[2]} << 8) | p[3];
        if (len == 0 || len > n - 4) return false;
        const uint8_t nal = p[4];
        if (nal & 0x80) return false;  // forbidden_zero_bit
        // H.264: type 0 is reserved. HEVC: nuh_temporal_id_plus1 0 is forbidden (H.265 §7.4.2.2).
        if (hevc ? len < 2 || (p[5] & 7) == 0 : (nal & 0x1F) == 0) return false;
        p += 4 + len;
        n -= 4 + len;
    }
    return true;
}

constexpr uint64_t kMaxMoofBytes         = 4u << 20;   // ~1 s of samples at 12 bytes each, many times over
constexpr uint64_t kMaxOpeningMoovBytes  = 1u << 20;
constexpr uint64_t kMaxCheckedFragment   = 512u << 20;  // a last fragment read back whole

}  // namespace

Mp4FragmentedWriter::Recovered Mp4FragmentedWriter::Recover(const std::wstring& path, const MuxMarkers& markers) {
    Recovered out;
    const auto result = [&](Recovery r, const char* detail) {
        out.result = r;
        out.detail = detail;
        return out;
    };

    auto sink = std::make_unique<Mp4FileSink>(path, Mp4FileSink::Existing{});
    if (!sink->Ok()) {
        const DiskFile::Problem problem = sink->OpenProblem();
        if (problem == DiskFile::Problem::kMissing) return result(Recovery::kMissing, "no file");
        if (problem == DiskFile::Problem::kInUse) return result(Recovery::kInUse, "open elsewhere");
        return result(Recovery::kFailed, "can't open it");
    }
    Mp4FileSink&   f         = *sink;
    const uint64_t file_size = f.Pos();

    // ftyp, as WriteFtyp writes it for a fragmented file (iso6), then the 16-byte placeholder.
    BoxHead ftyp;
    uint8_t brands[64];
    if (!ReadBoxHead(f, 0, file_size, ftyp) || !ftyp.Is("ftyp") || ftyp.hdr != 8 || ftyp.size > sizeof brands ||
        !f.ReadAt(0, brands, static_cast<size_t>(ftyp.size)))
        return result(Recovery::kNotOurs, "no ftyp");
    bool iso6 = false;
    for (uint64_t i = 16; i + 4 <= ftyp.size; i += 4) iso6 = iso6 || std::memcmp(brands + i, "iso6", 4) == 0;
    if (!iso6) return result(Recovery::kNotOurs, "not a fragmented file");
    const uint64_t placeholder = ftyp.size;
    BoxHead        ph;
    uint8_t        ph_type[8];
    if (!f.ReadAt(placeholder, ph_type, sizeof ph_type)) return result(Recovery::kNotOurs, "no box after ftyp");
    if (std::memcmp(ph_type + 4, "mdat", 4) == 0) {
        // Made plain already, if the moov the mdat ends at is whole and ends the file. Otherwise
        // Finish's patch got to the disk without the moov (the mdat can then run past the end):
        // rebuild as if it were still a placeholder.
        BoxHead moov;
        if (ReadBoxHead(f, placeholder, file_size, ph) &&
            ReadBoxHead(f, placeholder + ph.size, file_size, moov) && moov.Is("moov") &&
            placeholder + ph.size + moov.size == file_size)
            return result(Recovery::kAlreadyPlain, "plain");
    } else if (!ReadBoxHead(f, placeholder, file_size, ph) || !ph.Is("free") || ph.size != kPlaceholderBytes ||
               ph.hdr != 8) {
        return result(Recovery::kNotOurs, "no placeholder");
    }

    // The opening moov: every track's format.
    const uint64_t moov_pos = placeholder + kPlaceholderBytes;
    BoxHead        moov;
    if (!ReadBoxHead(f, moov_pos, file_size, moov) || !moov.Is("moov") || moov.size > kMaxOpeningMoovBytes)
        return result(Recovery::kNotOurs, "no opening moov");
    std::vector<uint8_t> moov_bytes(static_cast<size_t>(moov.size - moov.hdr));
    if (!f.ReadAt(moov_pos + moov.hdr, moov_bytes.data(), moov_bytes.size()))
        return result(Recovery::kFailed, "can't read the moov");
    MoovFormats formats;
    std::string why;
    if (!ParseMoovFormats(moov_bytes.data(), moov_bytes.size(), formats, &why) || !formats.fragmented ||
        !AudioTracksFit(formats.audio))
        return result(Recovery::kNotOurs, "opening moov isn't a recording's");
    const size_t   tracks = 1 + formats.audio.size();

    // Each fragment: a moof (mfhd, a traf per track that has samples) and its mdat.
    struct Run {
        size_t                track = 0;  // 0 video, 1.. audio
        uint64_t              offset = 0;
        std::vector<uint32_t> sizes;
        std::vector<uint32_t> durations;  // video
        std::vector<bool>     keyframes;  // video
    };
    std::vector<TrackTiming> timing(tracks);
    timing[0].timescale = formats.video_timescale;
    for (size_t i = 1; i < tracks; ++i) timing[i].timescale = formats.audio[i - 1].sample_rate;
    for (TrackTiming& t : timing) t.chunked = true;
    const auto commit = [&](const std::vector<Run>& runs) {
        for (const Run& run : runs) {
            TrackTiming& t = timing[run.track];
            t.chunks.push_back({run.offset, static_cast<uint32_t>(run.sizes.size())});
            for (size_t k = 0; k < run.sizes.size(); ++k) {
                t.sample_sizes.push_back(run.sizes[k]);
                if (run.track != 0) continue;
                if (run.keyframes[k]) t.sync_samples.push_back(static_cast<uint32_t>(t.sample_sizes.size()));
                AddDelta(t, run.durations[k]);
            }
            if (run.track != 0) AddDelta(t, kAacFrameSamples, static_cast<uint32_t>(run.sizes.size()));
        }
    };

    // A fragment goes into `timing` once the next one is found whole; the last is checked first.
    std::vector<uint64_t> decoded(tracks, 0);  // each track's duration through the fragments walked
    std::vector<Run>      last_runs;
    uint64_t              last_data = 0, last_end = 0;  // the last whole fragment's mdat payload
    uint64_t              kept_end  = moov_pos + moov.size;  // after the fragments before it
    uint32_t              fragments = 0;
    std::vector<uint8_t>  moof_bytes;
    uint64_t              pos = kept_end;
    while (pos < file_size) {
        BoxHead head;
        if (!ReadBoxHead(f, pos, file_size, head) || !head.Is("moof") || head.hdr != 8 || head.size > kMaxMoofBytes)
            break;
        moof_bytes.resize(static_cast<size_t>(head.size - head.hdr));
        if (!f.ReadAt(pos + head.hdr, moof_bytes.data(), moof_bytes.size())) break;
        const uint64_t moof_start = pos;
        const uint64_t mdat_pos   = pos + head.size;
        BoxHead        mdat;
        if (!ReadBoxHead(f, mdat_pos, file_size, mdat) || !mdat.Is("mdat")) break;
        const uint64_t data_start = mdat_pos + mdat.hdr;
        const uint64_t data_end   = mdat_pos + mdat.size;

        std::vector<Run>  runs;
        std::vector<bool> seen(tracks, false);
        bool              good = true, have_mfhd = false;
        BeReader          r{moof_bytes.data(), moof_bytes.size()};
        while (good && r.pos < r.n) {
            const size_t   box_start = r.pos;
            const uint32_t size      = r.U32();
            const uint32_t type      = r.U32();
            if (!r.ok || size < 8 || size > r.n - box_start) {
                good = false;
                break;
            }
            const size_t box_end = box_start + size;
            BeReader     b{moof_bytes.data(), box_end, r.pos};
            if (type == 0x6D666864) {  // mfhd
                b.U32();               // version, flags
                good = !have_mfhd && b.U32() == fragments + 1 && b.ok && b.pos == box_end;
                have_mfhd = true;
            } else if (type == 0x74726166) {  // traf: tfhd, tfdt, trun, as WriteTraf writes them
                const size_t   tfhd     = b.pos;
                const uint32_t tfhd_len = b.U32(), tfhd_type = b.U32(), tfhd_flags = b.U32() & 0xFFFFFF;
                const uint32_t track_id = b.U32();
                if (!b.ok || tfhd_type != 0x74666864 || track_id < 1 || track_id > tracks || seen[track_id - 1]) {
                    good = false;
                    break;
                }
                Run run;
                run.track       = track_id - 1;
                seen[run.track] = true;
                const bool     video     = run.track == 0;
                const uint32_t want_tfhd = kTfhdBaseDataOffset | (video ? 0 : kTfhdDefaultDuration | kTfhdDefaultFlags);
                if (tfhd_flags != want_tfhd || b.U64() != moof_start ||
                    (!video && (b.U32() != kAacFrameSamples || b.U32() != kSampleDependsNo)) || !b.ok ||
                    b.pos != tfhd + tfhd_len) {
                    good = false;
                    break;
                }
                const uint32_t tfdt_len = b.U32(), tfdt_type = b.U32(), tfdt_vf = b.U32();
                if (!b.ok || tfdt_len != 20 || tfdt_type != 0x74666474 || tfdt_vf != 0x01000000 ||
                    b.U64() != decoded[run.track]) {
                    good = false;
                    break;
                }
                const size_t   trun     = b.pos;
                const uint32_t trun_len = b.U32(), trun_type = b.U32(), trun_flags = b.U32() & 0xFFFFFF;
                const uint32_t count = b.U32(), data_offset = b.U32();
                const uint32_t want_trun =
                    kTrunDataOffset | kTrunSampleSize | (video ? kTrunSampleDuration | kTrunSampleFlags : 0);
                const size_t per = video ? 12 : 4;
                if (!b.ok || trun_type != 0x7472756E || trun_flags != want_trun || count == 0 ||
                    count > (box_end - b.pos) / per || trun_len != 20 + count * per) {
                    good = false;
                    break;
                }
                uint64_t bytes = 0, ticks = 0;
                for (uint32_t k = 0; k < count && good; ++k) {
                    if (video) {
                        const uint32_t duration = b.U32(), sample = b.U32(), flags = b.U32();
                        good = duration != 0;
                        run.durations.push_back(duration);
                        run.sizes.push_back(sample);
                        run.keyframes.push_back(!(flags & kSampleNonSync));
                        ticks += duration;
                    } else {
                        run.sizes.push_back(b.U32());
                        ticks += kAacFrameSamples;
                    }
                    bytes += run.sizes.back();
                }
                run.offset = moof_start + data_offset;
                good = good && b.ok && b.pos == trun + trun_len && b.pos == box_end && run.offset >= data_start &&
                       run.offset <= data_end && bytes <= data_end - run.offset &&
                       // the recording's first video sample is a keyframe
                       (!video || decoded[0] != 0 || run.keyframes.front());
                if (!good) break;
                decoded[run.track] += ticks;
                runs.push_back(std::move(run));
            }
            r.pos = box_end;
        }
        if (!good || !r.ok || !have_mfhd || runs.empty()) break;

        // The fragment before this one is whole: it stays.
        commit(last_runs);
        if (!last_runs.empty()) kept_end = last_end;
        last_runs = std::move(runs);
        last_data = data_start;
        last_end  = data_end;
        ++fragments;
        pos = data_end;
    }

    // The last whole fragment was the one being written when it stopped: after a power cut its
    // boxes can be whole over data that never reached the disk. Its samples are read back.
    if (!last_runs.empty()) {
        bool sound = last_end - last_data <= kMaxCheckedFragment;
        std::vector<uint8_t> data;
        if (sound) {
            data.resize(static_cast<size_t>(last_end - last_data));
            sound = f.ReadAt(last_data, data.data(), data.size());
        }
        for (const Run& run : last_runs) {
            uint64_t at = run.offset - last_data;
            for (size_t k = 0; k < run.sizes.size() && sound; ++k) {
                const uint8_t* p = data.data() + at;
                const uint32_t n = run.sizes[k];
                sound = run.track == 0 ? VideoSampleWellFormed(formats.codec, p, n)
                                       : n > 0 && std::any_of(p, p + n, [](uint8_t c) { return c != 0; });
                at += n;
            }
        }
        if (sound) {
            commit(last_runs);
            kept_end = last_end;
        } else {
            --fragments;
        }
    }

    if (timing[0].sample_sizes.empty()) {
        sink.reset();
        if (!RemoveFile(path)) return result(Recovery::kFailed, "no video, and can't delete it");
        return result(Recovery::kNoVideo, "no whole video fragment");
    }

    out.cut_bytes = file_size - kept_end;
    Impl m;
    m.entry       = EntryFor(formats.codec, formats.video_config, formats.picture);
    m.width       = formats.width;
    m.height      = formats.height;
    m.fps         = formats.video_timescale;
    m.codec       = formats.codec;
    m.audio       = formats.audio;
    m.placeholder = placeholder;
    m.fragments   = fragments;
    m.video       = std::move(timing[0]);
    m.audio_t.assign(std::make_move_iterator(timing.begin() + 1), std::make_move_iterator(timing.end()));
    m.sink = std::move(sink);
    if (!m.sink->Truncate(kept_end)) return result(Recovery::kFailed, "can't cut the torn end");
    if (!m.WritePlainTail(markers)) return result(Recovery::kFailed, "can't write the moov");
    out.video_ms = m.video.duration * 1000 / m.fps;
    return result(Recovery::kRecovered, "made plain");
}

}  // namespace ombra
