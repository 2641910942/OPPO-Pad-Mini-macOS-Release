// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
//
// Zero-kernel-dependency runtime parsers & telemetry encoders for OPD2515 Smart PA
// (TFA9866 dual speakers + Qualcomm ADSP SpeakerBoost 7.0), shared verbatim by:
//   - board/opd2515/package/Opd2515Rproc.cpp (kernel closed-loop Smart PA bring-up)
//   - tests/tfa9866_cnt_host_test.cpp (Gate C Mac host ASan+UBSan real-source tests)
//
// Zero vendor firmware/tuning blobs are embedded here: all container bitfields, ACDB
// parameter payloads, and per-unit R0 calibration values are read dynamically at runtime
// from /Users/macos/Library/Firmware/ and validated fail-closed.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace opd2515_tfa9866_cnt {

// ---- Constants ----
constexpr uint32_t kCntMinBytes       = 46u;
constexpr uint32_t kCntMaxBytes       = 256u * 1024u;
constexpr uint32_t kAcdbMinBytes      = 24u;
constexpr uint32_t kAcdbMaxBytes      = 8u * 1024u * 1024u;

constexpr uint8_t  kDscDevice         = 0x00u;
constexpr uint8_t  kDscProfile        = 0x01u;
constexpr uint8_t  kDscRegister       = 0x02u;
constexpr uint8_t  kDscString         = 0x03u;
constexpr uint8_t  kDscBitfield       = 0x10u;
constexpr uint8_t  kDscGroup          = 0x11u;

// Factory R0 impedance sanity bounds (OPD2515 DT tfa_min_range / tfa_max_range / default)
constexpr int32_t  kR0MinMohm         = 5900;
constexpr int32_t  kR0MaxMohm         = 8100;
constexpr int32_t  kR0DefaultMohm     = 6800;

// Stock ACDB instance IDs & SpeakerBoost 7.0 param IDs (verified in acdb_cal.acdb / Speaker-VI.xml)
constexpr uint32_t kAcdbIidTfaRx      = 0x000040ccu;
constexpr uint32_t kAcdbIidTfaTx      = 0x00004032u;
constexpr uint32_t kTfaParamEnable    = 0x1800b920u;
constexpr uint32_t kTfaParamCmd       = 0x1800b921u;
constexpr uint32_t kTfaParamResp      = 0x1800b922u;
constexpr uint32_t kTfaParamSetRe25c  = 0x1800b947u;

// Stock SpeakerBoost 7.0 live L/R channel-swap command on paramId 0x1800B921:
// Verified from stock odm/etc/resourcemanager.xml (<smartpa_rotation_cmd_mapping>)
// and libtfadsp_sb7_0_rx.so (capi_tfadsp_rx_set_param @0x102e4..0x102f8, @0x1078c..0x107a0;
// capi_tfadsp_rx_process @0xfde0..0x10018 smooth crossfade):
//   6-byte command: { 0x00, 0x80, 0x3e, 0x00, hi, lo } -> memh(state + 0x142) = (hi << 8) | lo
//     0x0100 (cmds="0x01,0x00"): L_src=ch0, R_src=ch1 (normal stereo; Android rot 0°/90°)
//     0x1000 (cmds="0x10,0x00"): L_src=ch1, R_src=ch0 (swapped stereo; Android rot 180°/270°)
constexpr uint8_t  kTfaCmdRotSwap     = 0x3eu;
constexpr uint16_t kTfaRotMaskNormal  = 0x0100u;
constexpr uint16_t kTfaRotMaskSwap    = 0x1000u;

// Verified SpeakerBoost 7.0 read-only telemetry opcodes on paramId 0x1800B921 -> 0x1800B922:
// Disassembly of libtfadsp_sb7_0_rx.so (TFADSP_FWK_PH_SBParameterHandler @0x13148,
// TFADSP_SpeakerBoost_GetParams_ExternalIDs @0x13efc + 0x2bdec -> jump table @0x3fce8;
// TFADSP_FWK_PH_FWKParameterHandler @0x24478):
//   - {0x00, 0x80, 0xfe}: GetApiVersion -> 3B direct payload (08 26 08 = v8.38.8)
//   - {0x00, 0x81, 0x85}: GetRe25C / GetRe0 (idx 0x05 -> @0x140a0 TFADSP_FeatureExtract_GetRe0) -> 6B stereo Q16
//     (matches ACDB [24] 0x1800B947 = 00 81 05 SetRe25C; idx 0x06 / 0x86 -> @0x140e8 is GetLsModel 640B)
//   - {0x00, 0x81, 0x83}: SB live state word 0 (idx 0x03 -> @0x14020, sbState+0x2a10) -> 6B stereo BE24
//   - {0x00, 0x81, 0x84}: SB live state word 1 (idx 0x04 -> @0x14060, sbState+0x2a0c) -> 6B stereo BE24
//   - {0x00, 0x80, 0x8d}: FWK cycle/diag pair (@0x24530, fwkState+0x250/+0x24c) -> 6B BE24
constexpr uint8_t  kTfaCmdApiVersion  = 0xfeu;
constexpr uint8_t  kTfaCmdSetMemTrack = 0x0bu;
constexpr uint8_t  kTfaCmdGetMemTrack = 0x8bu;
constexpr uint8_t  kTfaCmdGetRe25c    = 0x85u;
constexpr uint8_t  kTfaCmdSbState0    = 0x83u;
constexpr uint8_t  kTfaCmdSbState1    = 0x84u;
constexpr uint8_t  kTfaCmdFwkDiag     = 0x8du;

// Stock libopluspal.so (getAlgorithmVersion @0x11adf0, getSpkInfoAndCheckFeedback @0x1190c4)
// always issues GET_CFG 0x1800B922 with a 52-byte (0x34, 4B-aligned) response buffer.
constexpr uint32_t kTfaRespBufBytes   = 52u;

// Stock SetMemTrack command for SpeakerBoost v > 8.38.0 (libopluspal.so @0x1700b1, 18B -> padded to 20B):
// Requests 4 live items (2 speakers x {Re, F0}):
//   00 80 0b | 00 00 04 | 22 00 00 (SPK1 Re) | 22 00 1d (SPK1 F0) | 22 00 01 (SPK2 Re) | 22 00 1e (SPK2 F0)
constexpr uint8_t kTfaSetMemTrackSpkInfoCmd[18] = {
    0x00u, 0x80u, 0x0bu,
    0x00u, 0x00u, 0x04u,
    0x22u, 0x00u, 0x00u,
    0x22u, 0x00u, 0x1du,
    0x22u, 0x00u, 0x01u,
    0x22u, 0x00u, 0x1eu,
};

// Stock acdb_cal.acdb calibration key 0xEF000000 default group (default media/music playback).
constexpr uint32_t kAcdbDefaultCalKey = 0u;

// ---- Little-endian / big-endian helpers ----
static inline uint16_t rdLe16(const uint8_t *p) {
    return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8));
}

static inline uint32_t rdLe32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

static inline bool cstrEqN(const char *a, const char *b, size_t maxLen) {
    if (!a || !b) return false;
    for (size_t i = 0; i < maxLen; ++i) {
        if (a[i] != b[i]) return false;
        if (a[i] == '\0') return true;
    }
    return false;
}

// ---- Standard IEEE 802.3 CRC32 (matches NXP tfa98xx.cnt header [10..13] over [14..len)) ----
static inline uint32_t crc32Ieee(const uint8_t *data, size_t len) {
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (unsigned b = 0; b < 8u; ++b) {
            uint32_t mask = static_cast<uint32_t>(-static_cast<int32_t>(crc & 1u));
            crc = (crc >> 1) ^ (0xedb88320u & mask);
        }
    }
    return ~crc;
}

// ---- 1. PM3_01 tfa98xx.cnt Parser ----
struct TfaCntHeader {
    uint32_t crcStored;
    uint32_t crcComputed;
    uint16_t ndev;
    uint16_t nprof;
    uint16_t nlive;
};

struct TfaBitfieldOp {
    uint8_t  reg;
    uint8_t  shift;
    uint8_t  width;
    uint16_t mask;   // unshifted mask << shift
    uint16_t value;  // unshifted raw field value (masked to width bits)
    uint16_t rawBf;  // raw cnt field word: (reg<<8)|(shift<<4)|(width-1)
};

static inline bool parseTfaCntHeader(const uint8_t *buf, size_t len, TfaCntHeader *out) {
    if (!buf || !out || len < kCntMinBytes || len > kCntMaxBytes) return false;
    // Magic "PM3_01"
    if (buf[0] != 'P' || buf[1] != 'M' || buf[2] != '3' ||
        buf[3] != '_' || buf[4] != '0' || buf[5] != '1') {
        return false;
    }
    const uint32_t stored = rdLe32(buf + 10u);
    const uint32_t computed = crc32Ieee(buf + 14u, len - 14u);
    if (stored != computed) return false;
    const uint16_t ndev  = rdLe16(buf + 40u);
    const uint16_t nprof = rdLe16(buf + 42u);
    const uint16_t nlive = rdLe16(buf + 44u);
    if (ndev == 0u || ndev > 8u) return false;
    if (46u + static_cast<size_t>(ndev) * 4u > len) return false;
    out->crcStored   = stored;
    out->crcComputed = computed;
    out->ndev        = ndev;
    out->nprof       = nprof;
    out->nlive       = nlive;
    return true;
}

static inline bool decodeBitfieldAt(const uint8_t *buf, size_t len, uint32_t off, TfaBitfieldOp *out) {
    if (!out || off + 4u > len) return false;
    const uint16_t val   = rdLe16(buf + off);
    const uint16_t field = rdLe16(buf + off + 2u);
    const uint8_t  reg   = static_cast<uint8_t>((field >> 8) & 0xffu);
    const uint8_t  shift = static_cast<uint8_t>((field >> 4) & 0x0fu);
    const uint8_t  width = static_cast<uint8_t>((field & 0x0fu) + 1u);
    if (static_cast<unsigned>(shift) + static_cast<unsigned>(width) > 16u) return false;
    const uint16_t fieldMask = (width == 16u) ? 0xffffu : static_cast<uint16_t>((1u << width) - 1u);
    out->reg   = reg;
    out->shift = shift;
    out->width = width;
    out->mask  = static_cast<uint16_t>(fieldMask << shift);
    out->value = static_cast<uint16_t>(val & fieldMask);
    out->rawBf = field;
    return true;
}

static inline bool cntStringEquals(const uint8_t *buf, size_t len, uint32_t dscWord, const char *want) {
    if (!want) return false;
    const uint8_t  type = static_cast<uint8_t>(dscWord >> 24);
    const uint32_t off  = dscWord & 0x00ffffffu;
    if (type != kDscString || off >= len) return false;
    const size_t avail = len - off;
    const size_t limit = avail < 128u ? avail : 128u;
    for (size_t i = 0; i < limit; ++i) {
        const char c = static_cast<char>(buf[off + i]);
        if (c != want[i]) return false;
        if (c == '\0') return true;
    }
    return false;
}

// Extracts all device-level bitfields + enter-profile bitfields (stopping at dscGroup)
// for the given I2C address (e.g. 0x34/"speaker" or 0x35/"speakerR").
// If profileName is nullptr, extracts device-level bitfields only.
static inline bool extractTfaCntDeviceBitfields(const uint8_t *buf, size_t len,
                                                uint8_t i2cAddr, const char *profileName,
                                                TfaBitfieldOp *outOps, uint32_t maxOps,
                                                uint32_t *outCount) {
    if (!outOps || !outCount || maxOps == 0u) return false;
    *outCount = 0u;
    TfaCntHeader hdr{};
    if (!parseTfaCntHeader(buf, len, &hdr)) return false;

    uint32_t devOff = 0u;
    bool foundDev = false;
    for (uint16_t i = 0; i < hdr.ndev; ++i) {
        const uint32_t dsc = rdLe32(buf + 46u + static_cast<size_t>(i) * 4u);
        const uint8_t  dt  = static_cast<uint8_t>(dsc >> 24);
        const uint32_t off = dsc & 0x00ffffffu;
        if (dt != kDscDevice || off + 12u > len) return false;
        const uint8_t devAddr = buf[off + 2u];
        if (devAddr == i2cAddr) {
            devOff = off;
            foundDev = true;
            break;
        }
    }
    if (!foundDev) return false;

    const uint8_t dlen = buf[devOff];
    if (devOff + 12u + static_cast<size_t>(dlen) * 4u > len) return false;

    uint32_t count = 0u;
    uint32_t matchedProfOff = 0u;
    bool foundProf = (profileName == nullptr);

    for (uint8_t k = 0; k < dlen; ++k) {
        const uint32_t item = rdLe32(buf + devOff + 12u + static_cast<size_t>(k) * 4u);
        const uint8_t  it   = static_cast<uint8_t>(item >> 24);
        const uint32_t ioff = item & 0x00ffffffu;
        if (it == kDscGroup) break;
        if (it == kDscBitfield) {
            if (count >= maxOps) return false;
            if (!decodeBitfieldAt(buf, len, ioff, &outOps[count])) return false;
            count++;
        } else if (it == kDscProfile && profileName != nullptr && !foundProf) {
            if (ioff + 8u > len) return false;
            const uint32_t nameDsc = rdLe32(buf + ioff + 4u);
            if (cntStringEquals(buf, len, nameDsc, profileName)) {
                matchedProfOff = ioff;
                foundProf = true;
            }
        }
    }

    if (!foundProf) return false;

    if (profileName != nullptr) {
        const uint8_t plen = buf[matchedProfOff];
        if (matchedProfOff + 8u + static_cast<size_t>(plen) * 4u > len) return false;
        for (uint8_t k = 0; k < plen; ++k) {
            const uint32_t item = rdLe32(buf + matchedProfOff + 8u + static_cast<size_t>(k) * 4u);
            const uint8_t  it   = static_cast<uint8_t>(item >> 24);
            const uint32_t ioff = item & 0x00ffffffu;
            if (it == kDscGroup) break; // stop before exit-profile teardown bitfields
            if (it == kDscBitfield) {
                if (count >= maxOps) return false;
                if (!decodeBitfieldAt(buf, len, ioff, &outOps[count])) return false;
                count++;
            }
        }
    }

    *outCount = count;
    return count > 0u;
}

// ---- 2. Per-unit tfa_cali.bin Parser & SET_RE25C 12B Encoder ----
static inline bool parseTfaCaliBin(const uint8_t *buf, size_t len,
                                   int32_t *outLeftMohm, int32_t *outRightMohm) {
    if (!buf || !outLeftMohm || !outRightMohm || len == 0u || len > 128u) return false;
    int32_t vals[2] = { 0, 0 };
    unsigned found = 0u;
    size_t i = 0u;
    while (i < len && found < 2u) {
        while (i < len && (buf[i] == ' ' || buf[i] == '\t' || buf[i] == '\r' ||
                           buf[i] == '\n' || buf[i] == '\0')) {
            ++i;
        }
        if (i >= len) break;
        if (buf[i] < '0' || buf[i] > '9') return false;
        int64_t acc = 0;
        unsigned digits = 0u;
        while (i < len && buf[i] >= '0' && buf[i] <= '9') {
            acc = acc * 10 + (buf[i] - '0');
            if (acc > 1000000LL) return false;
            ++digits;
            ++i;
        }
        if (digits == 0u) return false;
        vals[found++] = static_cast<int32_t>(acc);
    }
    if (found != 2u) return false;
    if (vals[0] < kR0MinMohm || vals[0] > kR0MaxMohm ||
        vals[1] < kR0MinMohm || vals[1] > kR0MaxMohm) {
        return false;
    }
    *outLeftMohm  = vals[0];
    *outRightMohm = vals[1];
    return true;
}

// Convert impedance in milliohms (e.g. 7400) to SpeakerBoost Q16 fixed-point (e.g. 0x076666).
static inline uint32_t mohmToQ16(int32_t mohm) {
    if (mohm <= 0) return 0u;
    uint64_t q = (static_cast<uint64_t>(mohm) * 65536ULL + 500ULL) / 1000ULL;
    if (q > 0x007fffffULL) q = 0x007fffffULL;
    return static_cast<uint32_t>(q);
}

static inline int32_t q16ToMohm(int32_t q16) {
    int64_t num = static_cast<int64_t>(q16) * 1000LL;
    num += (num >= 0) ? 32768LL : -32768LL;
    return static_cast<int32_t>(num / 65536LL);
}

// Encodes 12-byte SpeakerBoost SET_RE25C message (paramId 0x1800B947):
//   [00 81 05] [L_q16_be24] [R_q16_be24] [00 00 00]
// Matches acdb_cal.acdb P00075 (7400 mOhm -> 008105 076666 076666 000000).
static inline bool encodeSetRe25c(int32_t leftMohm, int32_t rightMohm, uint8_t out12[12]) {
    if (!out12) return false;
    if (leftMohm < kR0MinMohm || leftMohm > kR0MaxMohm ||
        rightMohm < kR0MinMohm || rightMohm > kR0MaxMohm) {
        return false;
    }
    const uint32_t lq = mohmToQ16(leftMohm);
    const uint32_t rq = mohmToQ16(rightMohm);
    out12[0]  = 0x00u;
    out12[1]  = 0x81u;
    out12[2]  = 0x05u;
    out12[3]  = static_cast<uint8_t>((lq >> 16) & 0xffu);
    out12[4]  = static_cast<uint8_t>((lq >> 8) & 0xffu);
    out12[5]  = static_cast<uint8_t>(lq & 0xffu);
    out12[6]  = static_cast<uint8_t>((rq >> 16) & 0xffu);
    out12[7]  = static_cast<uint8_t>((rq >> 8) & 0xffu);
    out12[8]  = static_cast<uint8_t>(rq & 0xffu);
    out12[9]  = 0x00u;
    out12[10] = 0x00u;
    out12[11] = 0x00u;
    return true;
}

// ---- 3. Runtime acdb_cal.acdb Parameter Extractor (CDLU / CDDE / CDDO / POOL) ----
struct AcdbParamSlice {
    uint32_t paramId;
    uint32_t dataOffset; // byte offset inside acdb_cal.acdb buffer
    uint32_t dataSize;   // raw payload bytes
};

struct AcdbChunkSpan {
    uint32_t off;
    uint32_t size;
    bool     found;
};

static inline bool findAcdbCoreChunks(const uint8_t *buf, size_t len,
                                      AcdbChunkSpan *cdlu, AcdbChunkSpan *cdde,
                                      AcdbChunkSpan *cddo, AcdbChunkSpan *pool) {
    if (!buf || !cdlu || !cdde || !cddo || !pool || len < kAcdbMinBytes || len > kAcdbMaxBytes) {
        return false;
    }
    *cdlu = {}; *cdde = {}; *cddo = {}; *pool = {};
    // Top-level ACDB container header: "ACDB" + u32 flags + u32 body_size (== len - 12)
    if (buf[0] != 'A' || buf[1] != 'C' || buf[2] != 'D' || buf[3] != 'B') return false;
    const uint32_t bodySize = rdLe32(buf + 8u);
    if (bodySize == 0u || static_cast<size_t>(bodySize) + 12u > len) return false;
    const size_t end = static_cast<size_t>(bodySize) + 12u;

    size_t pos = 12u;
    unsigned guard = 0u;
    while (pos + 8u <= end && guard < 256u) {
        const uint32_t tag = rdLe32(buf + pos);
        const uint32_t sz  = rdLe32(buf + pos + 4u);
        if (sz > end - (pos + 8u)) return false;
        const uint32_t dataOff = static_cast<uint32_t>(pos + 8u);
        // Little-endian ASCII fourccs: "CDLU", "CDDE", "CDDO", "POOL"
        if (tag == 0x554c4443u)      { cdlu->off = dataOff; cdlu->size = sz; cdlu->found = true; }
        else if (tag == 0x45444443u) { cdde->off = dataOff; cdde->size = sz; cdde->found = true; }
        else if (tag == 0x4f444443u) { cddo->off = dataOff; cddo->size = sz; cddo->found = true; }
        else if (tag == 0x4c4f4f50u) { pool->off = dataOff; pool->size = sz; pool->found = true; }
        pos += 8u + static_cast<size_t>(sz);
        ++guard;
    }
    return cdlu->found && cdde->found && cddo->found && pool->found;
}

// Extracts all calibration parameter slices belonging to `targetIid` (e.g. 0x40cc TFA_RX
// or 0x4032 TFA_TX) from an ACDB file.
// If `wantKeyed` is true, matches CDLU group with num_keys==1 and key_val==calKeyVal
// (e.g. 0xEF000000 = 0 default playback); if false, matches num_keys==0 unconditional group.
static inline bool extractAcdbModuleParams(const uint8_t *buf, size_t len,
                                           uint32_t targetIid, bool wantKeyed, uint32_t calKeyVal,
                                           AcdbParamSlice *outParams, uint32_t maxParams,
                                           uint32_t *outCount) {
    if (!outParams || !outCount || maxParams == 0u) return false;
    *outCount = 0u;

    AcdbChunkSpan cdlu{}, cdde{}, cddo{}, pool{};
    if (!findAcdbCoreChunks(buf, len, &cdlu, &cdde, &cddo, &pool)) return false;

    // 1. Walk CDDE to find the entry containing targetIid.
    uint32_t matchedCddeRel = 0u;
    uint32_t pairCount = 0u;
    bool foundCdde = false;
    size_t pos = cdde.off;
    const size_t cddeEnd = static_cast<size_t>(cdde.off) + cdde.size;
    while (pos + 4u <= cddeEnd) {
        const uint32_t rel = static_cast<uint32_t>(pos - cdde.off);
        const uint32_t cnt = rdLe32(buf + pos);
        if (cnt > 4096u || static_cast<size_t>(cnt) * 8u > cddeEnd - (pos + 4u)) return false;
        for (uint32_t i = 0u; i < cnt; ++i) {
            const uint32_t iid = rdLe32(buf + pos + 4u + static_cast<size_t>(i) * 8u);
            if (iid == targetIid) {
                matchedCddeRel = rel;
                pairCount = cnt;
                foundCdde = true;
                break;
            }
        }
        if (foundCdde) break;
        pos += 4u + static_cast<size_t>(cnt) * 8u;
    }
    if (!foundCdde) return false;

    // 2. Walk CDLU structurally to find matching (cdde_rel, key) -> cddo_rel.
    uint32_t matchedCddoRel = 0u;
    bool foundRow = false;
    size_t cpos = cdlu.off;
    const size_t cdluEnd = static_cast<size_t>(cdlu.off) + cdlu.size;
    while (cpos + 8u <= cdluEnd) {
        const uint32_t numKeys = rdLe32(buf + cpos);
        const uint32_t numRows = rdLe32(buf + cpos + 4u);
        cpos += 8u;
        if (numKeys > 16u || numRows > 4096u) return false;
        const size_t rowBytes = (static_cast<size_t>(numKeys) + 3u) * 4u;
        if (static_cast<size_t>(numRows) * rowBytes > cdluEnd - cpos) return false;
        for (uint32_t r = 0u; r < numRows; ++r) {
            const size_t roff = cpos + static_cast<size_t>(r) * rowBytes;
            const uint32_t rowCdde = rdLe32(buf + roff + static_cast<size_t>(numKeys) * 4u);
            const uint32_t rowCddo = rdLe32(buf + roff + static_cast<size_t>(numKeys) * 4u + 4u);
            if (rowCdde == matchedCddeRel) {
                if (!wantKeyed && numKeys == 0u) {
                    matchedCddoRel = rowCddo;
                    foundRow = true;
                    break;
                }
                if (wantKeyed && numKeys == 1u && rdLe32(buf + roff) == calKeyVal) {
                    matchedCddoRel = rowCddo;
                    foundRow = true;
                    break;
                }
            }
        }
        if (foundRow) break;
        cpos += static_cast<size_t>(numRows) * rowBytes;
    }
    if (!foundRow) return false;

    // 3. Validate CDDO entry and extract POOL offsets for every pair matching targetIid.
    if (matchedCddoRel > cddo.size || cddo.size - matchedCddoRel < 4u) return false;
    const size_t cddoEntry = static_cast<size_t>(cddo.off) + matchedCddoRel;
    const uint32_t cddoCnt = rdLe32(buf + cddoEntry);
    if (cddoCnt != pairCount) return false;
    if (static_cast<size_t>(cddoCnt) * 4u > cddo.size - matchedCddoRel - 4u) return false;

    uint32_t outIdx = 0u;
    const size_t cddePairsBase = static_cast<size_t>(cdde.off) + matchedCddeRel + 4u;
    for (uint32_t i = 0u; i < pairCount; ++i) {
        const uint32_t iid = rdLe32(buf + cddePairsBase + static_cast<size_t>(i) * 8u);
        const uint32_t pid = rdLe32(buf + cddePairsBase + static_cast<size_t>(i) * 8u + 4u);
        if (iid != targetIid) continue;
        const uint32_t poolRel = rdLe32(buf + cddoEntry + 4u + static_cast<size_t>(i) * 4u);
        if (poolRel > pool.size || pool.size - poolRel < 4u) return false;
        const size_t poolEntry = static_cast<size_t>(pool.off) + poolRel;
        const uint32_t psz = rdLe32(buf + poolEntry);
        if (psz == 0u || psz > 65536u || psz > pool.size - poolRel - 4u) return false;
        if (outIdx >= maxParams) return false;
        outParams[outIdx].paramId    = pid;
        outParams[outIdx].dataOffset = static_cast<uint32_t>(poolEntry + 4u);
        outParams[outIdx].dataSize   = psz;
        outIdx++;
    }
    *outCount = outIdx;
    return outIdx > 0u;
}

// ---- 4. Live TFA DSP Telemetry Response Decoders (24-bit big-endian signed words) ----
static inline int32_t decodeBe24Signed(const uint8_t p[3]) {
    uint32_t u = (static_cast<uint32_t>(p[0]) << 16) |
                 (static_cast<uint32_t>(p[1]) << 8) |
                 static_cast<uint32_t>(p[2]);
    if (u & 0x00800000u) u |= 0xff000000u;
    return static_cast<int32_t>(u);
}

// Decodes 3-byte response of `GetApiVersion` (cmd 00 80 fe).
// capi_tfadsp_rx_get_param (0x1800B922) reads starting at +0x1b80 (payload word 0, no status prefix).
// Verified from libtfadsp_sb7_0_rx.so @0x24518: writes 0x082608 -> v8.38.8.
static inline bool decodeTfaApiVersionResp(const uint8_t *buf, size_t len,
                                           uint8_t *outMajor, uint8_t *outMinor, uint8_t *outSub) {
    if (!buf || len < 3u || !outMajor || !outMinor || !outSub) return false;
    *outMajor = buf[0];
    *outMinor = buf[1];
    *outSub   = buf[2];
    return true;
}

// Decodes 6-byte stereo response of `GetRe25C` (cmd 00 81 85 -> Re_L_q16[3], Re_R_q16[3]).
// Verified live on OPD2515 & libtfadsp_sb7_0_rx.so @0x10a54 / @0x13e88:
//   - Byte 0 = 0x00 selects stereo (start=0, count=2); 0x04 selects L only.
//   - Response starts directly at payload word 0 (+0x1b80), no 3-byte status prefix.
static inline bool decodeTfaGetRe25Resp(const uint8_t *buf, size_t len,
                                        int32_t *outLeftMohm, int32_t *outRightMohm) {
    if (!buf || len < 6u || !outLeftMohm || !outRightMohm) return false;
    *outLeftMohm  = q16ToMohm(decodeBe24Signed(buf + 0u));
    *outRightMohm = q16ToMohm(decodeBe24Signed(buf + 3u));
    return true;
}

// Decodes 6-byte stereo pair of signed 24-bit BE words (e.g. 00 81 83, 00 81 84, 00 81 9c, 00 80 8d).
static inline bool decodeTfaPairBe24(const uint8_t *buf, size_t len, int32_t *out0, int32_t *out1) {
    if (!buf || len < 6u || !out0 || !out1) return false;
    *out0 = decodeBe24Signed(buf + 0u);
    *out1 = decodeBe24Signed(buf + 3u);
    return true;
}

struct TfaStateInfo {
    int32_t status;
    int32_t agcGain;
    int32_t limGain;
    int32_t sMax;
    int32_t tempC;
    int32_t statusFlag;
    int32_t x1;
    int32_t x2;
    int32_t reMohm;
    bool    hasRe;
};

// Decodes 24B (00 81 c0) or 27B (00 80 84) response of `tfa98xx_dsp_get_state_info`.
// Word order from NXP TFA2 SpeakerBoost state info:
//   [0] status, [1] agcGain, [2] limGain, [3] sMax, [4] T(degC), [5] statusFlag, [6] X1, [7] X2, ([8] Re)
static inline bool decodeTfaStateInfoResp(const uint8_t *buf, size_t len, TfaStateInfo *out) {
    if (!buf || !out || len < 24u) return false;
    out->status     = decodeBe24Signed(buf + 0u);
    out->agcGain    = decodeBe24Signed(buf + 3u);
    out->limGain    = decodeBe24Signed(buf + 6u);
    out->sMax       = decodeBe24Signed(buf + 9u);
    out->tempC      = decodeBe24Signed(buf + 12u);
    out->statusFlag = decodeBe24Signed(buf + 15u);
    out->x1         = decodeBe24Signed(buf + 18u);
    out->x2         = decodeBe24Signed(buf + 21u);
    out->hasRe      = (len >= 27u);
    out->reMohm     = out->hasRe ? decodeBe24Signed(buf + 24u) : 0;
    return true;
}

struct TfaLiveSpkInfo {
    uint32_t hdr;
    uint32_t r0Mohm[2];
    uint32_t f0Hz[2];
};

// Decodes stock GetMemTrack (00 80 8b 00 -> GET_CFG 0x1800B922 52B) live R0 + F0 response
// for SpeakerBoost v > 8.38.0 (verified against libopluspal.so::chkSpkResultFeedback @0x11966c..0x119708
// and live OPD2515 Android runtime capture):
//   [0..2]  : non-zero header/count word
//   [3..5]  : SPK1 live Re raw24 -> R0_mOhm = (raw24 * 0x03f03f04ULL) >> 32 (= raw24 / 65)
//   [6..8]  : SPK1 live F0 raw24 -> F0_Hz   = raw24 >> 11 (Q11 Hz)
//   [9..11] : SPK2 live Re raw24 -> R0_mOhm = (raw24 * 0x03f03f04ULL) >> 32
//   [12..14]: SPK2 live F0 raw24 -> F0_Hz   = raw24 >> 11
static inline bool decodeTfaMemTrackSpkInfo(const uint8_t *buf, size_t len, TfaLiveSpkInfo *out) {
    if (!buf || !out || len < 15u) return false;
    auto rdBe24u = [](const uint8_t *p) -> uint32_t {
        return (static_cast<uint32_t>(p[0]) << 16) |
               (static_cast<uint32_t>(p[1]) << 8)  |
                static_cast<uint32_t>(p[2]);
    };
    const uint32_t hdr = rdBe24u(buf);
    if (hdr == 0u) return false;
    out->hdr = hdr;
    for (unsigned i = 0u; i < 2u; ++i) {
        const size_t off = 3u + static_cast<size_t>(i) * 6u;
        const uint32_t rawRe = rdBe24u(buf + off);
        const uint32_t rawF0 = rdBe24u(buf + off + 3u);
        out->r0Mohm[i] = static_cast<uint32_t>((static_cast<uint64_t>(rawRe) * 0x03f03f04ULL) >> 32);
        out->f0Hz[i]   = rawF0 >> 11;
    }
    return true;
}

// ---- 5. Stock Orientation -> TFA9866 Stereo Channel-Swap & ACDB CalKey Helpers ----
// Bridges macOS CW CGDisplayRotation orient codes (Opd2515OrientProto.h, Boot #126 verified)
// to stock Android CCW Surface.ROTATION_* degrees used in resourcemanager.xml:
//   macOS orient=0 (0°   Portrait upright,  py=0 at top)        -> Android   0° -> normal (0x01,0x00)
//   macOS orient=1 (90°  CW, menu bar px=0, py=2519 on LEFT)    -> Android 270° -> swap   (0x10,0x00)
//   macOS orient=2 (180° Portrait inverted, py=2519 at top)     -> Android 180° -> swap   (0x10,0x00)
//   macOS orient=3 (270° CW, menu bar px=1679, py=0 on LEFT)    -> Android  90° -> normal (0x01,0x00)
static inline int32_t macOrientToAndroidRotDeg(int32_t macOrient) {
    switch (macOrient) {
    case 0: return 0;
    case 1: return 270;
    case 2: return 180;
    case 3: return 90;
    default: return -1;
    }
}

static inline bool encodeTfaRotationCmdForAndroidDeg(int32_t androidDeg,
                                                     uint8_t out6[6],
                                                     bool *outSwapped = nullptr) {
    if (!out6) return false;
    bool swap = false;
    if (androidDeg == 0 || androidDeg == 90) {
        swap = false;
    } else if (androidDeg == 180 || androidDeg == 270) {
        swap = true;
    } else {
        return false;
    }
    const uint16_t mask = swap ? kTfaRotMaskSwap : kTfaRotMaskNormal;
    out6[0] = 0x00u;
    out6[1] = 0x80u;
    out6[2] = kTfaCmdRotSwap;
    out6[3] = 0x00u;
    out6[4] = static_cast<uint8_t>((mask >> 8) & 0xffu);
    out6[5] = static_cast<uint8_t>(mask & 0xffu);
    if (outSwapped) *outSwapped = swap;
    return true;
}

static inline bool shouldSwapSpeakerChannelsForMacOrient(int32_t macOrient) {
    return (macOrient == 1 || macOrient == 2);
}

static inline bool encodeTfaRotationCmdForMacOrient(int32_t macOrient,
                                                    uint8_t out6[6],
                                                    bool *outSwapped = nullptr) {
    const int32_t androidDeg = macOrientToAndroidRotDeg(macOrient);
    if (androidDeg < 0) return false;
    return encodeTfaRotationCmdForAndroidDeg(androidDeg, out6, outSwapped);
}

// Validates against the 6 calibration key groups present under 0xEF000000 in stock OPD2515 acdb_cal.acdb.
static inline bool isValidAcdbTfaCalKey(uint32_t calKey) {
    return calKey == 0u || calKey == 2u || calKey == 3u ||
           calKey == 4u || calKey == 5u || calKey == 7u;
}

// Lock-free reply ring keyed by (dstPort, token) for synchronous AudioReach GPR waits.
// Prevents concurrent callers sharing the ADSP `adsp_apps` GLINK channel (e.g. rprocThread
// SmartPA S2 on port 0x2002 and Stage6 mic autostart on port 0x2003) from stealing each
// other's GPR responses when commands interleave during boot or hot-toggle.
constexpr uint32_t kGprReplyRingCap = 16u;

struct GprSyncReply {
    uint32_t dstPort;
    uint32_t srcPort;
    uint32_t token;
    uint32_t opcode;
    uint32_t resultOpcode;
    uint32_t status;
    uint32_t handle;
};

struct GprSyncReplySlot {
    uint32_t     seq; // 0 = empty; odd = write in progress; even = committed (count << 1)
    GprSyncReply reply;
};

struct GprSyncReplyRing {
    uint32_t         writeCount;
    GprSyncReplySlot slots[kGprReplyRingCap];
};

static inline uint32_t gprReplyRingCursor(const GprSyncReplyRing *r) {
    if (!r) return 0u;
    return __atomic_load_n(&r->writeCount, __ATOMIC_ACQUIRE);
}

static inline void gprReplyRingPush(GprSyncReplyRing *r, const GprSyncReply *rep) {
    if (!r || !rep) return;
    const uint32_t nextCnt = __atomic_load_n(&r->writeCount, __ATOMIC_RELAXED) + 1u;
    GprSyncReplySlot &slot = r->slots[(nextCnt - 1u) & (kGprReplyRingCap - 1u)];
    const uint32_t oddSeq = (nextCnt << 1u) - 1u;
    __atomic_store_n(&slot.seq, oddSeq, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    slot.reply = *rep;
    __atomic_store_n(&slot.seq, nextCnt << 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&r->writeCount, nextCnt, __ATOMIC_RELEASE);
}

// Searches replies committed strictly after `sinceCursor` for an exact (wantPort, wantToken)
// match. If `wantPort == 0`, matches by `wantToken` alone as a defensive fallback.
static inline bool gprReplyRingFindSince(const GprSyncReplyRing *r, uint32_t sinceCursor,
                                         uint32_t wantPort, uint32_t wantToken,
                                         GprSyncReply *outRep) {
    if (!r) return false;
    const uint32_t cur = __atomic_load_n(&r->writeCount, __ATOMIC_ACQUIRE);
    const uint32_t avail = cur - sinceCursor;
    if (avail == 0u) return false;
    const uint32_t count = avail < kGprReplyRingCap ? avail : kGprReplyRingCap;
    const uint32_t firstCnt = cur - count + 1u;
    for (uint32_t i = 0u; i < count; ++i) {
        const uint32_t c = firstCnt + i;
        const GprSyncReplySlot &slot = r->slots[(c - 1u) & (kGprReplyRingCap - 1u)];
        const uint32_t s1 = __atomic_load_n(&slot.seq, __ATOMIC_ACQUIRE);
        if ((s1 & 1u) != 0u || s1 != (c << 1u)) continue;
        const GprSyncReply snap = slot.reply;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        const uint32_t s2 = __atomic_load_n(&slot.seq, __ATOMIC_ACQUIRE);
        if (s1 != s2) continue;
        if (snap.token == wantToken && (wantPort == 0u || snap.dstPort == wantPort)) {
            if (outRep) *outRep = snap;
            return true;
        }
    }
    return false;
}

} // namespace opd2515_tfa9866_cnt
