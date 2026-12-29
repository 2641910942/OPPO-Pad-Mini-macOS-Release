// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
//
// The wire format of VideoToolbox's paravirtualization messages (VtHost.cpp), as iPadOS 27 / macOS 27 VideoToolbox writes
// and reads them (VTParavirtualizationCreateMessageAndByteStream, VTParavirtualizationMessageAppend*/Get*), recorded both ways
// by a loopback of its own guest and host halves. Big endian throughout.
//   A message: top-level FigAtoms (32-bit size, FourCC type, body). The first is 'vtpv', 48 bytes: the message type, flags
//   (1 a guest's request, 4 the host's reply, 2 the host's request, 8 the guest's reply, 0 one way, 0x10 a piece with more to
//   come: VtPieces.h), the guest UUID (16 bytes, the session), the request ID (8 bytes) and 8 reserved. Each parameter is a
//   'para' atom: a key FourCC (",cod", ",err"...), a type FourCC and the value: "=s32" "=u32" "=s64" "=uui" (16 bytes) "=dat"
//   (bytes) "=pls" (a binary property list) "=fds" (a video format description as a big-endian QuickTime ImageDescription) "=sbf" (a sample buffer, atoms).
//   A property list is bplist00 (CFPropertyListCreateData, kCFPropertyListBinaryFormat_v1_0).
#pragma once
#include <stdint.h>
#include <string.h>

namespace vtwire {

constexpr uint32_t cc(const char (&s)[5]) {
    return uint32_t(uint8_t(s[0])) << 24 | uint32_t(uint8_t(s[1])) << 16 | uint32_t(uint8_t(s[2])) << 8 | uint8_t(s[3]);
}
inline uint32_t be16(const uint8_t *p) { return uint32_t(p[0]) << 8 | p[1]; }
inline uint32_t be32(const uint8_t *p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
inline uint64_t be64(const uint8_t *p) { return uint64_t(be32(p)) << 32 | be32(p + 4); }
inline void put32(uint8_t *p, uint32_t v) { p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v); }
inline void put64(uint8_t *p, uint64_t v) { put32(p, uint32_t(v >> 32)); put32(p + 4, uint32_t(v)); }

enum : uint32_t { FlagRequest = 1, FlagHostRequest = 2, FlagReply = 4, FlagGuestReply = 8, FlagMore = 0x10 };
constexpr uint32_t HeaderBytes = 48;

struct Atom {
    uint32_t type = 0;
    const uint8_t *body = nullptr;
    uint32_t size = 0;
};

// The atoms of [at, end), one at a time: false at the end or at a malformed one.
inline bool next(const uint8_t *&at, const uint8_t *end, Atom &atom) {
    if (end - at < 8) return false;
    const uint32_t size = be32(at);
    if (size < 8 || size > uint64_t(end - at)) return false;
    atom.type = be32(at + 4);
    atom.body = at + 8;
    atom.size = size - 8;
    at += size;
    return true;
}

// The first atom of `type` directly in [body, body + size).
inline bool find(const uint8_t *body, uint32_t size, uint32_t type, Atom &out) {
    const uint8_t *at = body, *end = body + size;
    Atom atom;
    while (next(at, end, atom))
        if (atom.type == type) { out = atom; return true; }
    return false;
}

struct Header {
    uint32_t type = 0, flags = 0;
    uint8_t uuid[16] = {};
    uint64_t request = 0;
};

inline bool header(const uint8_t *message, uint32_t size, Header &h) {
    if (size < HeaderBytes || be32(message) != HeaderBytes || be32(message + 4) != cc("vtpv")) return false;
    h.type = be32(message + 8);
    h.flags = be32(message + 12);
    memcpy(h.uuid, message + 16, 16);
    h.request = be64(message + 32);
    return true;
}

struct Param {
    uint32_t type = 0;
    const uint8_t *value = nullptr;
    uint32_t size = 0;
};

// The parameter of `key` of a message.
inline bool param(const uint8_t *message, uint32_t size, uint32_t key, Param &out) {
    const uint8_t *at = message, *end = message + size;
    Atom atom;
    while (next(at, end, atom)) {
        if (atom.type != cc("para") || atom.size < 8 || be32(atom.body) != key) continue;
        out.type = be32(atom.body + 4);
        out.value = atom.body + 8;
        out.size = atom.size - 8;
        return true;
    }
    return false;
}

inline bool paramS64(const uint8_t *m, uint32_t n, uint32_t key, int64_t &v) {
    Param p;
    if (!param(m, n, key, p) || p.type != cc("=s64") || p.size < 8) return false;
    v = int64_t(be64(p.value));
    return true;
}
inline bool paramS32(const uint8_t *m, uint32_t n, uint32_t key, int32_t &v) {
    Param p;
    if (!param(m, n, key, p) || (p.type != cc("=s32") && p.type != cc("=u32")) || p.size < 4) return false;
    v = int32_t(be32(p.value));
    return true;
}

// Bounds-checked, pure-integer reader for Apple binary property lists (bplist00).
// Kernel code builds with -mgeneral-regs-only, so IEEE 754 float32/float64 objects
// are converted to scaled int64_t with integer arithmetic only.
struct BplistView {
    const uint8_t *p = nullptr;
    uint32_t bodyEnd = 0;
    uint32_t offsetSize = 0, refSize = 0;
    uint64_t objects = 0, top = 0, table = 0;

    bool init(const uint8_t *data, uint32_t n) {
        if (!data || n < 40 || memcmp(data, "bplist00", 8) != 0) return false;
        const uint8_t *trailer = data + n - 32;
        offsetSize = trailer[6];
        refSize = trailer[7];
        objects = be64(trailer + 8);
        top = be64(trailer + 16);
        table = be64(trailer + 24);
        bodyEnd = n - 32;
        if (!offsetSize || offsetSize > 8 || !refSize || refSize > 8) return false;
        if (!objects || top >= objects) return false;
        if (table < 8 || table > bodyEnd) return false;
        if (objects > (bodyEnd - table) / offsetSize) return false;
        p = data;
        return true;
    }

    bool readBe(uint64_t at, uint32_t size, uint64_t &out) const {
        if (!size || size > 8 || at > bodyEnd || size > bodyEnd - at) return false;
        uint64_t v = 0;
        for (uint32_t i = 0; i < size; ++i) v = (v << 8) | p[at + i];
        out = v;
        return true;
    }

    bool objectOffset(uint64_t idx, uint64_t &off) const {
        if (idx >= objects) return false;
        if (!readBe(table + idx * offsetSize, offsetSize, off)) return false;
        return off >= 8 && off < bodyEnd;
    }

    bool readCount(uint64_t off, uint64_t &count, uint64_t &payload) const {
        if (off >= bodyEnd) return false;
        uint64_t low = p[off] & 0x0fu;
        uint64_t at = off + 1;
        if (low == 0x0fu) {
            if (at >= bodyEnd || (p[at] & 0xf0u) != 0x10u) return false;
            const uint32_t sz = 1u << (p[at] & 0x0fu);
            if (sz > 8 || !readBe(at + 1, sz, low)) return false;
            at += 1 + sz;
        }
        if (at > bodyEnd) return false;
        count = low;
        payload = at;
        return true;
    }

    bool readString(uint64_t idx, char *out, uint32_t outSize) const {
        uint64_t off = 0, len = 0, at = 0;
        if (!out || !outSize || !objectOffset(idx, off)) return false;
        if ((p[off] & 0xf0u) != 0x50u) return false;
        if (!readCount(off, len, at)) return false;
        if (len > bodyEnd - at || len >= outSize) return false;
        memcpy(out, p + at, len);
        out[len] = 0;
        return true;
    }

    // A data object of exactly `size` bytes.
    bool readData(uint64_t idx, uint8_t *out, uint32_t size) const {
        uint64_t off = 0, len = 0, at = 0;
        if (!out || !objectOffset(idx, off) || (p[off] & 0xf0u) != 0x40u || !readCount(off, len, at)) return false;
        if (len != size || len > bodyEnd - at) return false;
        memcpy(out, p + at, size);
        return true;
    }

    static bool ieee64ToScaledInt(uint64_t bits, uint64_t scaleNum, int64_t &out) {
        const bool neg = (bits >> 63) != 0;
        const int32_t expRaw = int32_t((bits >> 52) & 0x7ffu);
        const uint64_t frac = bits & 0x000fffffffffffffull;
        if (expRaw == 0x7ff) return false;   // NaN / Inf
        if (expRaw == 0 && frac == 0) { out = 0; return true; }
        const int32_t shift = (expRaw == 0 ? 1 : expRaw) - 1023 - 52;
        const uint64_t mant = (expRaw == 0 ? 0ull : (1ull << 52)) | frac;
        unsigned __int128 val = (unsigned __int128)mant * (unsigned __int128)scaleNum;
        if (shift >= 0) {
            if (shift >= 63) return false;
            if (val > ((unsigned __int128)0x7fffffffffffffffull >> shift)) return false;
            val <<= shift;
        } else {
            const int32_t rshift = -shift;
            if (rshift >= 128) {
                val = 0;
            } else {
                const unsigned __int128 half = (unsigned __int128)1 << (rshift - 1);
                val = (val + half) >> rshift;
            }
        }
        if (val > 0x7fffffffffffffffull) return false;
        out = neg ? -int64_t(val) : int64_t(val);
        return true;
    }

    static bool ieee32ToScaledInt(uint32_t bits, uint64_t scaleNum, int64_t &out) {
        const uint64_t sign = uint64_t(bits >> 31) << 63;
        const uint32_t exp = (bits >> 23) & 0xffu;
        const uint32_t frac = bits & 0x7fffffu;
        if (exp == 0xff) return false;
        if (exp == 0) { out = 0; return true; }
        const uint64_t d = sign | (uint64_t(exp - 127 + 1023) << 52) | (uint64_t(frac) << 29);
        return ieee64ToScaledInt(d, scaleNum, out);
    }

    bool readScaledNumber(uint64_t idx, uint64_t scaleNum, int64_t &out) const {
        uint64_t off = 0;
        if (!objectOffset(idx, off)) return false;
        const uint8_t m = p[off];
        if (m == 0x08) { out = 0; return true; }
        if (m == 0x09) { out = int64_t(scaleNum); return true; }
        if ((m & 0xf0u) == 0x10u) {
            const uint32_t sz = 1u << (m & 0x0fu);
            uint64_t raw = 0;
            if (sz > 8 || !readBe(off + 1, sz, raw)) return false;
            const int64_t sv = int64_t(raw);
            if (scaleNum == 1) { out = sv; return true; }
            const __int128 prod = (__int128)sv * (__int128)scaleNum;
            constexpr int64_t kMax64 = 0x7fffffffffffffffll;
            constexpr int64_t kMin64 = -kMax64 - 1;
            if (prod > kMax64 || prod < kMin64) return false;
            out = int64_t(prod);
            return true;
        }
        if (m == 0x22) {
            uint64_t raw = 0;
            if (!readBe(off + 1, 4, raw)) return false;
            return ieee32ToScaledInt(uint32_t(raw), scaleNum, out);
        }
        if (m == 0x23) {
            uint64_t raw = 0;
            if (!readBe(off + 1, 8, raw)) return false;
            return ieee64ToScaledInt(raw, scaleNum, out);
        }
        return false;
    }

    bool readInt64(uint64_t idx, int64_t &out) const { return readScaledNumber(idx, 1, out); }

    bool readBool(uint64_t idx, bool &out) const {
        uint64_t off = 0;
        if (!objectOffset(idx, off)) return false;
        const uint8_t m = p[off];
        if (m == 0x08) { out = false; return true; }
        if (m == 0x09) { out = true; return true; }
        int64_t iv = 0;
        if (readInt64(idx, iv)) { out = iv != 0; return true; }
        return false;
    }

    // Reads a 2-element array [bytes, seconds] (DataRateLimits) into bytes and milliseconds.
    bool readRateLimitPair(uint64_t idx, int64_t &bytes, int64_t &millis) const {
        uint64_t off = 0, count = 0, at = 0;
        if (!objectOffset(idx, off) || (p[off] & 0xf0u) != 0xa0u) return false;
        if (!readCount(off, count, at) || count < 2) return false;
        uint64_t ref0 = 0, ref1 = 0;
        if (!readBe(at, refSize, ref0) || !readBe(at + refSize, refSize, ref1)) return false;
        return readScaledNumber(ref0, 1, bytes) && readScaledNumber(ref1, 1000, millis);
    }

    template <typename Fn>
    bool forEachArray(uint64_t idx, Fn &&fn) const {
        uint64_t off = 0, count = 0, at = 0;
        if (!objectOffset(idx, off) || (p[off] & 0xf0u) != 0xa0u) return false;
        if (!readCount(off, count, at)) return false;
        if (count > 256 || count * refSize > bodyEnd - at) return false;
        for (uint64_t i = 0; i < count; ++i) {
            uint64_t eref = 0;
            if (!readBe(at + i * refSize, refSize, eref)) return false;
            fn(uint32_t(i), eref);
        }
        return true;
    }

    template <typename Fn>
    bool forEachDict(uint64_t idx, Fn &&fn) const {
        uint64_t off = 0, count = 0, at = 0;
        if (!objectOffset(idx, off) || (p[off] & 0xf0u) != 0xd0u) return false;
        if (!readCount(off, count, at)) return false;
        if (count > 256 || count * 2u * refSize > bodyEnd - at) return false;
        for (uint64_t i = 0; i < count; ++i) {
            uint64_t kref = 0, vref = 0;
            if (!readBe(at + i * refSize, refSize, kref)) return false;
            if (!readBe(at + (count + i) * refSize, refSize, vref)) return false;
            char key[96];
            if (!readString(kref, key, sizeof key)) continue;
            fn(key, vref);
        }
        return true;
    }
};

// A binary property list whose top object is an ASCII string, into `out` (NUL-terminated). Any program can send one: every offset and
// count in it is checked before it is used.
inline bool plistString(const uint8_t *p, uint32_t n, char *out, uint32_t outSize) {
    BplistView list;
    return list.init(p, n) && list.readString(list.top, out, outSize);
}

// A binary property list, built bottom up: leaves first, then the arrays and dictionaries that hold them, the last object made
// the top one. Integers are written as 8 bytes, object references as 1 byte (at most 255 objects).
class Plist {
public:
    enum Kind : uint8_t { False, True, Integer, String, Data, Array, Dict };
    static constexpr int MaxNodes = 160, MaxKids = 320;

    int boolean(bool v) { return add(v ? True : False); }
    int integer(int64_t v) { int n = add(Integer); if (n >= 0) nodes[n].value = v; return n; }
    int string(const char *s) { int n = add(String); if (n >= 0) { nodes[n].bytes = reinterpret_cast<const uint8_t *>(s); nodes[n].length = uint32_t(strlen(s)); } return n; }
    int data(const uint8_t *d, uint32_t length) { int n = add(Data); if (n >= 0) { nodes[n].bytes = d; nodes[n].length = length; } return n; }
    int array(const int *items, uint32_t count) {
        int n = add(Array);
        if (n < 0 || kidCount + count > MaxKids) return fail();
        nodes[n].first = uint16_t(kidCount); nodes[n].count = uint16_t(count);
        for (uint32_t i = 0; i < count; ++i) kids[kidCount++] = int16_t(items[i]);
        return n;
    }
    // keys[i] -> values[i]; keys are string nodes.
    int dict(const int *keys, const int *values, uint32_t count) {
        int n = add(Dict);
        if (n < 0 || kidCount + 2 * count > MaxKids) return fail();
        nodes[n].first = uint16_t(kidCount); nodes[n].count = uint16_t(count);
        for (uint32_t i = 0; i < count; ++i) kids[kidCount++] = int16_t(keys[i]);
        for (uint32_t i = 0; i < count; ++i) kids[kidCount++] = int16_t(values[i]);
        return n;
    }
    bool ok() const { return !failed && nodeCount > 0; }

    // The bplist00 bytes of the tree whose top object is `top`, into out; 0 when it does not fit.
    uint32_t write(int top, uint8_t *out, uint32_t capacity) const {
        if (failed || top < 0 || top >= nodeCount || nodeCount > 255) return 0;
        uint32_t at = 0;
        auto put = [&](const void *src, uint32_t n) { if (at + n <= capacity) memcpy(out + at, src, n); at += n; };
        auto byte = [&](uint8_t b) { put(&b, 1); };
        auto marker = [&](uint8_t high, uint32_t count) {
            if (count < 15) { byte(uint8_t(high | count)); return; }
            byte(uint8_t(high | 0x0f));
            if (count < 256) { byte(0x10); byte(uint8_t(count)); }
            else { byte(0x11); byte(uint8_t(count >> 8)); byte(uint8_t(count)); }
        };
        put("bplist00", 8);
        for (int i = 0; i < nodeCount; ++i) {
            offsets[i] = at;
            const Node &node = nodes[i];
            switch (node.kind) {
            case False: byte(0x08); break;
            case True: byte(0x09); break;
            case Integer: { uint8_t v[8]; put64(v, uint64_t(node.value)); byte(0x13); put(v, 8); break; }
            case String: marker(0x50, node.length); put(node.bytes, node.length); break;
            case Data: marker(0x40, node.length); put(node.bytes, node.length); break;
            case Array:
                marker(0xa0, node.count);
                for (uint32_t k = 0; k < node.count; ++k) byte(uint8_t(kids[node.first + k]));
                break;
            case Dict:
                marker(0xd0, node.count);
                for (uint32_t k = 0; k < 2u * node.count; ++k) byte(uint8_t(kids[node.first + k]));
                break;
            }
        }
        const uint32_t table = at;
        if (table > 0xffff) return 0;
        for (int i = 0; i < nodeCount; ++i) { byte(uint8_t(offsets[i] >> 8)); byte(uint8_t(offsets[i])); }
        uint8_t trailer[32] = {};
        trailer[6] = 2;
        trailer[7] = 1;
        put64(trailer + 8, uint64_t(nodeCount));
        put64(trailer + 16, uint64_t(top));
        put64(trailer + 24, table);
        put(trailer, 32);
        return at <= capacity ? at : 0;
    }

private:
    struct Node {
        Kind kind;
        uint16_t first, count;
        uint32_t length;
        int64_t value;
        const uint8_t *bytes;
    };
    Node nodes[MaxNodes];
    int16_t kids[MaxKids];
    mutable uint32_t offsets[MaxNodes];
    int nodeCount = 0;
    uint32_t kidCount = 0;
    bool failed = false;
    int add(Kind kind) {
        if (nodeCount >= MaxNodes) return fail();
        nodes[nodeCount] = Node{kind, 0, 0, 0, 0, nullptr};
        return nodeCount++;
    }
    int fail() { failed = true; return -1; }
};

// A message being written: the 'vtpv' header, then parameters. ok() is false once anything did not fit.
class Writer {
public:
    Writer(uint8_t *buffer, uint32_t capacity) : out(buffer), cap(capacity) {}
    void header(uint32_t type, uint32_t flags, const uint8_t *uuid, uint64_t request) {
        uint8_t h[HeaderBytes] = {};
        put32(h, HeaderBytes);
        put32(h + 4, cc("vtpv"));
        put32(h + 8, type);
        put32(h + 12, flags);
        memcpy(h + 16, uuid, 16);
        put64(h + 32, request);
        bytes(h, HeaderBytes);
    }
    void s32(uint32_t key, int32_t v) { uint8_t b[4]; put32(b, uint32_t(v)); para(key, cc("=s32"), b, 4); }
    void u32(uint32_t key, uint32_t v) { uint8_t b[4]; put32(b, v); para(key, cc("=u32"), b, 4); }
    void s64(uint32_t key, int64_t v) { uint8_t b[8]; put64(b, uint64_t(v)); para(key, cc("=s64"), b, 8); }
    void uuid(uint32_t key, const uint8_t *u) { para(key, cc("=uui"), u, 16); }
    void uuids(uint32_t key, const uint8_t *u, uint32_t count) { para(key, cc("=uu+"), u, 16 * count); }   // a CFUUID array
    void plist(uint32_t key, const Plist &p, int top) {
        uint8_t prefix[16];
        const uint32_t start = len;
        put32(prefix + 8, key);
        put32(prefix + 12, cc("=pls"));
        put32(prefix + 4, cc("para"));
        bytes(prefix, 16);
        if (!good) return;
        const uint32_t written = p.write(top, out + len, cap - len);
        if (!written) { good = false; return; }
        len += written;
        put32(out + start, len - start);
    }
    bool ok() const { return good; }
    uint32_t size() const { return len; }

private:
    uint8_t *out;
    uint32_t cap, len = 0;
    bool good = true;
    void bytes(const void *src, uint32_t n) {
        if (!good || len + n > cap) { good = false; return; }
        memcpy(out + len, src, n);
        len += n;
    }
    void para(uint32_t key, uint32_t type, const uint8_t *value, uint32_t n) {
        uint8_t prefix[16];
        put32(prefix, 16 + n);
        put32(prefix + 4, cc("para"));
        put32(prefix + 8, key);
        put32(prefix + 12, type);
        bytes(prefix, 16);
        bytes(value, n);
    }
};

// The size of a decoder's pictures, which the guest's pixel buffers get. At its start a stream has the size its format description
// gives, whatever the coded one is rounded up to: the stream's own (`visible`) is taken only where it differs by a whole block of 16.
// After a change inside the stream (`change`) nobody but the stream knows. True where the size is a new one.
inline bool takeStreamSize(uint32_t visibleWidth, uint32_t visibleHeight, bool change, uint32_t &width, uint32_t &height) {
    if (!visibleWidth || !visibleHeight || (visibleWidth == width && visibleHeight == height)) return false;
    if (!change && (visibleWidth + 15) / 16 == (width + 15) / 16 && (visibleHeight + 15) / 16 == (height + 15) / 16) return false;
    width = visibleWidth;
    height = visibleHeight;
    return true;
}

// A QuickTime video ImageDescription ("=fds"): its codec, size and extension atoms (avcC, hvcC...).
struct ImageDescription {
    uint32_t codec = 0, width = 0, height = 0;
    const uint8_t *extensions = nullptr;
    uint32_t extensionsSize = 0;
};
inline bool imageDescription(const uint8_t *p, uint32_t n, ImageDescription &d) {
    if (n < 86) return false;
    const uint32_t size = be32(p);
    if (size < 86 || size > n) return false;
    d.codec = be32(p + 4);
    d.width = be16(p + 32);
    d.height = be16(p + 34);
    d.extensions = p + 86;
    d.extensionsSize = size - 86;
    return true;
}

// Whether an AV1 sample already contains an OBU_SEQUENCE_HEADER (type 1): per AV1-ISOBMFF, av1C configOBUs must only be
// prepended when the first sample omits the sequence header (some muxers write a stale/mismatched seq header in av1C).
inline bool av1HasSequenceHeader(const uint8_t *p, const uint8_t *end) {
    while (p < end) {
        const uint8_t hdr = *p++;
        const uint8_t obuType = (hdr >> 3) & 0x0fu;
        const bool hasExt = (hdr & 0x04u) != 0u;
        const bool hasSize = (hdr & 0x02u) != 0u;
        if (hasExt) { if (p >= end) break; ++p; }
        if (obuType == 1u) return true;
        if (!hasSize) break;
        uint64_t sz = 0;
        unsigned shift = 0;
        while (p < end && shift < 56) {
            const uint8_t byte = *p++;
            sz |= uint64_t(byte & 0x7fu) << shift;
            if (!(byte & 0x80u)) break;
            shift += 7;
        }
        if (sz > uint64_t(end - p)) break;
        p += sz;
    }
    return false;
}

// How much of the configuration (`size` bytes: the parameter sets of an avcC or hvcC, the OBUs of an av1C) goes before a sample
// given to the decoder, one given again to a new device session too: all of it before the first, unless an AV1 sample brings its
// own sequence header. The two may differ (ffmpeg with SVT-AV1 writes an av1C with fewer tools on), and the frame needs its own.
inline uint32_t configurationBefore(bool sent, uint32_t codec, const uint8_t *sample, uint32_t bytes, uint32_t size) {
    return sent || (codec == cc("av01") && av1HasSequenceHeader(sample, sample + bytes)) ? 0 : size;
}

// Apple kVTProfileLevel_* -> V4L2/HFI Gen2 profile & level enums (level == -1 means AutoLevel).
struct ProfileLevelSpec {
    const char *canonical;
    uint32_t profile;
    int32_t level;
};

inline constexpr ProfileLevelSpec kH264ProfileLevels[] = {
    {"H264_Baseline_1_3", 0, 4},
    {"H264_Baseline_3_0", 0, 8},
    {"H264_Baseline_3_1", 0, 9},
    {"H264_Baseline_3_2", 0, 10},
    {"H264_Baseline_4_0", 0, 11},
    {"H264_Baseline_4_1", 0, 12},
    {"H264_Baseline_4_2", 0, 13},
    {"H264_Baseline_5_0", 0, 14},
    {"H264_Baseline_5_1", 0, 15},
    {"H264_Baseline_5_2", 0, 16},
    {"H264_Main_3_0", 2, 8},
    {"H264_Main_3_1", 2, 9},
    {"H264_Main_3_2", 2, 10},
    {"H264_Main_4_0", 2, 11},
    {"H264_Main_4_1", 2, 12},
    {"H264_Main_4_2", 2, 13},
    {"H264_Main_5_0", 2, 14},
    {"H264_Main_5_1", 2, 15},
    {"H264_Main_5_2", 2, 16},
    {"H264_High_3_0", 4, 8},
    {"H264_High_3_1", 4, 9},
    {"H264_High_3_2", 4, 10},
    {"H264_High_4_0", 4, 11},
    {"H264_High_4_1", 4, 12},
    {"H264_High_4_2", 4, 13},
    {"H264_High_5_0", 4, 14},
    {"H264_High_5_1", 4, 15},
    {"H264_High_5_2", 4, 16},
    {"H264_Baseline_AutoLevel", 0, -1},
    {"H264_ConstrainedBaseline_AutoLevel", 1, -1},
    {"H264_Main_AutoLevel", 2, -1},
    {"H264_High_AutoLevel", 4, -1},
    {"H264_ConstrainedHigh_AutoLevel", 17, -1},
};

inline constexpr ProfileLevelSpec kHevcProfileLevels[] = {
    {"HEVC_Main_AutoLevel", 0, -1},
    {"HEVC_Main10_AutoLevel", 2, -1},   // V4L2_MPEG_VIDEO_HEVC_PROFILE_MAIN_10, the firmware's number too
};

inline bool parseProfileLevel(const char *name, bool hevc, ProfileLevelSpec &out) {
    if (!name || !name[0]) return false;
    const ProfileLevelSpec *table = hevc ? kHevcProfileLevels : kH264ProfileLevels;
    const uint32_t count = hevc ? uint32_t(sizeof(kHevcProfileLevels) / sizeof(kHevcProfileLevels[0]))
                                : uint32_t(sizeof(kH264ProfileLevels) / sizeof(kH264ProfileLevels[0]));
    for (uint32_t i = 0; i < count; ++i) {
        if (strcmp(name, table[i].canonical) == 0) {
            out = table[i];
            return true;
        }
    }
    return false;
}

// Whether an encoder's device session has to be started again: it runs with other settings than the app wants by now. VideoToolbox starts the
// encoder while it makes the session (VTCompressionSessionCreateWithOptions calls the encoder's StartSession: esta), so the app's settings,
// each an eset, always come after it, and the firmware takes most of them only before its first buffer. Nothing may have been given to
// encode yet.
template <class Settings> bool encoderMoved(bool running, unsigned framesGiven, const Settings &with, const Settings &wanted) {
    return running && !framesGiven && with != wanted;
}

// The depth wanted: ten bits for HEVC Main 10 (2), unless a start with them failed in this session (openAtDepth).
inline bool encoderWantsTenBit(bool hevc, uint32_t profile, bool refused) { return hevc && profile == 2 && !refused; }

// The profile the device is told: with eight bits after all, a Main 10 stream is a Main one.
inline uint32_t encoderProfile(bool hevc, uint32_t profile, bool tenBit) { return hevc && profile == 2 && !tenBit ? 0 : profile; }

// Starts the device session at the depth wanted; open(tenBit) answers 0 or an error. Where ten bits fail and eight work, the app gets
// a Main stream, as it did before Main 10 was offered, and ten are not tried again (refused). Where both fail, depth was not the trouble.
// An error here is the driver's own: no memory for the larger buffers, a format or a command not taken. The firmware answers a start
// later; what it refuses then fails the session as any error of its does (encoderWorkerMain), and no second start is made.
template <class Open> int openAtDepth(bool hevc, uint32_t profile, bool &refused, Open open) {
    const bool ten = encoderWantsTenBit(hevc, profile, refused);
    int error = open(ten);
    if (!error || !ten) return error;
    error = open(false);
    refused = !error;
    return error;
}

// Minimum H.264 V4L2 level (floor 5.0 = 14 to match IrisSession enc_caps default) for width x height @ fps.
inline uint32_t autoH264Level(uint32_t width, uint32_t height, uint32_t fps) {
    const uint64_t mbpf = uint64_t((width + 15u) / 16u) * uint64_t((height + 15u) / 16u);
    const uint64_t mbps = mbpf * uint64_t(fps ? fps : 30u);
    if (mbpf <= 22080ull && mbps <= 589824ull) return 14u;   // Level 5.0
    if (mbpf <= 36864ull && mbps <= 983040ull) return 15u;   // Level 5.1
    if (mbpf <= 36864ull && mbps <= 2073600ull) return 16u;  // Level 5.2 (covers 2520x1680@60fps)
    return 17u;                                              // Level 6.0 (enc_caps max)
}

// Minimum HEVC V4L2 level (floor 5.0 = 7 to match IrisSession enc_caps default) for width x height @ fps.
inline uint32_t autoHevcLevel(uint32_t width, uint32_t height, uint32_t fps) {
    const uint64_t samples = uint64_t(width) * uint64_t(height);
    const uint64_t sps = samples * uint64_t(fps ? fps : 30u);
    if (samples <= 8912896ull && sps <= 267386880ull) return 7u;     // Level 5.0
    if (samples <= 8912896ull && sps <= 534773760ull) return 8u;     // Level 5.1
    if (samples <= 8912896ull && sps <= 1069547520ull) return 9u;    // Level 5.2
    if (samples <= 35651584ull && sps <= 1069547520ull) return 10u;  // Level 6.0
    if (samples <= 35651584ull && sps <= 2139095040ull) return 11u;  // Level 6.1
    return 12u;                                                      // Level 6.2
}

// H.264's levels, Table A-1, by V4L2's (and the firmware's) numbers: the most blocks a second and a picture, the most bits (MaxBR).
struct H264Level { uint32_t level, blocksPerSecond, blocks, kilobits; };
inline constexpr H264Level kH264Levels[] = {
    {0, 1485, 99, 64},          {2, 3000, 396, 192},        {3, 6000, 396, 384},        {4, 11880, 396, 768},
    {5, 11880, 396, 2000},      {6, 19800, 792, 4000},      {7, 20250, 1620, 4000},     {8, 40500, 1620, 10000},
    {9, 108000, 3600, 14000},   {10, 216000, 5120, 20000},  {11, 245760, 8192, 20000},  {12, 245760, 8192, 50000},
    {13, 522240, 8704, 50000},  {14, 589824, 22080, 135000}, {15, 983040, 36864, 240000}, {16, 2073600, 36864, 240000},
    {17, 4177920, 139264, 240000},
};
// The lowest level that has room for the pictures (A.3.1: also no side longer than the root of eight times the blocks).
inline uint32_t h264LevelFor(uint32_t width, uint32_t height, uint32_t fps) {
    const uint64_t w = (width + 15) / 16, h = (height + 15) / 16;
    for (const H264Level &l : kH264Levels)
        if (w * h <= l.blocks && w * h * fps <= l.blocksPerSecond && w * w <= 8ull * l.blocks && h * h <= 8ull * l.blocks) return l.level;
    return 17;
}
// The most bits a second a stream of this level may have (MaxBR, for the High profiles five quarters of it: Table A-2). 0: no such level.
inline uint32_t h264LevelBitRate(uint32_t profile, uint32_t level) {
    for (const H264Level &l : kH264Levels) if (l.level == level) return profile == 4 || profile == 17 ? l.kilobits * 1250 : l.kilobits * 1000;
    return 0;
}

inline constexpr uint32_t EncoderMostBits = 160000000;   // a second, whatever the level (IrisSession.c, CABAC_MAX_BITRATE)

// What an encoder's device session is started with, out of what the app has said so far.
struct EncoderSettings {
    uint32_t profile = 0, level = 0;
    uint32_t mostBits = 0;      // a second, by the level the app named; 0: EncoderMostBits
    bool tenBit = false, cabac = true, constantRate = false;
    bool operator!=(const EncoderSettings &o) const {
        return profile != o.profile || level != o.level || mostBits != o.mostBits || tenBit != o.tenBit || cabac != o.cabac || constantRate != o.constantRate;
    }
};
// asked: the app's ProfileLevel, or null. fps: its ExpectedFrameRate, or 0. entropy: H264EntropyMode, 0 CAVLC, 1 CABAC, -1 not said.
inline EncoderSettings encoderSettings(bool hevc, uint32_t width, uint32_t height, uint32_t fps, const ProfileLevelSpec *asked, bool tenBit, int entropy, bool constantRate) {
    EncoderSettings e;
    e.profile = asked ? encoderProfile(hevc, asked->profile, tenBit) : hevc ? 0 : 4;   // Main, High
    e.tenBit = tenBit;
    e.constantRate = constantRate;
    if (hevc) { e.level = autoHevcLevel(width, height, fps); return e; }
    e.cabac = entropy != 0 && e.profile != 0 && e.profile != 1;   // the Baseline profiles have no CABAC (A.2.1)
    if (!asked || asked->level < 0) { e.level = autoH264Level(width, height, fps); return e; }
    // A level with no room for these pictures would be a false one in the stream: the lowest that has it, then. With no rate given, by their size.
    const uint32_t least = h264LevelFor(width, height, fps);
    e.level = uint32_t(asked->level) < least ? least : uint32_t(asked->level);
    const uint32_t most = h264LevelBitRate(e.profile, e.level);
    if (most < EncoderMostBits) e.mostBits = most;
    return e;
}

// A CMTime of a 'para' (value, timescale, flags, epoch; big endian) in microseconds: false for one that is not a number.
inline bool cmTimeUs(const uint8_t *big, int64_t &us) {
    const int64_t value = int64_t(be64(big)), scale = int32_t(be32(big + 8));
    const uint32_t flags = be32(big + 12);
    if (!(flags & 1) || (flags & 0x1c) || scale <= 0) return false;   // kCMTimeFlags_Valid; the infinities and indefinite
    const int64_t seconds = value / scale;
    if (seconds > 4000000000000ll || seconds < -4000000000000ll) return false;
    us = seconds * 1000000 + value % scale * 1000000 / scale;
    return true;
}

// The rate of the pictures given to an encoder (16.16 a second), from their presentation times: the mean of the last steps, eight at
// most. OPPO's driver measures it too (msm_vidc_set_auto_framerate). A step backwards or of more than a second is a break in the
// stream, not its rate: the count starts anew there.
class FrameRateMeter {
public:
    uint32_t q16 = 0;   // 0: not known yet
    void add(int64_t us) {
        const int64_t step = count ? us - times[(count - 1) % Kept] : 0;
        if (count && (step <= 0 || step > 1000000)) count = 0;
        times[count++ % Kept] = us;
        const unsigned steps = count - 1 < Kept - 1 ? count - 1 : Kept - 1;
        if (steps < 2) return;
        const uint64_t span = uint64_t(us - times[(count - 1 - steps) % Kept]);
        const uint64_t rate = ((uint64_t(steps) * 1000000 << 16) + span / 2) / span;
        q16 = rate < Most ? uint32_t(rate) : Most;
    }
private:
    static constexpr unsigned Kept = 9;
    static constexpr uint32_t Most = 480u << 16;
    int64_t times[Kept] = {};
    unsigned count = 0;
};

// Whether a session decodes or codes as fast as it goes, as an export, a jump or a program that reads a whole clip does: then its
// pictures come faster than anybody could watch them, more than 143 a second (the panel shows 120). A coder that was not told that
// its pictures are live counts each as four, so that an export of 4K, 36 a second or more, is seen too; a live one counts as a
// film does. Fifteen pictures at once are needed, so that a player which fills its queue does not count. Each session has its own:
// several films together are still films.
struct WorkPace {
    static constexpr uint32_t PictureUs = 7000, StartUs = 100000, MostUs = 150000;
    uint64_t lastUs = 0;
    uint32_t aheadUs = 0;     // how far the pictures are ahead of 143 a second
    bool fast = false;
    static constexpr uint32_t weight(bool coder, bool live) { return coder && !live ? 4 : 1; }
    // A picture was handed over. For how many us from now the session counts as fast, 0: it does not.
    uint32_t picture(uint64_t nowUs, uint32_t weight) {
        const uint64_t gap = nowUs - lastUs;
        lastUs = nowUs;
        aheadUs = gap < aheadUs ? aheadUs - uint32_t(gap) : 0;
        if (!aheadUs) fast = false;
        aheadUs += PictureUs * weight;
        if (aheadUs > MostUs) aheadUs = MostUs;
        if (aheadUs >= StartUs) fast = true;
        return fast ? aheadUs : 0;
    }
};

// The rate the firmware's rate control is told (16.16): `expected` the app's ExpectedFrameRate, 0 without one, `measured` the
// meter's. The measured one is the clip's own. A live encoder is never told less than the app expects (30 without a word): a screen
// that stood still would leave one picture a second's bits, and the next ones as much, just when it moves again.
inline uint32_t encoderFrameRate(uint32_t expected, uint32_t measured, bool realTime) {
    const uint32_t start = expected ? expected : 30u << 16;
    if (!measured) return start;
    return realTime && measured < start ? start : measured;
}
// Whether `rate` is far enough (a 32nd) from the one told last to tell the firmware: times in milliseconds make a steady rate waver.
inline bool frameRateMoved(uint32_t told, uint32_t rate) {
    const uint32_t apart = told > rate ? told - rate : rate - told;
    return !told || apart > told / 32;
}

__attribute__((noinline)) inline int buildProfileLevelArray(Plist &p, bool hevc) {
    const ProfileLevelSpec *table = hevc ? kHevcProfileLevels : kH264ProfileLevels;
    const uint32_t count = hevc ? uint32_t(sizeof(kHevcProfileLevels) / sizeof(kHevcProfileLevels[0]))
                                : uint32_t(sizeof(kH264ProfileLevels) / sizeof(kH264ProfileLevels[0]));
    int items[34];
    for (uint32_t i = 0; i < count; ++i) items[i] = p.string(table[i].canonical);
    return p.array(items, count);
}

// VideoProcessing VCPRateControlSessionCreate hardcodes Apple AVE encoder IDs
// (with or without "paravirtualized:" prefix) as the only accepted hardware encoders
// for kVTVideoEncoderSpecification_EnableLowLatencyRateControl, and
// VTVPParavirtualized{H264,HEVC}VideoEncoder_CreateInstance requests those same IDs.
inline constexpr const char *kAvcEncoderId = "com.apple.videotoolbox.videoencoder.ave.avc";
inline constexpr const char *kHevcEncoderId = "com.apple.videotoolbox.videoencoder.ave.hevc";

// VCPRealtimeEncoder.bundle isVirtualizableInterface() checks IODeviceTree:/arm-io
// "compatible" prefix (14 bytes: "arm-io,vmapple"). Must remain exactly 14 chars + NUL
// so it NEVER matches AppleVirtualPlatform.kext's IONameMatch ("arm-io,vmapple1").
inline constexpr char kArmIoVmappleCompat[15] = "arm-io,vmapple";

// Standard 1024-byte AVCC/HVCC Filler Data NAL (H.264 NAL=12, HEVC FD_NUT=38) appended after the
// last VCL NAL so macOS VCPRealtimeEncoder (h264.rtvc / hevc.rtvc) has trailing CMBlockBuffer
// headroom for its in-place extension trailer and avoids kCMBlockBufferBadOffsetParameterErr (-12703).
inline constexpr uint32_t kFillerNalPayloadBytes = 1024u;
inline constexpr uint32_t kFillerNalTotalBytes = 4u + kFillerNalPayloadBytes;

inline uint32_t appendFillerNal(uint8_t *buf, uint32_t size, uint32_t capacity, bool hevc) {
    if (!buf || size == 0u || capacity < size || capacity - size < kFillerNalTotalBytes) return size;
    uint8_t *f = buf + size;
    put32(f, kFillerNalPayloadBytes);
    if (hevc) {
        f[4] = 0x4cu;  // HEVC NAL type 38 (FD_NUT), non-VCL
        f[5] = 0x01u;  // nuh_layer_id=0, nuh_temporal_id_plus1=1
        memset(f + 6, 0xff, kFillerNalPayloadBytes - 3u);
        f[4 + kFillerNalPayloadBytes - 1u] = 0x80u;  // rbsp_trailing_bits
    } else {
        f[4] = 0x0cu;  // H.264 NAL type 12 (Filler Data), non-VCL
        memset(f + 5, 0xff, kFillerNalPayloadBytes - 2u);
        f[4 + kFillerNalPayloadBytes - 1u] = 0x80u;  // rbsp_trailing_bits
    }
    return size + kFillerNalTotalBytes;
}

// Atoms written as FigAtomWriter does: 32-bit big-endian size, type, body.
class AtomOut {
public:
    AtomOut(uint8_t *buffer, uint32_t capacity) : out(buffer), cap(capacity) {}
    uint32_t begin(uint32_t type) { const uint32_t at = len; uint8_t h[8] = {}; put32(h + 4, type); bytes(h, 8); return at; }
    void end(uint32_t at) { if (good) put32(out + at, len - at); }
    void leaf(uint32_t type, const void *data, uint32_t n) { const uint32_t at = begin(type); bytes(data, n); end(at); }
    void bytes(const void *data, uint32_t n) {
        if (!good || n > cap - len) { good = false; return; }
        if (n) memcpy(out + len, data, n);
        len += n;
    }
    bool ok() const { return good; }
    uint32_t size() const { return len; }
private:
    uint8_t *out;
    uint32_t cap, len = 0;
    bool good = true;
};

// A property list of one object (a bool, a signed 64-bit integer, an ASCII string or data), as sbuf atom leaves carry them.
inline uint32_t tinyPlist(uint8_t *out, uint32_t capacity, char kind, const void *data, uint32_t n) {
    uint32_t at = 0;
    auto put = [&](const void *src, uint32_t count) {
        if (count && at <= capacity && count <= capacity - at) memcpy(out + at, src, count);
        at += count;
    };
    auto byte = [&](uint8_t b) { put(&b, 1); };
    put("bplist00", 8);
    if (kind == 'b') {
        byte(n ? 0x09 : 0x08);
    } else if (kind == 'i') {
        int64_t v = 0;
        if (data && n == sizeof(v)) memcpy(&v, data, sizeof(v));
        byte(0x13);
        uint8_t raw[8];
        put64(raw, uint64_t(v));
        put(raw, 8);
    } else {
        const uint8_t high = kind == 's' ? 0x50 : 0x40;
        if (n < 15) byte(uint8_t(high | n));
        else if (n < 256) { byte(uint8_t(high | 0x0f)); byte(0x10); byte(uint8_t(n)); }
        else { byte(uint8_t(high | 0x0f)); byte(0x11); byte(uint8_t(n >> 8)); byte(uint8_t(n)); }
        put(data, n);
    }
    const uint32_t table = at;
    byte(8);   // the one object's offset
    uint8_t trailer[32] = {};
    trailer[6] = 1;
    trailer[7] = 1;
    put64(trailer + 8, 1);
    put64(trailer + 24, table);
    put(trailer, 32);
    return at <= capacity ? at : 0;
}

inline void smallPlistLeaf(AtomOut &a, uint32_t type, char kind, const void *data, uint32_t n) {
    uint8_t buffer[96];
    const uint32_t size = tinyPlist(buffer, sizeof(buffer), kind, data, n);
    if (size) a.leaf(type, buffer, size);
    else a.leaf(type, nullptr, 0);
}
inline void stringKey(AtomOut &a, const char *key) { smallPlistLeaf(a, cc("strk"), 's', key, uint32_t(strlen(key))); }
inline void intLeaf(AtomOut &a, int64_t v) { smallPlistLeaf(a, cc("nmbv"), 'i', &v, sizeof(v)); }

// Virtual AVE DPB state mirrored for VCPRealtimeEncoder (h264.rtvc / hevc.rtvc) when
// EnableLowLatencyRateControl=true runs VCP_H264 / VCP_HEVC on arm-io,vmapple with
// "DPB allocation in AVE" (DPBRequirements + AttachDPB + SetDPB -> DecodedPictureBuffer).
struct DpbEntry {
    int32_t frameNumber = 0;
    int32_t frameNumberFromIdr = 0;
    int32_t referenceType = 0;       // 0 = current/non-ref, 1 = short-term, 2 = long-term
    int64_t ptsValue = 0;
    int32_t ptsTimescale = 0;
};

struct DpbState {
    // VCPRealtimeEncoder GetDPB validates NumberOfReferenceFrames < 17 (H.264) and <= 15 (HEVC),
    // and reads indices [0 .. NumberOfReferenceFrames] inclusive (count = NumberOfReferenceFrames + 1).
    static constexpr uint32_t MaxEntries = 16;
    uint32_t maxEntries = 4;
    int32_t nextFrameNumber = 1;     // FrameNumber 0 is no frame: SetDPB entries carrying it are dropped
    int32_t frameNumberFromIdr = 0;
    int32_t longTermFromIdr = 0;
    int32_t howManyShortTermFromIdr = 0;
    uint32_t count = 0;
    DpbEntry entries[MaxEntries] = {};

    int32_t numberOfReferenceFrames() const { return count > 0 ? int32_t(count - 1) : 0; }
};

__attribute__((noinline)) inline bool parseDpbDict(const BplistView &bp, uint64_t dictIdx, DpbState &out) {
    out.frameNumberFromIdr = 0;
    out.longTermFromIdr = 0;
    out.howManyShortTermFromIdr = 0;
    out.count = 0;
    bool sawAny = false;
    int64_t numRefs = -1;
    if (!bp.forEachDict(dictIdx, [&](const char *k, uint64_t v) {
            int64_t iv = 0;
            if (!strcmp(k, "FrameNumberFromIDR") && bp.readInt64(v, iv)) {
                out.frameNumberFromIdr = int32_t(iv);
                sawAny = true;
            } else if (!strcmp(k, "LongTermFrameNumberFromIDR") && bp.readInt64(v, iv)) {
                out.longTermFromIdr = int32_t(iv);
                sawAny = true;
            } else if (!strcmp(k, "HowManyShortTermFromIDR") && bp.readInt64(v, iv)) {
                out.howManyShortTermFromIdr = int32_t(iv);
                sawAny = true;
            } else if (!strcmp(k, "NumberOfReferenceFrames") && bp.readInt64(v, iv)) {
                numRefs = iv;
                sawAny = true;
            } else if (!strcmp(k, "DPBReferenceFrames")) {
                sawAny = true;
                bp.forEachArray(v, [&](uint32_t, uint64_t itemIdx) {
                    if (out.count >= DpbState::MaxEntries) return;
                    DpbEntry e = {};
                    e.referenceType = 0;
                    bool ok = bp.forEachDict(itemIdx, [&](const char *ek, uint64_t ev) {
                        int64_t eiv = 0;
                        if (!strcmp(ek, "FrameNumber") && bp.readInt64(ev, eiv)) e.frameNumber = int32_t(eiv);
                        else if (!strcmp(ek, "FrameNumberFromIDR") && bp.readInt64(ev, eiv)) e.frameNumberFromIdr = int32_t(eiv);
                        else if (!strcmp(ek, "ReferenceType") && bp.readInt64(ev, eiv)) e.referenceType = int32_t(eiv);
                        else if (!strcmp(ek, "PresentationTimestamp") && bp.readInt64(ev, eiv)) e.ptsValue = eiv;
                        else if (!strcmp(ek, "PTSTimescale") && bp.readInt64(ev, eiv)) e.ptsTimescale = int32_t(eiv);
                    });
                    if (ok && e.frameNumber > 0 && (e.referenceType == 1 || e.referenceType == 2))
                        out.entries[out.count++] = e;
                });
            }
        })) {
        return false;
    }
    if (numRefs >= 0 && uint64_t(numRefs + 1) < out.count) out.count = uint32_t(numRefs + 1);
    return sawAny;
}

inline void advanceDpb(DpbState &st, const DpbState *incomingSetDpb, bool isKey, bool nonRef,
                       int64_t ptsValue, int32_t ptsTimescale) {
    uint32_t limit = st.maxEntries;
    if (limit < 1) limit = 1;
    if (limit > DpbState::MaxEntries) limit = DpbState::MaxEntries;
    if (st.nextFrameNumber < 1) st.nextFrameNumber = 1;   // a zeroed state (startEncoder memsets it)

    if (isKey) {
        const int32_t fn = st.nextFrameNumber++;
        st.frameNumberFromIdr = 0;
        st.longTermFromIdr = 0;
        st.howManyShortTermFromIdr = 0;
        st.count = 1;
        st.entries[0] = {fn, 0, 0, ptsValue, ptsTimescale};
        return;
    }

    if (incomingSetDpb) {
        st.count = 0;
        for (uint32_t i = 0; i < incomingSetDpb->count && st.count < DpbState::MaxEntries; ++i) {
            const DpbEntry &e = incomingSetDpb->entries[i];
            if (e.frameNumber <= 0 || (e.referenceType != 1 && e.referenceType != 2)) continue;
            if (e.frameNumber >= st.nextFrameNumber) st.nextFrameNumber = e.frameNumber + 1;
            st.entries[st.count++] = e;
        }
        st.frameNumberFromIdr = incomingSetDpb->frameNumberFromIdr + 1;
        st.longTermFromIdr = incomingSetDpb->longTermFromIdr;
        st.howManyShortTermFromIdr = incomingSetDpb->howManyShortTermFromIdr + (nonRef ? 0 : 1);
        const int32_t fn = st.nextFrameNumber++;
        while (st.count >= limit) {
            uint32_t evict = 0;
            for (uint32_t i = 0; i < st.count; ++i) {
                if (st.entries[i].referenceType != 2) { evict = i; break; }
            }
            for (uint32_t i = evict + 1; i < st.count; ++i) st.entries[i - 1] = st.entries[i];
            --st.count;
        }
        st.entries[st.count++] = {fn, st.frameNumberFromIdr, nonRef ? 0 : 1, ptsValue, ptsTimescale};
        return;
    }

    // Default VCPRealtimeEncoder DPB layout when no explicit SetDPB was sent:
    // single current-frame descriptor (NumberOfReferenceFrames = 0), matching Apple AVE / macOS 27.3.
    const int32_t fn = st.nextFrameNumber++;
    ++st.frameNumberFromIdr;
    st.longTermFromIdr = 0;
    st.howManyShortTermFromIdr = st.frameNumberFromIdr;
    st.count = 1;
    st.entries[0] = {fn, st.frameNumberFromIdr, 0, ptsValue, ptsTimescale};
}

// Writes kVTSampleAttachment_GetDPB ("DecodedPictureBuffer") into the Eemt sample attachments dict
// for VCPRealtimeEncoder (h264.rtvc / hevc.rtvc) running in "DPB allocation in AVE" mode.
__attribute__((noinline)) inline void appendDpbAttachment(AtomOut &a, const DpbState &dpb,
                                                          uint32_t width, uint32_t height) {
    auto addInt = [&](const char *k, int64_t v) {
        const uint32_t kv = a.begin(cc("keyv"));
        stringKey(a, k);
        intLeaf(a, v);
        a.end(kv);
    };
    const uint32_t topKv = a.begin(cc("keyv"));
    stringKey(a, "DecodedPictureBuffer");
    const uint32_t dpbDict = a.begin(cc("dict"));
    addInt("FrameNumberFromIDR", dpb.frameNumberFromIdr);
    addInt("LongTermFrameNumberFromIDR", dpb.longTermFromIdr);
    addInt("HowManyShortTermFromIDR", dpb.howManyShortTermFromIdr);
    addInt("NumberOfReferenceFrames", dpb.numberOfReferenceFrames());

    const uint32_t refsKv = a.begin(cc("keyv"));
    stringKey(a, "DPBReferenceFrames");
    const uint32_t refsArr = a.begin(cc("aray"));
    for (uint32_t i = 0; i < dpb.count; ++i) {
        const DpbEntry &e = dpb.entries[i];
        const uint32_t item = a.begin(cc("dict"));
        addInt("FrameNumber", e.frameNumber);
        addInt("FrameNumberFromIDR", e.frameNumberFromIdr);
        addInt("ReferenceType", e.referenceType);
        addInt("PresentationTimestamp", e.ptsValue);
        addInt("PTSTimescale", e.ptsTimescale);

        const uint32_t swrcKv = a.begin(cc("keyv"));
        stringKey(a, "SWRCMetaData");
        const uint32_t swrcDict = a.begin(cc("dict"));
        addInt("Acknowledged", 0);
        addInt("Reserved", 0);
        addInt("CadenceIndex", 0);
        addInt("CadenceAnchor", 0);
        addInt("RefFrameNum", 0);
        a.end(swrcDict);
        a.end(swrcKv);

        const uint32_t origKv = a.begin(cc("keyv"));
        stringKey(a, "OriginalBuffer");
        const uint32_t origDict = a.begin(cc("dict"));
        addInt("Width", int64_t(width));
        addInt("Height", int64_t(height));
        addInt("IOSurfaceID", 0);
        a.end(origDict);
        a.end(origKv);

        const uint32_t rvraKv = a.begin(cc("keyv"));
        stringKey(a, "RVRABuffer");
        const uint32_t rvraDict = a.begin(cc("dict"));
        addInt("Width", 0);
        addInt("Height", 0);
        addInt("IOSurfaceID", 0);
        a.end(rvraDict);
        a.end(rvraKv);

        a.end(item);
    }
    a.end(refsArr);
    a.end(refsKv);
    a.end(dpbDict);
    a.end(topKv);
}

// Builds the VideoToolbox `esup` supported-properties dictionary for H.264 or HEVC hardware encode.
__attribute__((noinline)) inline int buildEncoderSupportedProperties(Plist &p, bool hevc) {
    const int kPropType = p.string("PropertyType");
    const int kRwStatus = p.string("ReadWriteStatus");
    const int kSupList = p.string("SupportedValueList");
    const int vBool = p.string("Boolean");
    const int vNum = p.string("Number");
    const int vEnum = p.string("Enumeration");
    const int vReadOnly = p.string("ReadOnly");
    const int vReadWrite = p.string("ReadWrite");
    const int twoKeys[2] = {kPropType, kRwStatus};
    const int roBoolVals[2] = {vBool, vReadOnly};
    const int rwBoolVals[2] = {vBool, vReadWrite};
    const int roNumVals[2] = {vNum, vReadOnly};
    const int rwNumVals[2] = {vNum, vReadWrite};
    const int rwEnumVals[2] = {vEnum, vReadWrite};
    const int roBool = p.dict(twoKeys, roBoolVals, 2);
    const int rwBool = p.dict(twoKeys, rwBoolVals, 2);
    const int roNum = p.dict(twoKeys, roNumVals, 2);
    const int rwNum = p.dict(twoKeys, rwNumVals, 2);
    const int rwEnum = p.dict(twoKeys, rwEnumVals, 2);
    const int rwOnlyKeys[1] = {kRwStatus};
    const int rwOnlyVals[1] = {vReadWrite};
    const int rwOnly = p.dict(rwOnlyKeys, rwOnlyVals, 1);
    const int profList = buildProfileLevelArray(p, hevc);
    const int profKeys[3] = {kPropType, kRwStatus, kSupList};
    const int profVals[3] = {vEnum, vReadWrite, profList};
    const int profDict = p.dict(profKeys, profVals, 3);

    int names[48];
    int values[48];
    uint32_t n = 0;
    auto add = [&](const char *name, int desc) {
        names[n] = p.string(name);
        values[n] = desc;
        ++n;
    };
    add("UsingHardwareAcceleratedVideoEncoder", roBool);
    add("ProfileLevel", profDict);
    add("AverageBitRate", rwNum);
    add("ConstantBitRate", rwNum);
    add("VBVMaxBitRate", rwNum);
    add("DataRateLimits", rwOnly);
    add("ExpectedFrameRate", rwNum);
    add("MaxKeyFrameInterval", rwNum);
    add("MaxKeyFrameIntervalDuration", rwNum);
    add("AllowFrameReordering", rwBool);
    add("AllowTemporalCompression", rwBool);
    add("AllowOpenGOP", rwBool);
    add("RealTime", rwBool);
    add("EnableLowLatencyRateControl", rwBool);
    add("Quality", rwNum);
    add("ConstantQualityFactor", rwNum);
    add("MinAllowedFrameQP", rwNum);
    add("MaxAllowedFrameQP", rwNum);
    add("PrioritizeEncodingSpeedOverQuality", rwBool);
    add("MaxFrameDelayCount", rwNum);
    add("FieldCount", rwNum);
    add("OutputBitDepth", rwNum);
    add("Priority", rwNum);
    add("MaxEncoderPixelRate", roNum);
    add("NumberOfCores", roNum);
    add("SpatialAdaptiveQPLevel", rwNum);
    add("SuggestedLookAheadFrameCount", rwNum);
    add("HDRMetadataInsertionMode", rwOnly);
    add("ColorPrimaries", rwEnum);
    add("TransferFunction", rwEnum);
    add("YCbCrMatrix", rwEnum);
    add("CleanAperture", rwOnly);
    add("PixelAspectRatio", rwOnly);
    add("DPBRequirements", rwOnly);
    if (!hevc) add("H264EntropyMode", rwEnum);
    else { add("MasteringDisplayColorVolume", rwOnly); add("ContentLightLevelInfo", rwOnly); }
    return p.dict(names, values, n);
}

// Reads the bits of an H.264 NAL unit without its emulation prevention bytes (00 00 03; H.264 7.3.1, 7.2).
class NalBits {
public:
    NalBits(const uint8_t *bytes, uint32_t count) : p(bytes), n(count) {}
    uint32_t bit() {
        if (!left) {
            if (at < n && zeros >= 2 && p[at] == 3) { ++at; zeros = 0; }
            if (at >= n) { good = false; return 0; }
            byte = p[at++];
            zeros = byte ? 0 : zeros + 1;
            left = 8;
        }
        return byte >> --left & 1u;
    }
    uint32_t bits(unsigned count) { uint32_t v = 0; while (count--) v = v << 1 | bit(); return v; }
    uint32_t ue() {   // Exp-Golomb, 9.1
        unsigned zeroBits = 0;
        while (good && !bit()) if (++zeroBits > 31) good = false;
        return good ? (1u << zeroBits) - 1 + bits(zeroBits) : 0;
    }
    bool ok() const { return good; }
private:
    const uint8_t *p;
    uint32_t n, at = 0;
    unsigned left = 0, zeros = 0;
    uint8_t byte = 0;
    bool good = true;
};

// Whether an H.264 sequence parameter set (the NAL unit, its header byte included) says that every picture is a whole frame
// (frame_mbs_only_flag, 7.3.2.1.1): false for one that allows fields or MBAFF, `known` false for one that cannot be read.
inline bool avcFrameMbsOnly(const uint8_t *sps, uint32_t size, bool &known) {
    known = false;
    if (size < 5 || (sps[0] & 0x1f) != 7) return false;
    const uint8_t profile = sps[1];
    NalBits b(sps + 4, size - 4);
    b.ue();   // seq_parameter_set_id
    if (profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 || profile == 83 || profile == 86 ||
        profile == 118 || profile == 128 || profile == 138 || profile == 139 || profile == 134 || profile == 135) {
        const uint32_t chroma = b.ue();
        if (chroma == 3) b.bit();   // separate_colour_plane_flag
        b.ue(); b.ue(); b.bit();    // bit depths, qpprime_y_zero_transform_bypass_flag
        if (b.bit())                // seq_scaling_matrix_present_flag
            for (unsigned i = 0; i < (chroma != 3 ? 8u : 12u) && b.ok(); ++i) {
                if (!b.bit()) continue;
                int32_t last = 8, next = 8;
                for (unsigned j = 0; j < (i < 6 ? 16u : 64u) && b.ok(); ++j) {
                    if (next) {
                        const uint32_t k = b.ue();   // delta_scale, se(v)
                        next = int32_t((uint32_t(last) + ((k & 1) ? k / 2 + 1 : 0u - k / 2)) & 0xff);
                    }
                    if (next) last = next;
                }
            }
    }
    b.ue();   // log2_max_frame_num_minus4
    const uint32_t order = b.ue();
    if (order == 0) b.ue();
    else if (order == 1) {
        b.bit(); b.ue(); b.ue();   // delta_pic_order_always_zero_flag, offsets (their signs do not matter here)
        const uint32_t cycle = b.ue();
        if (cycle > 255) return false;
        for (uint32_t i = 0; i < cycle; ++i) b.ue();
    }
    b.ue(); b.bit(); b.ue(); b.ue();   // max_num_ref_frames, gaps, width and height in macroblocks
    const bool only = b.bit();
    known = b.ok();
    return only;
}

// Whether an avcC's parameter sets allow interlaced pictures. No for a record that cannot be read: it is treated as before.
inline bool avcInterlaced(const uint8_t *record, uint32_t size) {
    if (size < 7) return false;
    const uint8_t *p = record + 6, *end = record + size;
    for (unsigned i = 0, count = record[5] & 0x1f; i < count && end - p >= 2; ++i) {
        const uint32_t n = be16(p);
        if (uint32_t(end - p) - 2 < n) break;
        bool known = false;
        if (!avcFrameMbsOnly(p + 2, n, known) && known) return true;
        p += 2 + n;
    }
    return false;
}

// What an hvcC says of an HEVC sequence parameter set (the NAL unit, its two header bytes included): 7.3.2.2.1 up to the bit depths.
struct HevcFormat {
    uint8_t general[12] = {};   // profile space, tier and profile; compatibility flags; constraint flags; level
    uint8_t layers = 1, nested = 0, chroma = 1, lumaDepth = 8, chromaDepth = 8;
};
inline bool hevcFormat(const uint8_t *sps, uint32_t size, HevcFormat &f) {
    if (size < 15 || (sps[0] >> 1 & 0x3f) != 33) return false;
    NalBits b(sps + 2, size - 2);
    b.bits(4);   // sps_video_parameter_set_id
    const uint32_t below = b.bits(3);   // sps_max_sub_layers_minus1
    f.layers = uint8_t(below + 1);
    f.nested = uint8_t(b.bit());
    for (uint8_t &v : f.general) v = uint8_t(b.bits(8));
    uint32_t present = 0;   // profile_tier_level's sub_layer_profile_present_flag and _level_present_flag, two bits a layer
    if (below) present = b.bits(16);
    for (uint32_t i = 0; i < below; ++i) {
        if (present >> (15 - 2 * i) & 1) { b.bits(32); b.bits(32); b.bits(24); }
        if (present >> (14 - 2 * i) & 1) b.bits(8);
    }
    b.ue();   // sps_seq_parameter_set_id
    f.chroma = uint8_t(b.ue());
    if (f.chroma == 3) b.bit();   // separate_colour_plane_flag
    b.ue(); b.ue();   // the size
    if (b.bit()) { b.ue(); b.ue(); b.ue(); b.ue(); }   // conformance_window_flag
    const uint32_t luma = b.ue(), chroma = b.ue();
    if (!b.ok() || f.chroma > 3 || luma > 8 || chroma > 8) return false;
    f.lumaDepth = uint8_t(8 + luma);
    f.chromaDepth = uint8_t(8 + chroma);
    return true;
}

// The hvcC (ISO/IEC 14496-15, 8.3.3.1) of one VPS, SPS and PPS (NAL units without start codes), 4-byte NAL lengths; 0 when it does not
// fit or the SPS cannot be read. The general fields are the SPS's without its emulation prevention bytes: copied with them,
// every byte after the first two zeros was shifted and the level read 0.
inline uint32_t hevcConfigurationRecord(const uint8_t *vps, uint32_t vpsSize, const uint8_t *sps, uint32_t spsSize, const uint8_t *pps, uint32_t ppsSize,
                                        uint8_t *out, uint32_t capacity) {
    HevcFormat f;
    if (!vpsSize || !ppsSize || uint64_t(23) + 15 + vpsSize + spsSize + ppsSize > capacity || !hevcFormat(sps, spsSize, f)) return 0;
    uint32_t at = 0;
    out[at++] = 1;
    memcpy(out + at, f.general, 12); at += 12;
    out[at++] = 0xf0; out[at++] = 0x00;   // min_spatial_segmentation_idc 0
    out[at++] = 0xfc;                     // parallelismType 0
    out[at++] = uint8_t(0xfc | f.chroma);
    out[at++] = uint8_t(0xf8 | (f.lumaDepth - 8));
    out[at++] = uint8_t(0xf8 | (f.chromaDepth - 8));
    out[at++] = 0; out[at++] = 0;         // avgFrameRate 0
    out[at++] = uint8_t(f.layers << 3 | f.nested << 2 | 3);   // constantFrameRate 0
    out[at++] = 3;
    const struct { uint8_t type; const uint8_t *nal; uint32_t size; } arrays[3] = {{32, vps, vpsSize}, {33, sps, spsSize}, {34, pps, ppsSize}};
    for (const auto &a : arrays) {
        out[at++] = uint8_t(0x80 | a.type);
        out[at++] = 0; out[at++] = 1;
        out[at++] = uint8_t(a.size >> 8); out[at++] = uint8_t(a.size);
        memcpy(out + at, a.nal, a.size); at += a.size;
    }
    return at;
}

// A prefix SEI NAL unit of one message (H.265 7.3.5, types and sizes below 255), without a start code; 0 when it does not fit.
constexpr uint32_t SeiMasteringDisplay = 137, SeiContentLight = 144;   // mastering_display_colour_volume, content_light_level_info
constexpr uint32_t MasteringDisplayBytes = 24, ContentLightBytes = 4;  // their payloads, and VideoToolbox's properties as they are
inline uint32_t hevcSei(uint32_t type, const uint8_t *payload, uint32_t size, uint8_t *out, uint32_t capacity) {
    if (type >= 255 || size >= 255) return 0;
    uint32_t at = 0;
    unsigned zeros = 0;
    auto put = [&](uint8_t v) {
        if (zeros >= 2 && v <= 3) { if (at < capacity) out[at] = 3; ++at; zeros = 0; }   // emulation_prevention_three_byte
        if (at < capacity) out[at] = v;
        ++at;
        zeros = v ? 0 : zeros + 1;
    };
    put(39 << 1); put(1);   // PREFIX_SEI_NUT, layer 0, temporal ID 0
    put(uint8_t(type)); put(uint8_t(size));
    for (uint32_t i = 0; i < size; ++i) put(payload[i]);
    put(0x80);   // rbsp_trailing_bits
    return at <= capacity ? at : 0;
}

// The two properties read back as the app gave them (null: not set); -1 without a value, and for any other name.
inline int hdrProperty(Plist &p, const char *name, const uint8_t *display, const uint8_t *light) {
    if (!strcmp(name, "MasteringDisplayColorVolume")) return display ? p.data(display, MasteringDisplayBytes) : -1;
    if (!strcmp(name, "ContentLightLevelInfo")) return light ? p.data(light, ContentLightBytes) : -1;
    return -1;
}

}  // namespace vtwire
