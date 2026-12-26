// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real-source Gate C host test (ASan + UBSan) for OPD2515 Smart PA S2 parsers,
// encoders, closed-loop AudioReach GPR builders, and live telemetry decoders.
//
// Compiles the exact production headers & C builders:
//   - board/opd2515/package/Opd2515Tfa9866Cnt.h
//   - board/opd2515/package/qcom/ShengAudioReach.c
//   - board/opd2515/package/qcom/ShengGpr.c

#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <vector>

#include "../board/opd2515/package/Opd2515Tfa9866Cnt.h"
#include "../board/opd2515/package/qcom/ShengAudioReach.h"
#include "../board/opd2515/package/qcom/ShengGpr.h"

using namespace opd2515_tfa9866_cnt;

static void pushLe16(std::vector<uint8_t> &v, uint16_t x) {
    v.push_back(static_cast<uint8_t>(x & 0xffu));
    v.push_back(static_cast<uint8_t>((x >> 8) & 0xffu));
}

static void pushLe32(std::vector<uint8_t> &v, uint32_t x) {
    v.push_back(static_cast<uint8_t>(x & 0xffu));
    v.push_back(static_cast<uint8_t>((x >> 8) & 0xffu));
    v.push_back(static_cast<uint8_t>((x >> 16) & 0xffu));
    v.push_back(static_cast<uint8_t>((x >> 24) & 0xffu));
}

static void patchLe32(std::vector<uint8_t> &v, size_t off, uint32_t x) {
    v[off + 0] = static_cast<uint8_t>(x & 0xffu);
    v[off + 1] = static_cast<uint8_t>((x >> 8) & 0xffu);
    v[off + 2] = static_cast<uint8_t>((x >> 16) & 0xffu);
    v[off + 3] = static_cast<uint8_t>((x >> 24) & 0xffu);
}

static void testCrc32Golden() {
    // Independent RFC / IEEE 802.3 standard check vector: CRC32("123456789") == 0xCBF43926
    const uint8_t msg[9] = { '1','2','3','4','5','6','7','8','9' };
    assert(crc32Ieee(msg, sizeof(msg)) == 0xcbf43926u);
    assert(crc32Ieee(msg, 0u) == 0x00000000u);
}

static std::vector<uint8_t> buildSyntheticCnt() {
    // Build a valid PM3_01 container with 2 devices (0x34 "speaker", 0x35 "speakerR"),
    // device bitfields + enter-profile bitfields + exit-profile bitfields after dscGroup.
    std::vector<uint8_t> c(46 + 8, 0);
    memcpy(c.data(), "PM3_01", 6);
    c[40] = 2; c[41] = 0; // ndev = 2
    c[42] = 2; c[43] = 0; // nprof = 2

    auto addString = [&](const char *s) -> uint32_t {
        uint32_t off = static_cast<uint32_t>(c.size());
        while (*s) c.push_back(static_cast<uint8_t>(*s++));
        c.push_back(0);
        return (static_cast<uint32_t>(kDscString) << 24) | off;
    };
    auto addBf = [&](uint8_t reg, uint8_t shift, uint8_t width, uint16_t val) -> uint32_t {
        uint32_t off = static_cast<uint32_t>(c.size());
        uint16_t fld = static_cast<uint16_t>((static_cast<uint16_t>(reg) << 8) |
                                             ((shift & 0xfu) << 4) |
                                             ((width - 1u) & 0xfu));
        pushLe16(c, val);
        pushLe16(c, fld);
        return (static_cast<uint32_t>(kDscBitfield) << 24) | off;
    };

    uint32_t sDev0   = addString("L");
    uint32_t sDev1   = addString("R");
    uint32_t sProf0  = addString("speaker");
    uint32_t sProf1  = addString("speakerR");

    // Device 0 bitfields: 0x20[12:4b]=2, 0x22[0:4b]=0
    uint32_t bf0a = addBf(0x20, 12, 4, 2);
    uint32_t bf0b = addBf(0x22, 0, 4, 0);
    // Profile "speaker" enter bitfield: 0x00[4:1b]=1, then dscGroup, then exit bitfield 0x00[4:1b]=0
    uint32_t bfP0Enter = addBf(0x00, 4, 1, 1);
    uint32_t bfP0Exit  = addBf(0x00, 4, 1, 0);
    uint32_t prof0Off = static_cast<uint32_t>(c.size());
    c.push_back(3); c.push_back(0); c.push_back(0); c.push_back(0); // plen = 3
    pushLe32(c, sProf0);
    pushLe32(c, bfP0Enter);
    pushLe32(c, static_cast<uint32_t>(kDscGroup) << 24);
    pushLe32(c, bfP0Exit);

    // Device 1 bitfields: 0x20[12:4b]=2, 0x22[0:4b]=1
    uint32_t bf1a = addBf(0x20, 12, 4, 2);
    uint32_t bf1b = addBf(0x22, 0, 4, 1);
    uint32_t bfP1Enter = addBf(0x5f, 5, 5, 7);
    uint32_t prof1Off = static_cast<uint32_t>(c.size());
    c.push_back(2); c.push_back(0); c.push_back(0); c.push_back(0);
    pushLe32(c, sProf1);
    pushLe32(c, bfP1Enter);
    pushLe32(c, static_cast<uint32_t>(kDscGroup) << 24);

    // DEV0 @ 0x34
    uint32_t dev0Off = static_cast<uint32_t>(c.size());
    c.push_back(3); c.push_back(0); c.push_back(0x34); c.push_back(0);
    pushLe32(c, 0);
    pushLe32(c, sDev0);
    pushLe32(c, bf0a);
    pushLe32(c, bf0b);
    pushLe32(c, (static_cast<uint32_t>(kDscProfile) << 24) | prof0Off);

    // DEV1 @ 0x35
    uint32_t dev1Off = static_cast<uint32_t>(c.size());
    c.push_back(3); c.push_back(0); c.push_back(0x35); c.push_back(0);
    pushLe32(c, 0);
    pushLe32(c, sDev1);
    pushLe32(c, bf1a);
    pushLe32(c, bf1b);
    pushLe32(c, (static_cast<uint32_t>(kDscProfile) << 24) | prof1Off);

    patchLe32(c, 46, (static_cast<uint32_t>(kDscDevice) << 24) | dev0Off);
    patchLe32(c, 50, (static_cast<uint32_t>(kDscDevice) << 24) | dev1Off);

    uint32_t crc = crc32Ieee(c.data() + 14, c.size() - 14);
    patchLe32(c, 10, crc);
    return c;
}

static void testCntParser() {
    std::vector<uint8_t> cnt = buildSyntheticCnt();
    TfaCntHeader hdr{};
    assert(parseTfaCntHeader(cnt.data(), cnt.size(), &hdr));
    assert(hdr.ndev == 2u);

    // Extract DEV0 (0x34) + "speaker": must get 2 dev bitfields + 1 enter-profile bitfield (NOT exit!)
    TfaBitfieldOp ops[16]{};
    uint32_t n = 0;
    assert(extractTfaCntDeviceBitfields(cnt.data(), cnt.size(), 0x34u, "speaker", ops, 16u, &n));
    assert(n == 3u);
    assert(ops[0].reg == 0x20u && ops[0].shift == 12u && ops[0].width == 4u && ops[0].mask == 0xf000u && ops[0].value == 2u);
    assert(ops[1].reg == 0x22u && ops[1].shift == 0u  && ops[1].width == 4u && ops[1].mask == 0x000fu && ops[1].value == 0u);
    assert(ops[2].reg == 0x00u && ops[2].shift == 4u  && ops[2].width == 1u && ops[2].mask == 0x0010u && ops[2].value == 1u);

    // Extract DEV1 (0x35) + "speakerR"
    assert(extractTfaCntDeviceBitfields(cnt.data(), cnt.size(), 0x35u, "speakerR", ops, 16u, &n));
    assert(n == 3u);
    assert(ops[1].reg == 0x22u && ops[1].value == 1u);
    assert(ops[2].reg == 0x5fu && ops[2].shift == 5u && ops[2].width == 5u && ops[2].mask == 0x03e0u && ops[2].value == 7u);

    // Fail-closed: unknown address, unknown profile, corrupted CRC, bad magic, truncated buffer
    assert(!extractTfaCntDeviceBitfields(cnt.data(), cnt.size(), 0x36u, "speaker", ops, 16u, &n));
    assert(!extractTfaCntDeviceBitfields(cnt.data(), cnt.size(), 0x34u, "missing", ops, 16u, &n));
    assert(!extractTfaCntDeviceBitfields(cnt.data(), cnt.size(), 0x34u, "speaker", ops, 2u, &n)); // capacity overflow

    std::vector<uint8_t> badCrc = cnt;
    badCrc.back() ^= 0x01u;
    assert(!parseTfaCntHeader(badCrc.data(), badCrc.size(), &hdr));

    std::vector<uint8_t> badMagic = cnt;
    badMagic[0] = 'X';
    assert(!parseTfaCntHeader(badMagic.data(), badMagic.size(), &hdr));

    assert(!parseTfaCntHeader(cnt.data(), 40u, &hdr));
}

static void testCaliAndRe25c() {
    int32_t l = 0, r = 0;
    const char *good = "      7100      6850";
    assert(parseTfaCaliBin(reinterpret_cast<const uint8_t *>(good), strlen(good), &l, &r));
    assert(l == 7100 && r == 6850);

    // Exact bounds [5900, 8100]
    const char *lo = "5900 8100\n";
    assert(parseTfaCaliBin(reinterpret_cast<const uint8_t *>(lo), strlen(lo), &l, &r));
    assert(l == 5900 && r == 8100);

    // Out of bounds / corrupt fail closed
    const char *tooLow  = "5899 6800";
    const char *tooHigh = "6800 8101";
    const char *oneVal  = "6800";
    const char *garbage = "6800 abc";
    assert(!parseTfaCaliBin(reinterpret_cast<const uint8_t *>(tooLow),  strlen(tooLow),  &l, &r));
    assert(!parseTfaCaliBin(reinterpret_cast<const uint8_t *>(tooHigh), strlen(tooHigh), &l, &r));
    assert(!parseTfaCaliBin(reinterpret_cast<const uint8_t *>(oneVal),  strlen(oneVal),  &l, &r));
    assert(!parseTfaCaliBin(reinterpret_cast<const uint8_t *>(garbage), strlen(garbage), &l, &r));

    // Independent golden vector from acdb_cal.acdb P00075: 7400 mOhm -> 008105 076666 076666 000000
    uint8_t msg[12]{};
    assert(encodeSetRe25c(7400, 7400, msg));
    const uint8_t expect7400[12] = { 0x00, 0x81, 0x05, 0x07, 0x66, 0x66, 0x07, 0x66, 0x66, 0x00, 0x00, 0x00 };
    assert(memcmp(msg, expect7400, 12) == 0);

    // 6800 mOhm -> round(6.8 * 65536) = 445645 = 0x06cccd
    assert(encodeSetRe25c(6800, 6800, msg));
    const uint8_t expect6800[12] = { 0x00, 0x81, 0x05, 0x06, 0xcc, 0xcd, 0x06, 0xcc, 0xcd, 0x00, 0x00, 0x00 };
    assert(memcmp(msg, expect6800, 12) == 0);

    assert(!encodeSetRe25c(5000, 6800, msg));
    assert(q16ToMohm(0x076666) == 7400);
}

static std::vector<uint8_t> buildSyntheticAcdb() {
    // Minimal valid ACDB container with CDLU, CDDE, CDDO, POOL containing:
    //  - Keyed TFA_RX (iid=0x40cc, key=0 -> 2 params; key=2 -> 2 params)
    //  - Unconditional TFA_TX (iid=0x4032 -> 1 param)
    std::vector<uint8_t> pool, cdde, cddo, cdlu;

    auto addPool = [&](const std::vector<uint8_t> &payload) -> uint32_t {
        uint32_t rel = static_cast<uint32_t>(pool.size());
        pushLe32(pool, static_cast<uint32_t>(payload.size()));
        pool.insert(pool.end(), payload.begin(), payload.end());
        return rel;
    };

    uint32_t pEnable  = addPool({ 0x01, 0x00, 0x00, 0x00 });
    uint32_t pRe25Key0 = addPool({ 0x00, 0x81, 0x05, 0x07, 0x66, 0x66, 0x07, 0x66, 0x66, 0x00, 0x00, 0x00 });
    uint32_t pRe25Key2 = addPool({ 0x00, 0x81, 0x05, 0x06, 0xcc, 0xcd, 0x06, 0xcc, 0xcd, 0x00, 0x00, 0x00 });

    // CDDE entry 0: TFA_RX (2 pairs)
    uint32_t cddeRxRel = static_cast<uint32_t>(cdde.size());
    pushLe32(cdde, 2u);
    pushLe32(cdde, kAcdbIidTfaRx); pushLe32(cdde, kTfaParamEnable);
    pushLe32(cdde, kAcdbIidTfaRx); pushLe32(cdde, kTfaParamSetRe25c);

    // CDDE entry 1: TFA_TX (1 pair)
    uint32_t cddeTxRel = static_cast<uint32_t>(cdde.size());
    pushLe32(cdde, 1u);
    pushLe32(cdde, kAcdbIidTfaTx); pushLe32(cdde, kTfaParamEnable);

    // CDDO entries
    uint32_t cddoRxKey0 = static_cast<uint32_t>(cddo.size());
    pushLe32(cddo, 2u); pushLe32(cddo, pEnable); pushLe32(cddo, pRe25Key0);

    uint32_t cddoRxKey2 = static_cast<uint32_t>(cddo.size());
    pushLe32(cddo, 2u); pushLe32(cddo, pEnable); pushLe32(cddo, pRe25Key2);

    uint32_t cddoTx = static_cast<uint32_t>(cddo.size());
    pushLe32(cddo, 1u); pushLe32(cddo, pEnable);

    // CDLU group 0: num_keys=1, num_rows=2 (key=0, key=2)
    pushLe32(cdlu, 1u); pushLe32(cdlu, 2u);
    pushLe32(cdlu, 0u); pushLe32(cdlu, cddeRxRel); pushLe32(cdlu, cddoRxKey0); pushLe32(cdlu, 0u);
    pushLe32(cdlu, 2u); pushLe32(cdlu, cddeRxRel); pushLe32(cdlu, cddoRxKey2); pushLe32(cdlu, 0u);

    // CDLU group 1: num_keys=0, num_rows=1 (TFA_TX)
    pushLe32(cdlu, 0u); pushLe32(cdlu, 1u);
    pushLe32(cdlu, cddeTxRel); pushLe32(cdlu, cddoTx); pushLe32(cdlu, 0u);

    std::vector<uint8_t> out;
    auto addChunk = [&](const char tag[4], const std::vector<uint8_t> &body) {
        out.insert(out.end(), tag, tag + 4);
        pushLe32(out, static_cast<uint32_t>(body.size()));
        out.insert(out.end(), body.begin(), body.end());
    };
    out.insert(out.end(), { 'A','C','D','B', 0,0,0,0, 0,0,0,0 });
    addChunk("CDLU", cdlu);
    addChunk("CDDE", cdde);
    addChunk("CDDO", cddo);
    addChunk("POOL", pool);
    patchLe32(out, 8, static_cast<uint32_t>(out.size() - 12u));
    return out;
}

static void testAcdbExtractor() {
    std::vector<uint8_t> acdb = buildSyntheticAcdb();
    AcdbParamSlice slices[8]{};
    uint32_t n = 0;

    assert(extractAcdbModuleParams(acdb.data(), acdb.size(), kAcdbIidTfaRx, true, 0u, slices, 8u, &n));
    assert(n == 2u);
    assert(slices[0].paramId == kTfaParamEnable && slices[0].dataSize == 4u);
    assert(slices[1].paramId == kTfaParamSetRe25c && slices[1].dataSize == 12u);
    assert(acdb[slices[1].dataOffset + 3] == 0x07u);

    assert(extractAcdbModuleParams(acdb.data(), acdb.size(), kAcdbIidTfaRx, true, 2u, slices, 8u, &n));
    assert(n == 2u && acdb[slices[1].dataOffset + 3] == 0x06u);

    assert(extractAcdbModuleParams(acdb.data(), acdb.size(), kAcdbIidTfaTx, false, 0u, slices, 8u, &n));
    assert(n == 1u && slices[0].paramId == kTfaParamEnable && slices[0].dataSize == 4u);

    // Fail-closed: missing key, missing iid, bad header, truncated
    assert(!extractAcdbModuleParams(acdb.data(), acdb.size(), kAcdbIidTfaRx, true, 99u, slices, 8u, &n));
    assert(!extractAcdbModuleParams(acdb.data(), acdb.size(), 0x9999u, false, 0u, slices, 8u, &n));
    std::vector<uint8_t> bad = acdb;
    bad[0] = 'Z';
    assert(!extractAcdbModuleParams(bad.data(), bad.size(), kAcdbIidTfaTx, false, 0u, slices, 8u, &n));
    assert(!extractAcdbModuleParams(acdb.data(), acdb.size() - 5u, kAcdbIidTfaTx, false, 0u, slices, 8u, &n));
}

static void testTelemetryDecoders() {
    // Regression lock: libtfadsp_sb7_0_rx.so jump table @0x3fce8 (0x13efc + 0x2bdec):
    //   idx 0x03 (0x83) -> @0x14020, idx 0x04 (0x84) -> @0x14060,
    //   idx 0x05 (0x85) -> @0x140a0 (TFADSP_FeatureExtract_GetRe0, matching 0x05 SetRe25C).
    assert(kTfaCmdApiVersion == 0xfeu);
    assert(kTfaCmdGetRe25c   == 0x85u);
    assert(kTfaCmdSbState0   == 0x83u);
    assert(kTfaCmdSbState1   == 0x84u);
    assert(kTfaCmdFwkDiag    == 0x8du);

    // Negative 24-bit signed check: 0xFFFFFE == -2
    const uint8_t neg2[3] = { 0xff, 0xff, 0xfe };
    assert(decodeBe24Signed(neg2) == -2);

    // GetApiVersion (00 80 fe): libtfadsp_sb7_0_rx.so @0x24518 returns 0x082608 -> v8.38.8
    const uint8_t apiVer[3] = { 0x08, 0x26, 0x08 };
    uint8_t maj = 0, min = 0, sub = 0;
    assert(decodeTfaApiVersionResp(apiVer, sizeof(apiVer), &maj, &min, &sub));
    assert(maj == 8u && min == 38u && sub == 8u);
    assert(!decodeTfaApiVersionResp(apiVer, 2u, &maj, &min, &sub));

    // GetRe25C (00 81 85) 6-byte direct payload (+0x1b80, verified on OPD2515):
    // L=7100 mOhm (round(7.100*65536)=465306=0x07199a), R=6850 mOhm (round(6.850*65536)=448922=0x06d99a)
    const uint8_t re25[6] = { 0x07,0x19,0x9a, 0x06,0xd9,0x9a };
    int32_t l = 0, r = 0;
    assert(decodeTfaGetRe25Resp(re25, sizeof(re25), &l, &r));
    assert(l == 7100 && r == 6850);
    assert(!decodeTfaGetRe25Resp(re25, 5u, &l, &r));

    int32_t p0 = 0, p1 = 0;
    assert(decodeTfaPairBe24(re25, sizeof(re25), &p0, &p1));
    assert(p0 == 0x07199a && p1 == 0x06d99a);
    assert(!decodeTfaPairBe24(re25, 5u, &p0, &p1));

    // StateInfo 27B response: status=0, agc=100, lim=200, sMax=300, temp=34 C, flag=1, x1=5, x2=6, re=7120
    uint8_t si[27]{};
    auto setBe24 = [&](size_t off, int32_t v) {
        si[off + 0] = static_cast<uint8_t>((v >> 16) & 0xff);
        si[off + 1] = static_cast<uint8_t>((v >> 8) & 0xff);
        si[off + 2] = static_cast<uint8_t>(v & 0xff);
    };
    setBe24(0, 0); setBe24(3, 100); setBe24(6, 200); setBe24(9, 300);
    setBe24(12, 34); setBe24(15, 1); setBe24(18, 5); setBe24(21, 6); setBe24(24, 7120);
    TfaStateInfo info{};
    assert(decodeTfaStateInfoResp(si, sizeof(si), &info));
    assert(info.status == 0 && info.tempC == 34 && info.hasRe && info.reMohm == 7120);
    assert(decodeTfaStateInfoResp(si, 24u, &info) && !info.hasRe);
    assert(!decodeTfaStateInfoResp(si, 23u, &info));

    // Stock live MemTrack R0 + F0 decoder (libopluspal.so::chkSpkResultFeedback @0x11966c..0x119708):
    // Independent golden vector verified against live OPD2515 Android runtime capture:
    //   SPK1 R0=7625 mOhm (rawRe = 7625 * 65 = 495625 = 0x079009), F0=847 Hz (rawF0 = 847 << 11 = 0x1a7800)
    //   SPK2 R0=7456 mOhm (rawRe = 7456 * 65 = 484640 = 0x076520), F0=827 Hz (rawF0 = 827 << 11 = 0x19d800)
    {
        const uint8_t mtResp[15] = {
            0x00, 0x00, 0x04, // hdr = 4 items
            0x07, 0x90, 0x09, // SPK1 Re
            0x1a, 0x78, 0x00, // SPK1 F0
            0x07, 0x65, 0x20, // SPK2 Re
            0x19, 0xd8, 0x00, // SPK2 F0
        };
        TfaLiveSpkInfo spk{};
        assert(decodeTfaMemTrackSpkInfo(mtResp, sizeof(mtResp), &spk));
        assert(spk.hdr == 4u);
        assert(spk.r0Mohm[0] == 7625u && spk.f0Hz[0] == 847u);
        assert(spk.r0Mohm[1] == 7456u && spk.f0Hz[1] == 827u);
        // Fail-closed: zero header or truncated response rejected
        uint8_t badHdr[15]{};
        assert(!decodeTfaMemTrackSpkInfo(badHdr, sizeof(badHdr), &spk));
        assert(!decodeTfaMemTrackSpkInfo(mtResp, 14u, &spk));
    }
}

static void testAudioReachS2Builders() {
    uint8_t pkt[GPR_MAX_PACKET]{};
    GprPacket g{};

    uint32_t n = ar_open_tfa_speaker_device(pkt, sizeof(pkt), 0x2002u, 1u);
    assert(n > 0u && gpr_decode(pkt, n, &g) == GprOk && g.opcode == AR_OP_GRAPH_OPEN && g.dst_port == AR_APM_IID);

    n = ar_open_tfa_vi_tx_device(pkt, sizeof(pkt), 0x2002u, 2u);
    assert(n > 0u && gpr_decode(pkt, n, &g) == GprOk && g.opcode == AR_OP_GRAPH_OPEN && g.dst_port == AR_APM_IID);

    n = ar_open_tfa_playback_stream(pkt, sizeof(pkt), 0x2002u, 3u);
    assert(n > 0u && gpr_decode(pkt, n, &g) == GprOk && g.opcode == AR_OP_GRAPH_OPEN);

    n = ar_config_tfa_playback_stream(pkt, sizeof(pkt), 0x2002u, 4u);
    assert(n > 0u && gpr_decode(pkt, n, &g) == GprOk && g.opcode == AR_OP_SET_CFG);

    n = ar_config_tfa_vi_tx_device(pkt, sizeof(pkt), 0x2002u, 5u, 1u);
    assert(n > 0u && gpr_decode(pkt, n, &g) == GprOk && g.opcode == AR_OP_SET_CFG);

    // OOB param pack matches stock libopluspal.so::payloadDspCmd (@0x11ac04..0x11ac94):
    // param_size is 4B-aligned (zero-padded), total OOB block is 8B-aligned:
    //   3B cmd -> param_size=4, total=24
    uint8_t oob[96]{};
    const uint8_t cmd3[3] = { 0x00, 0x80, 0xfe };
    uint32_t pn = ar_pack_param_oob(oob, sizeof(oob), AR_IID_SPEAKER_TFA_RX, kTfaParamCmd, cmd3, 3u);
    assert(pn == 24u);
    assert(rdLe32(oob + 0u) == AR_IID_SPEAKER_TFA_RX);
    assert(rdLe32(oob + 4u) == kTfaParamCmd);
    assert(rdLe32(oob + 8u) == 4u);
    assert(oob[16] == 0x00u && oob[17] == 0x80u && oob[18] == 0xfeu && oob[19] == 0x00u);

    // 6-byte rotation swap command (00 80 3e 00 10 00) packs with 4B-aligned param_size=8, total=24
    uint8_t rotCmd[6]{};
    bool swapped = false;
    assert(encodeTfaRotationCmdForMacOrient(1, rotCmd, &swapped) && swapped);
    uint32_t pnRot = ar_pack_param_oob(oob, sizeof(oob), AR_IID_SPEAKER_TFA_RX, kTfaParamCmd, rotCmd, 6u);
    assert(pnRot == 24u);
    assert(rdLe32(oob + 8u) == 8u);
    assert(oob[16] == 0x00u && oob[17] == 0x80u && oob[18] == 0x3eu &&
           oob[19] == 0x00u && oob[20] == 0x10u && oob[21] == 0x00u &&
           oob[22] == 0x00u && oob[23] == 0x00u);

    // 18-byte SetMemTrack command packs with 4B-aligned param_size=20, 8B-aligned total=40
    uint32_t pnMt = ar_pack_param_oob(oob, sizeof(oob), AR_IID_SPEAKER_TFA_RX, kTfaParamCmd,
                                      kTfaSetMemTrackSpkInfoCmd, sizeof(kTfaSetMemTrackSpkInfoCmd));
    assert(pnMt == 40u);
    assert(rdLe32(oob + 8u) == 20u);
    assert(oob[16] == 0x00u && oob[17] == 0x80u && oob[18] == 0x0bu && oob[21] == 0x04u);

    // 52-byte GET_CFG 0x1800B922 buffer packs with param_size=52, 8B-aligned total=72
    uint32_t pnRsp = ar_pack_param_oob(oob, sizeof(oob), AR_IID_SPEAKER_TFA_RX, kTfaParamResp,
                                       nullptr, kTfaRespBufBytes);
    assert(pnRsp == 72u);
    assert(rdLe32(oob + 8u) == 52u);

    n = ar_set_cfg_oob(pkt, sizeof(pkt), 0x2002u, AR_APM_IID, 6u, 0x120018000ULL, 0xdeadbeefu, pn);
    assert(n == GPR_HEADER_BYTES + 16u && gpr_decode(pkt, n, &g) == GprOk && g.opcode == AR_OP_SET_CFG);

    n = ar_get_cfg_oob(pkt, sizeof(pkt), 0x2002u, AR_APM_IID, 7u, 0x120019000ULL, 0xdeadbeefu, 32u);
    assert(n == GPR_HEADER_BYTES + 16u && gpr_decode(pkt, n, &g) == GprOk && g.opcode == AR_OP_GET_CFG);

    // Verify ar_parse decodes AR_OP_GET_CFG_RSP (0x02001000) and keeps GPR_OP_APM_SPF_STATE (0x02001007) distinct
    {
        uint8_t rsp[GPR_HEADER_BYTES + 4u]{};
        uint32_t total = sizeof(rsp);
        uint32_t hdr = (GPR_VERSION & 0xfu) | ((GPR_HEADER_BYTES / 4u) << 4) | (total << 8);
        auto wr32 = [&](size_t off, uint32_t v) {
            rsp[off+0] = v & 0xffu; rsp[off+1] = (v>>8)&0xffu; rsp[off+2] = (v>>16)&0xffu; rsp[off+3] = (v>>24)&0xffu;
        };
        wr32(0, hdr); wr32(4, GPR_DOMAIN_APPS | (GPR_DOMAIN_ADSP << 8));
        wr32(8, AR_APM_IID); wr32(12, 0x2002u); wr32(16, 7u); wr32(20, AR_OP_GET_CFG_RSP); wr32(24, 0u);
        ArAnswer ans{};
        assert(ar_parse(rsp, total, &ans) == ArBasicResult);
        assert(ans.result_opcode == AR_OP_GET_CFG && ans.status == 0u);

        wr32(20, GPR_OP_APM_SPF_STATE); wr32(24, 1u);
        assert(ar_parse(rsp, total, &ans) == ArFrameworkState);
        assert(ans.status == 1u);
    }
}

static void testGprReplyMatching() {
    GprSyncReplyRing ring{};
    GprSyncReply out{};
    assert(gprReplyRingCursor(&ring) == 0u);
    assert(!gprReplyRingFindSince(&ring, 0u, 0x2002u, 219u, &out));

    // Reproduce exact interleaved early-boot race between rproc SmartPA (port 0x2002, tok=219)
    // and Stage6 mic autostart (port 0x2003, tok=807..810) sharing ADSP `adsp_apps`.
    const uint32_t c0 = gprReplyRingCursor(&ring);
    const GprSyncReply mic807 = { 0x2003u, AR_APM_IID, 807u, GPR_OP_BASIC_RESULT, AR_OP_SET_CFG,       0u, 0u };
    const GprSyncReply mic808 = { 0x2003u, AR_APM_IID, 808u, GPR_OP_BASIC_RESULT, AR_OP_GRAPH_PREPARE, 0u, 0u };
    const GprSyncReply mic809 = { 0x2003u, AR_APM_IID, 809u, GPR_OP_BASIC_RESULT, AR_OP_GRAPH_START,   0u, 0u };
    const GprSyncReply tfa219 = { 0x2002u, AR_APM_IID, 219u, GPR_OP_BASIC_RESULT, AR_OP_GRAPH_OPEN,    0u, 0u };
    const GprSyncReply dupPort = { 0x2004u, AR_APM_IID, 219u, GPR_OP_BASIC_RESULT, AR_OP_GRAPH_CLOSE,  1u, 0u };

    gprReplyRingPush(&ring, &mic807);
    gprReplyRingPush(&ring, &mic808);
    gprReplyRingPush(&ring, &mic809);
    // SmartPA waiting on (0x2002, 219) must NOT match interleaved mic replies on 0x2003.
    assert(!gprReplyRingFindSince(&ring, c0, 0x2002u, 219u, &out));
    // Same token on a different port (0x2004) must NOT cross-match 0x2002.
    gprReplyRingPush(&ring, &dupPort);
    assert(!gprReplyRingFindSince(&ring, c0, 0x2002u, 219u, &out));
    // Stage6 mic waiting on (0x2003, 808) matches its own reply cleanly.
    assert(gprReplyRingFindSince(&ring, c0, 0x2003u, 808u, &out));
    assert(out.dstPort == 0x2003u && out.token == 808u && out.resultOpcode == AR_OP_GRAPH_PREPARE);

    // Once SmartPA's real reply arrives, (0x2002, 219) matches with exact opcode/status.
    gprReplyRingPush(&ring, &tfa219);
    assert(gprReplyRingFindSince(&ring, c0, 0x2002u, 219u, &out));
    assert(out.dstPort == 0x2002u && out.token == 219u && out.resultOpcode == AR_OP_GRAPH_OPEN && out.status == 0u);

    // Stale replies committed at or before sinceCursor must not match new waits.
    const uint32_t c1 = gprReplyRingCursor(&ring);
    assert(!gprReplyRingFindSince(&ring, c1, 0x2002u, 219u, &out));

    // Ring wrap-around (> kGprReplyRingCap pushes) preserves the latest kGprReplyRingCap entries.
    for (uint32_t i = 1u; i <= 24u; ++i) {
        GprSyncReply r = { 0x2002u, AR_APM_IID, 1000u + i, GPR_OP_BASIC_RESULT, AR_OP_SET_CFG, i & 1u, i };
        gprReplyRingPush(&ring, &r);
    }
    assert(!gprReplyRingFindSince(&ring, c1, 0x2002u, 1001u, &out)); // overwritten by wrap
    assert(gprReplyRingFindSince(&ring, c1, 0x2002u, 1024u, &out));
    assert(out.handle == 24u && out.status == 0u);
    assert(gprReplyRingFindSince(&ring, c1, 0x2002u, 1009u, &out)); // oldest surviving slot (24-16+1=9)
    assert(out.handle == 9u && out.status == 1u);

    // Null-safety fail-closed
    assert(gprReplyRingCursor(nullptr) == 0u);
    assert(!gprReplyRingFindSince(nullptr, 0u, 0x2002u, 1u, &out));
}

static void testRotationSwapAndCalKey() {
    // Independent golden vectors from stock OPD2515 resourcemanager.xml (<smartpa_rotation_cmd_mapping>)
    // + libtfadsp_sb7_0_rx.so (@0x102e4..0x102f8, @0x1078c..0x107a0, @0xfde0..0x10018)
    // + Opd2515OrientProto.h (Boot #126 hardware-verified CW macOS <-> CCW Android rotation bridge):
    //   macOS 0 (0° Portrait upright)   -> Android   0° -> cmds="0x01,0x00" (normal)
    //   macOS 1 (90° CW, px=0 top)      -> Android 270° -> cmds="0x10,0x00" (swapped!)
    //   macOS 2 (180° Portrait upside)  -> Android 180° -> cmds="0x10,0x00" (swapped!)
    //   macOS 3 (270° CW, px=1679 top)  -> Android  90° -> cmds="0x01,0x00" (normal!)
    assert(macOrientToAndroidRotDeg(0) == 0);
    assert(macOrientToAndroidRotDeg(1) == 270);
    assert(macOrientToAndroidRotDeg(2) == 180);
    assert(macOrientToAndroidRotDeg(3) == 90);
    assert(macOrientToAndroidRotDeg(-1) == -1);
    assert(macOrientToAndroidRotDeg(4) == -1);

    const uint8_t expectNormal[6] = { 0x00, 0x80, 0x3e, 0x00, 0x01, 0x00 };
    const uint8_t expectSwap[6]   = { 0x00, 0x80, 0x3e, 0x00, 0x10, 0x00 };
    uint8_t cmd[6]{};
    bool swapped = false;

    assert(encodeTfaRotationCmdForMacOrient(0, cmd, &swapped) && !swapped && memcmp(cmd, expectNormal, 6) == 0);
    assert(encodeTfaRotationCmdForMacOrient(1, cmd, &swapped) &&  swapped && memcmp(cmd, expectSwap,   6) == 0);
    assert(encodeTfaRotationCmdForMacOrient(2, cmd, &swapped) &&  swapped && memcmp(cmd, expectSwap,   6) == 0);
    assert(encodeTfaRotationCmdForMacOrient(3, cmd, &swapped) && !swapped && memcmp(cmd, expectNormal, 6) == 0);
    assert(!shouldSwapSpeakerChannelsForMacOrient(0));
    assert( shouldSwapSpeakerChannelsForMacOrient(1));
    assert( shouldSwapSpeakerChannelsForMacOrient(2));
    assert(!shouldSwapSpeakerChannelsForMacOrient(3));

    // Direct Android rotation degrees match resourcemanager.xml verbatim
    assert(encodeTfaRotationCmdForAndroidDeg(0,   cmd, &swapped) && !swapped && memcmp(cmd, expectNormal, 6) == 0);
    assert(encodeTfaRotationCmdForAndroidDeg(90,  cmd, &swapped) && !swapped && memcmp(cmd, expectNormal, 6) == 0);
    assert(encodeTfaRotationCmdForAndroidDeg(180, cmd, &swapped) &&  swapped && memcmp(cmd, expectSwap,   6) == 0);
    assert(encodeTfaRotationCmdForAndroidDeg(270, cmd, &swapped) &&  swapped && memcmp(cmd, expectSwap,   6) == 0);

    // Fail-closed invalid inputs
    assert(!encodeTfaRotationCmdForMacOrient(-1, cmd, &swapped));
    assert(!encodeTfaRotationCmdForMacOrient(4,  cmd, &swapped));
    assert(!encodeTfaRotationCmdForMacOrient(0,  nullptr, &swapped));
    assert(!encodeTfaRotationCmdForAndroidDeg(45, cmd, &swapped));
    assert(!encodeTfaRotationCmdForAndroidDeg(-90, cmd, &swapped));

    // Stock acdb_cal.acdb 0xEF000000 calibration key whitelist: {0, 2, 3, 4, 5, 7}
    assert( isValidAcdbTfaCalKey(0u));
    assert(!isValidAcdbTfaCalKey(1u));
    assert( isValidAcdbTfaCalKey(2u));
    assert( isValidAcdbTfaCalKey(3u));
    assert( isValidAcdbTfaCalKey(4u));
    assert( isValidAcdbTfaCalKey(5u));
    assert(!isValidAcdbTfaCalKey(6u));
    assert( isValidAcdbTfaCalKey(7u));
    assert(!isValidAcdbTfaCalKey(8u));
    assert(!isValidAcdbTfaCalKey(99u));
}

int main() {
    testCrc32Golden();
    testCntParser();
    testCaliAndRe25c();
    testAcdbExtractor();
    testTelemetryDecoders();
    testAudioReachS2Builders();
    testGprReplyMatching();
    testRotationSwapAndCalKey();
    printf("PASS: tfa9866_cnt_host_test (all 8 SmartPA S2 suites OK)\n");
    return 0;
}
