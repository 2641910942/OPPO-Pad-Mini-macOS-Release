// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// A sample whose pictures are all hidden (AV1 and VP9: show_frame 0, a reference for later pictures). AVFoundation gives VideoToolbox
// whole temporal units, which always show a picture. ffmpeg (mpv, IINA) gives every picture in a sample of its own and wants a picture
// back for each: a later show_existing_frame it answers itself, with the picture it was given for the hidden one. The device decodes a hidden
// picture and returns an empty buffer. So the bitstream's own request to show it goes behind it into the same sample (AV1: a frame header with
// show_existing_frame, VP9: the same as a second frame of a superframe), and the device returns the picture.
// AV1 bitstream specification 5.3, 5.5, 5.9.2, 7.20, 7.21; VP9 bitstream specification 6.2, 7.2, 8.10, Annex B.
#pragma once
#include <stdint.h>
#include <string.h>

namespace vthidden {

constexpr uint32_t MaxExtra = 48;   // what withShow adds at most

struct Bits {   // big endian; past the end 0, and `over`
    const uint8_t *p;
    uint64_t left;       // in bits
    unsigned at = 0;
    bool over = false;
    Bits(const uint8_t *bytes, uint32_t size) : p(bytes), left(uint64_t(size) * 8) {}
    uint32_t get(unsigned n) {
        uint32_t v = 0;
        for (; n; --n) {
            if (!left) { over = true; v <<= 1; continue; }
            v = v << 1 | ((uint32_t(*p) >> (7 - at)) & 1);
            --left;
            if (++at == 8) { at = 0; ++p; }
        }
        return v;
    }
    bool flag() { return get(1) != 0; }
    void uvlc() {
        unsigned zeros = 0;
        while (!over && zeros < 32 && !flag()) ++zeros;
        if (zeros && zeros < 32) get(zeros);
    }
};

struct BitWriter {
    uint8_t bytes[16] = {};
    unsigned count = 0;
    void put(uint32_t v, unsigned n) {
        while (n--) {
            if (count < sizeof bytes * 8 && ((v >> n) & 1)) bytes[count / 8] = uint8_t(bytes[count / 8] | 0x80u >> (count % 8));
            ++count;
        }
    }
};

// What of an AV1 sequence header is needed to read a frame header up to refresh_frame_flags.
struct Av1Sequence {
    bool known = false, reduced = false, frameTimes = false, model = false, frameIds = false;
    uint8_t screenTools = 2, integerMv = 2, orderHintBits = 0;   // 2: each frame says it
    uint8_t idBits = 0, removalBits = 0, presentationBits = 0, points = 1;
    uint16_t pointIdc[32] = {};
    bool pointModel[32] = {};
};

inline bool av1Sequence(const uint8_t *p, uint32_t size, Av1Sequence &out) {
    Bits b(p, size);
    Av1Sequence s;
    b.get(3);   // seq_profile
    b.flag();   // still_picture
    s.reduced = b.flag();
    if (s.reduced) {
        b.get(5);
    } else {
        unsigned delayBits = 0;
        if (b.flag()) {   // timing_info
            b.get(32); b.get(32);
            const bool equal = b.flag();
            if (equal) b.uvlc();
            s.model = b.flag();
            if (s.model) {
                delayBits = b.get(5) + 1;
                b.get(32);
                s.removalBits = uint8_t(b.get(5) + 1);
                s.presentationBits = uint8_t(b.get(5) + 1);
                s.frameTimes = !equal;
            }
        }
        const bool displayDelay = b.flag();
        s.points = uint8_t(b.get(5) + 1);
        for (unsigned i = 0; i < s.points; ++i) {
            s.pointIdc[i] = uint16_t(b.get(12));
            if (b.get(5) > 7) b.flag();   // seq_level_idx, seq_tier
            if (s.model && (s.pointModel[i] = b.flag())) { b.get(delayBits); b.get(delayBits); b.flag(); }
            if (displayDelay && b.flag()) b.get(4);
        }
    }
    const unsigned widthBits = b.get(4) + 1, heightBits = b.get(4) + 1;
    b.get(widthBits); b.get(heightBits);
    if (!s.reduced && (s.frameIds = b.flag())) {
        const unsigned delta = b.get(4) + 2;
        s.idBits = uint8_t(b.get(3) + delta + 1);
    }
    b.get(3);   // use_128x128_superblock, enable_filter_intra, enable_intra_edge_filter
    if (!s.reduced) {
        b.get(4);   // interintra, masked, warped, dual filter
        const bool orderHint = b.flag();
        if (orderHint) b.get(2);
        s.screenTools = b.flag() ? 2 : uint8_t(b.get(1));
        s.integerMv = s.screenTools ? (b.flag() ? 2 : uint8_t(b.get(1))) : 2;
        if (orderHint) s.orderHintBits = uint8_t(b.get(3) + 1);
    }
    if (b.over || s.idBits > 16) return false;
    s.known = true;
    out = s;
    return true;
}

// What a sample is to the player.
enum class Sample : uint8_t {
    Shows,      // a picture comes out of it, or it cannot be read: given to the device as it is
    CanShow,    // hidden, and withShow makes the device return it
    Blank,      // hidden, and withShow has no way to show it: the player gets a pixel buffer without a new picture. The stream does not show it
                // later either, except for the two cases named where this is chosen
};

struct Plan {
    Sample kind = Sample::Shows;
    uint8_t show[16] = {};    // AV1: the frame header's payload; VP9: the frame
    uint8_t showSize = 0;
    uint32_t openObu = 0;     // AV1: the last OBU has no size of its own (it goes to the end of the sample); where it starts
    bool open = false;
    uint32_t frames = 0, framesSize = 0;   // VP9: the frames there are and their bytes without the index
    uint32_t sizes[8] = {};
};

struct FrameHead { bool read = false, shown = false, showable = false, keyframe = false; uint8_t refresh = 0; uint32_t id = 0; };

inline FrameHead av1Frame(const uint8_t *p, uint32_t size, const Av1Sequence &s, unsigned temporal, unsigned spatial) {
    FrameHead f;
    Bits b(p, size);
    if (s.reduced || b.flag()) { f.read = f.shown = true; return f; }   // a still picture; show_existing_frame
    const unsigned type = b.get(2);   // 0 key, 1 inter, 2 intra only, 3 switch
    f.shown = b.flag();
    f.read = !b.over;
    if (f.shown || b.over) return f;
    f.keyframe = type == 0;
    f.showable = b.flag();
    const bool resilient = type == 3 || b.flag();
    b.flag();   // disable_cdf_update
    const bool screen = s.screenTools == 2 ? b.flag() : s.screenTools != 0;
    if (screen && s.integerMv == 2) b.flag();
    if (s.frameIds) f.id = b.get(s.idBits);
    if (type != 3) b.flag();   // frame_size_override_flag
    b.get(s.orderHintBits);
    if (type == 1 && !resilient) b.get(3);   // primary_ref_frame
    if (s.model && b.flag()) {
        for (unsigned i = 0; i < s.points; ++i) {
            if (!s.pointModel[i]) continue;
            const unsigned idc = s.pointIdc[i];
            if (!idc || ((idc >> temporal & 1) && (idc >> (spatial + 8) & 1))) b.get(s.removalBits);
        }
    }
    f.refresh = type == 3 ? 0xff : uint8_t(b.get(8));
    f.read = !b.over;
    return f;
}

inline uint8_t lowestSlot(uint8_t refresh) {
    uint8_t i = 0;
    while (i < 7 && !(refresh >> i & 1)) ++i;
    return i;
}

// `s` takes the sample's own sequence header, if it brings one.
inline Plan av1Plan(const uint8_t *sample, uint32_t size, Av1Sequence &s) {
    Plan plan;
    bool hidden = false;
    FrameHead last;
    for (uint32_t at = 0; at < size;) {
        const uint32_t start = at;
        const uint8_t head = sample[at++];
        const unsigned type = head >> 3 & 15;
        unsigned temporal = 0, spatial = 0;
        if (head & 0x80) return Plan();
        if (head & 4) {
            if (at >= size) return Plan();
            temporal = sample[at] >> 5; spatial = sample[at] >> 3 & 3;
            ++at;
        }
        uint32_t bytes = size - at;
        plan.open = !(head & 2);
        plan.openObu = start;
        if (head & 2) {
            uint64_t v = 0;
            unsigned i = 0;
            for (;; ++i) {
                if (i == 8 || at >= size) return Plan();
                const uint8_t c = sample[at++];
                v |= uint64_t(c & 0x7f) << (7 * i);
                if (!(c & 0x80)) break;
            }
            if (v > size - at) return Plan();
            bytes = uint32_t(v);
        }
        if (type == 1) av1Sequence(sample + at, bytes, s);
        if (type == 3 || type == 6) {
            if (!s.known) return Plan();
            const FrameHead f = av1Frame(sample + at, bytes, s, temporal, spatial);
            if (!f.read || f.shown) return Plan();
            hidden = true;
            last = f;
        }
        at += bytes;
    }
    if (!hidden) return Plan();
    // A key frame shown this way is loaded into all eight slots (7.21), and the pictures after it would have lost their references. A stream that
    // does show it later (a forward key frame, which no encoder writes unless told to) is not repaired by this: the player answers that request by
    // itself and the device never learns of it, so its pictures after that may be wrong until the next key frame.
    if (last.keyframe || !last.showable || !last.refresh) { plan.kind = Sample::Blank; return plan; }
    BitWriter w;
    w.put(1, 1);
    w.put(lowestSlot(last.refresh), 3);
    if (s.frameTimes) w.put(0, s.presentationBits);
    if (s.frameIds) w.put(last.id, s.idBits);
    w.put(1, 1);   // trailing_bits
    plan.showSize = uint8_t((w.count + 7) / 8);
    memcpy(plan.show, w.bytes, plan.showSize);
    plan.kind = Sample::CanShow;
    return plan;
}

inline FrameHead vp9Frame(const uint8_t *p, uint32_t size, unsigned &profile) {
    FrameHead f;
    Bits b(p, size);
    if (b.get(2) != 2) return f;
    profile = b.get(1);
    profile |= b.get(1) << 1;
    if (profile == 3) b.flag();
    if (b.flag()) { f.read = !b.over; f.shown = true; return f; }
    f.keyframe = !b.flag();
    f.shown = b.flag();
    const bool resilient = b.flag();
    f.showable = true;
    if (f.keyframe) {
        f.refresh = 0xff;
    } else {
        const bool intra = !f.shown && b.flag();
        if (!resilient) b.get(2);
        if (intra) {
            b.get(24);
            if (profile) {
                if (profile >= 2) b.flag();
                const bool rgb = b.get(3) == 7;
                if (!rgb) b.flag();
                if (profile & 1) b.get(rgb ? 1 : 3);
            }
        }
        f.refresh = uint8_t(b.get(8));
    }
    f.read = !b.over;
    return f;
}

inline Plan vp9Plan(const uint8_t *sample, uint32_t size) {
    Plan plan;
    if (!size) return plan;
    plan.frames = 1;
    plan.framesSize = plan.sizes[0] = size;
    const uint8_t mark = sample[size - 1];
    if ((mark & 0xe0) == 0xc0) {
        const uint32_t each = (mark >> 3 & 3) + 1, frames = (mark & 7) + 1u, index = 2 + each * frames;
        if (size >= index && sample[size - index] == mark) {
            uint64_t sum = 0;
            for (uint32_t i = 0; i < frames; ++i) {
                uint32_t v = 0;
                for (uint32_t k = 0; k < each; ++k) v |= uint32_t(sample[size - index + 1 + i * each + k]) << (8 * k);
                plan.sizes[i] = v;
                sum += v;
            }
            if (sum > size - index) return Plan();
            plan.frames = frames;
            plan.framesSize = uint32_t(sum);
        }
    }
    unsigned profile = 0;
    FrameHead last;
    uint32_t at = 0;
    for (uint32_t i = 0; i < plan.frames; at += plan.sizes[i++]) {
        if (!plan.sizes[i]) return Plan();
        const FrameHead f = vp9Frame(sample + at, plan.sizes[i], profile);
        if (!f.read || f.shown) return Plan();
        last = f;
    }
    // A superframe holds eight frames at most (Annex B.2): after eight hidden ones there is no room for a request.
    if (!last.refresh || plan.frames == 8) { plan.kind = Sample::Blank; return plan; }
    BitWriter w;
    w.put(2, 2);
    w.put(profile & 1, 1);
    w.put(profile >> 1, 1);
    if (profile == 3) w.put(0, 1);
    w.put(1, 1);
    w.put(lowestSlot(last.refresh), 3);
    plan.showSize = uint8_t((w.count + 7) / 8);
    memcpy(plan.show, w.bytes, plan.showSize);
    plan.kind = Sample::CanShow;
    return plan;
}

inline void le32(uint8_t *p, uint32_t v) { for (unsigned i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i)); }

// The sample with the request behind it, in `to` (size + MaxExtra bytes). Returns its size. A sample of any other kind as it is.
inline uint32_t withShow(uint8_t *to, const uint8_t *sample, uint32_t size, const Plan &plan, bool av1) {
    if (!size) return 0;
    if (plan.kind != Sample::CanShow) { memcpy(to, sample, size); return size; }
    uint32_t n = 0;
    if (av1) {
        if (plan.open) {   // it gets a size now that something comes after it
            const uint32_t head = plan.openObu + ((sample[plan.openObu] & 4) ? 2 : 1);
            memcpy(to, sample, head);
            to[plan.openObu] = uint8_t(to[plan.openObu] | 2);
            n = head;
            uint32_t v = size - head;
            do { to[n++] = uint8_t((v & 0x7f) | (v > 0x7f ? 0x80 : 0)); v >>= 7; } while (v);
            memcpy(to + n, sample + head, size - head);
            n += size - head;
        } else {
            memcpy(to, sample, size);
            n = size;
        }
        to[n++] = 3 << 3 | 2;   // OBU_FRAME_HEADER with a size
        to[n++] = plan.showSize;
        memcpy(to + n, plan.show, plan.showSize);
        return n + plan.showSize;
    }
    memcpy(to, sample, plan.framesSize);
    n = plan.framesSize;
    memcpy(to + n, plan.show, plan.showSize);
    n += plan.showSize;
    const uint8_t mark = uint8_t(0xc0 | 3 << 3 | plan.frames);   // sizes of 4 bytes, one frame more than there were
    to[n++] = mark;
    for (uint32_t i = 0; i < plan.frames; ++i, n += 4) le32(to + n, plan.sizes[i]);
    le32(to + n, plan.showSize);
    n += 4;
    to[n++] = mark;
    return n;
}

}  // namespace vthidden
