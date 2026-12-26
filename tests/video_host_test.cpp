// Real-source Mac host C++ unit test for OPD2515 Iris4 (vpu40_1v) VideoProto
// Compiled with -fsanitize=address,undefined against production Opd2515VideoProto.h.
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

#include "../board/opd2515/package/Opd2515VideoProto.h"
#include "../board/opd2515/package/qcom_iris/kernel/VtWire.h"

using namespace opd2515_video;

static void testHardwareConstants() {
    assert(kVpuBase == 0x02000000ULL);
    assert(kVideoCcBase == 0x020f0000ULL);
    assert(kCarveoutPhys == 0x9c800000ULL);
    assert(kCarveoutSize == 0x00800000ULL);
    assert(kVpuPasId == 9u);
    assert(kVpuIntId == 206u);
    assert(kVpuNumPipes == 1u);
    assert(kVpuSmmuActlr == 0x103u);
    assert(kAlorProtectRegions[0].cpId == 1u && kAlorProtectRegions[0].start == 0x01000000u && kAlorProtectRegions[0].size == 0x24800000u);
    assert(kAlorProtectRegions[1].cpId == 5u && kAlorProtectRegions[1].start == 0x25800000u && kAlorProtectRegions[1].size == 0xda400000u);
    assert(kAlorPresetRegs[0].offset == 0xb0088u && kAlorPresetRegs[0].value == 0u);
    assert(kAlorPresetRegs[7].offset == 0xa013cu && kAlorPresetRegs[7].value == 0x99u);
}

static void testUcRegionAndQueueWrap() {
    std::vector<uint8_t> uc(kHfiUcRegionBytes, 0x5au);
    initUcRegion(uc.data(), kVpuIovaBase);

    auto *qt = reinterpret_cast<HfiQueueTable *>(uc.data());
    assert(qt->tbl.size == 456u);
    assert(qt->tbl.qhdr0_offset == 0x120u);
    assert(qt->tbl.qhdr_size == 56u);
    assert(qt->tbl.num_q == 3u && qt->tbl.num_active_q == 3u);
    assert(qt->q[0].start_addr == kVpuIovaBase + kHfiQ0Offset);
    assert(qt->q[1].start_addr == kVpuIovaBase + kHfiQ1Offset);
    assert(qt->q[2].start_addr == kVpuIovaBase + kHfiQ2Offset);
    assert(qt->q[0].q_size == kHfiQueueDwords);
    assert(qt->q[0].rx_req == 1u && qt->q[1].rx_req == 1u && qt->q[2].rx_req == 0u);

    uint32_t sfr0 = 0, mmap0 = 0;
    memcpy(&sfr0, uc.data() + kHfiSfrOffset, 4);
    memcpy(&mmap0, uc.data() + kHfiMmapOffset, 4);
    assert(sfr0 == 4096u);
    assert(mmap0 == 1u);

    // Build SYS_INIT & IMAGE_VERSION and verify round-trip through ring including wrap-around
    uint8_t pkt[512];
    uint32_t initLen = buildSysInitPacket(pkt, sizeof(pkt), 1u, 10u);
    assert(initLen == 32u + 8u * 36u);
    assert(hfiQueueWrite(&qt->q[0], uc.data() + kHfiQ0Offset, pkt, initLen));
    assert(qt->q[0].write_idx == initLen / 4u);

    uint8_t rx[512];
    int got = hfiQueueRead(&qt->q[0], uc.data() + kHfiQ0Offset, rx, sizeof(rx));
    assert(got == static_cast<int>(initLen));
    assert(memcmp(pkt, rx, initLen) == 0);
    assert(qt->q[0].read_idx == qt->q[0].write_idx);
    assert(hfiQueueRead(&qt->q[0], uc.data() + kHfiQ0Offset, rx, sizeof(rx)) == 0);

    // Force wrap-around near end of queue
    qt->q[1].read_idx = kHfiQueueDwords - 10u;
    qt->q[1].write_idx = kHfiQueueDwords - 10u;
    uint32_t verLen = buildImageVersionPacket(pkt, sizeof(pkt), 2u, 20u);
    assert(verLen == 64u);
    assert(hfiQueueWrite(&qt->q[1], uc.data() + kHfiQ1Offset, pkt, verLen));
    assert(qt->q[1].write_idx == 6u); // wrapped: (N-10 + 16) % N = 6
    int gotWrap = hfiQueueRead(&qt->q[1], uc.data() + kHfiQ1Offset, rx, sizeof(rx));
    assert(gotWrap == static_cast<int>(verLen));
    assert(memcmp(pkt, rx, verLen) == 0);
    assert(qt->q[1].read_idx == 6u);
}

static void testParseSysResponse() {
    // Construct a mock firmware response with HFI_CMD_INIT + HFI_PROP_IMAGE_VERSION string
    uint8_t resp[256] = {};
    auto *hdr = reinterpret_cast<HfiHeader *>(resp);
    hdr->size = sizeof(HfiHeader);
    hdr->num_packets = 0;

    appendHfiPktU32(resp, sizeof(resp), kHfiCmdInit, kHfiFlagIsResponse, kHfiPayloadU32, 1u, 0u, true);

    const char *verStr = "vfw-4.0:rel0050-PROD_IRIS4_1P";
    const uint32_t slen = static_cast<uint32_t>(strlen(verStr) + 1u);
    const uint32_t aligned = (slen + 3u) & ~3u;
    HfiPacket vp = {};
    vp.size = static_cast<uint32_t>(sizeof(HfiPacket)) + aligned;
    vp.type = kHfiPropImageVersion;
    vp.flags = kHfiFlagIsResponse;
    vp.payload_info = kHfiPayloadString;
    memcpy(resp + hdr->size, &vp, sizeof(vp));
    memcpy(resp + hdr->size + sizeof(vp), verStr, slen);
    hdr->size += vp.size;
    hdr->num_packets += 1u;

    SysRespSummary sum = {};
    parseSysResponse(resp, hdr->size, sum);
    assert(sum.gotInitResp);
    assert(sum.gotImgVer);
    assert(sum.sysErrType == 0u);
    assert(sum.totalPackets == 2u);
    assert(strstr(sum.imgVersion, "vfw-4.0:rel0050-PROD_IRIS4_1P") != nullptr);
}

static void testVtWireBplistAndEncoderProps() {
    using namespace vtwire;
    // Independent authoritative Apple bplist00 vectors (NSPropertyListBinaryFormat_v1_0 / plistlib.FMT_BINARY).
    static const uint8_t kBpBitrate8M[] = {
        0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30, 0x12, 0x00, 0x7a, 0x12, 0x00, 0x08, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0d
    };
    static const uint8_t kBpFps2997[] = {
        0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30, 0x23, 0x40, 0x3d, 0xf8, 0x51, 0xeb, 0x85, 0x1e,
        0xb8, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x11
    };
    static const uint8_t kBpDataRateLimits[] = {
        0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30, 0xa2, 0x01, 0x02, 0x12, 0x00, 0x13, 0x12, 0xd0,
        0x23, 0x3f, 0xf0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x08, 0x0b, 0x10, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x19
    };
    static const uint8_t kBpDataRateHalfSec[] = {
        0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30, 0xa2, 0x01, 0x02, 0x12, 0x00, 0x07, 0xa1, 0x20,
        0x23, 0x3f, 0xe0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x08, 0x0b, 0x10, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x19
    };
    static const uint8_t kBpEmulDict[] = {
        0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30, 0xd6, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
        0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x5f, 0x10, 0x14, 0x41, 0x6c, 0x6c, 0x6f, 0x77, 0x46, 0x72, 0x61,
        0x6d, 0x65, 0x52, 0x65, 0x6f, 0x72, 0x64, 0x65, 0x72, 0x69, 0x6e, 0x67, 0x5e, 0x41, 0x76, 0x65,
        0x72, 0x61, 0x67, 0x65, 0x42, 0x69, 0x74, 0x52, 0x61, 0x74, 0x65, 0x5f, 0x10, 0x11, 0x45, 0x78,
        0x70, 0x65, 0x63, 0x74, 0x65, 0x64, 0x46, 0x72, 0x61, 0x6d, 0x65, 0x52, 0x61, 0x74, 0x65, 0x5f,
        0x10, 0x13, 0x4d, 0x61, 0x78, 0x4b, 0x65, 0x79, 0x46, 0x72, 0x61, 0x6d, 0x65, 0x49, 0x6e, 0x74,
        0x65, 0x72, 0x76, 0x61, 0x6c, 0x5f, 0x10, 0x1b, 0x4d, 0x61, 0x78, 0x4b, 0x65, 0x79, 0x46, 0x72,
        0x61, 0x6d, 0x65, 0x49, 0x6e, 0x74, 0x65, 0x72, 0x76, 0x61, 0x6c, 0x44, 0x75, 0x72, 0x61, 0x74,
        0x69, 0x6f, 0x6e, 0x58, 0x52, 0x65, 0x61, 0x6c, 0x54, 0x69, 0x6d, 0x65, 0x08, 0x12, 0x00, 0x5b,
        0x8d, 0x80, 0x23, 0x40, 0x4e, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x78, 0x23, 0x40, 0x04,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x09, 0x08, 0x15, 0x2c, 0x3b, 0x4f, 0x65, 0x83, 0x8c, 0x8d,
        0x92, 0x9b, 0x9d, 0xa6, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x0d, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0xa7
    };
    static const uint8_t kBpForceKeyFrameDict[] = {
        0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30, 0xd1, 0x01, 0x02, 0x5f, 0x10, 0x14, 0x45, 0x6e,
        0x63, 0x6f, 0x64, 0x65, 0x72, 0x46, 0x6f, 0x72, 0x63, 0x65, 0x4b, 0x65, 0x79, 0x66, 0x72, 0x61,
        0x6d, 0x65, 0x09, 0x08, 0x0b, 0x22, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x23
    };
    static const uint8_t kBpForceKeyFrameFalse[] = {
        0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30, 0xd1, 0x01, 0x02, 0x5f, 0x10, 0x14, 0x45, 0x6e,
        0x63, 0x6f, 0x64, 0x65, 0x72, 0x46, 0x6f, 0x72, 0x63, 0x65, 0x4b, 0x65, 0x79, 0x66, 0x72, 0x61,
        0x6d, 0x65, 0x08, 0x08, 0x0b, 0x22, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x23
    };

    // 1. Integer & IEEE-754 float64/float32 decoding without FP instructions
    {
        BplistView bp;
        assert(bp.init(kBpBitrate8M, sizeof(kBpBitrate8M)));
        int64_t v = 0;
        assert(bp.readInt64(bp.top, v) && v == 8000000);
    }
    {
        BplistView bp;
        assert(bp.init(kBpFps2997, sizeof(kBpFps2997)));
        int64_t v = 0, ms = 0;
        assert(bp.readInt64(bp.top, v) && v == 30);
        assert(bp.readScaledNumber(bp.top, 1000, ms) && ms == 29970);
    }
    {
        // IEEE-754 float32 1.5f (0x3fc00000) and NaN/Inf rejection
        int64_t ms = 0;
        assert(BplistView::ieee32ToScaledInt(0x3fc00000u, 1000, ms) && ms == 1500);
        assert(!BplistView::ieee32ToScaledInt(0x7fc00000u, 1000, ms));
        assert(!BplistView::ieee32ToScaledInt(0x7f800000u, 1000, ms));
        assert(!BplistView::ieee64ToScaledInt(0x7ff8000000000000ull, 1, ms));
        assert(!BplistView::ieee64ToScaledInt(0x7ff0000000000000ull, 1, ms));
        assert(BplistView::ieee64ToScaledInt(0x0000000000000000ull, 1000, ms) && ms == 0);
    }

    // 2. DataRateLimits [bytes, seconds] -> bits/s
    {
        BplistView bp;
        assert(bp.init(kBpDataRateLimits, sizeof(kBpDataRateLimits)));
        int64_t bytes = 0, ms = 0;
        assert(bp.readRateLimitPair(bp.top, bytes, ms) && bytes == 1250000 && ms == 1000);
        assert((bytes * 8000) / ms == 10000000);
    }
    {
        BplistView bp;
        assert(bp.init(kBpDataRateHalfSec, sizeof(kBpDataRateHalfSec)));
        int64_t bytes = 0, ms = 0;
        assert(bp.readRateLimitPair(bp.top, bytes, ms) && bytes == 500000 && ms == 500);
        assert((bytes * 8000) / ms == 8000000);
    }

    // 3. emul dictionary (VTSessionSetProperties)
    {
        BplistView bp;
        assert(bp.init(kBpEmulDict, sizeof(kBpEmulDict)));
        int matched = 0;
        assert(bp.forEachDict(bp.top, [&](const char *k, uint64_t vi) {
            if (!strcmp(k, "AverageBitRate")) { int64_t v = 0; assert(bp.readInt64(vi, v) && v == 6000000); matched++; }
            else if (!strcmp(k, "ExpectedFrameRate")) { int64_t v = 0; assert(bp.readInt64(vi, v) && v == 60); matched++; }
            else if (!strcmp(k, "MaxKeyFrameInterval")) { int64_t v = 0; assert(bp.readInt64(vi, v) && v == 120); matched++; }
            else if (!strcmp(k, "MaxKeyFrameIntervalDuration")) { int64_t v = 0; assert(bp.readScaledNumber(vi, 1000, v) && v == 2500); matched++; }
            else if (!strcmp(k, "AllowFrameReordering")) { bool b = true; assert(bp.readBool(vi, b) && !b); matched++; }
            else if (!strcmp(k, "RealTime")) { bool b = false; assert(bp.readBool(vi, b) && b); matched++; }
        }));
        assert(matched == 6);
    }

    // 4. efrm ,fpr EncoderForceKeyframe (true & false)
    {
        BplistView bp;
        assert(bp.init(kBpForceKeyFrameDict, sizeof(kBpForceKeyFrameDict)));
        bool forced = false;
        assert(bp.forEachDict(bp.top, [&](const char *k, uint64_t vi) {
            if (!strcmp(k, "EncoderForceKeyframe")) { bool b = false; if (bp.readBool(vi, b) && b) forced = true; }
        }));
        assert(forced);
    }
    {
        BplistView bp;
        assert(bp.init(kBpForceKeyFrameFalse, sizeof(kBpForceKeyFrameFalse)));
        bool forced = false;
        assert(bp.forEachDict(bp.top, [&](const char *k, uint64_t vi) {
            if (!strcmp(k, "EncoderForceKeyframe")) { bool b = false; if (bp.readBool(vi, b) && b) forced = true; }
        }));
        assert(!forced);
    }

    // 5. Boundary & malformed/0xFF corruption inputs must fail cleanly without OOB reads
    {
        BplistView bp;
        assert(!bp.init(nullptr, 0));
        assert(!bp.init(kBpBitrate8M, 39));
        uint8_t allFF[64];
        memset(allFF, 0xff, sizeof(allFF));
        assert(!bp.init(allFF, sizeof(allFF)));
        memcpy(allFF, "bplist00", 8);
        assert(!bp.init(allFF, sizeof(allFF)));
        // Truncate valid dict by 1 byte -> trailer offset table becomes invalid
        assert(!bp.init(kBpEmulDict, sizeof(kBpEmulDict) - 1));
    }

    // 6. ProfileLevel parser, AutoLevel calculation, and esup wire round-trip (avc1 & hvc1)
    {
        ProfileLevelSpec spec = {};
        assert(parseProfileLevel("H264_High_AutoLevel", false, spec) && spec.profile == 4 && spec.level == -1);
        assert(parseProfileLevel("H264_Main_AutoLevel", false, spec) && spec.profile == 2 && spec.level == -1);
        assert(parseProfileLevel("H264_Baseline_3_1", false, spec) && spec.profile == 0 && spec.level == 9);
        assert(parseProfileLevel("H264_ConstrainedBaseline_AutoLevel", false, spec) && spec.profile == 1 && spec.level == -1);
        assert(parseProfileLevel("H264_ConstrainedHigh_AutoLevel", false, spec) && spec.profile == 17 && spec.level == -1);
        assert(parseProfileLevel("H264_High_5_2", false, spec) && spec.profile == 4 && spec.level == 16);
        assert(parseProfileLevel("HEVC_Main_AutoLevel", true, spec) && spec.profile == 0 && spec.level == -1);
        assert(!parseProfileLevel("HEVC_Main_AutoLevel", false, spec));
        assert(!parseProfileLevel("H264_High_AutoLevel", true, spec));
        assert(!parseProfileLevel("", false, spec));
        assert(!parseProfileLevel(nullptr, false, spec));
        assert(!parseProfileLevel("H264_Bogus_9_9", false, spec));

        // AutoLevel sizing (including OPD2515 native 2520x1680 @ 60fps screen recording)
        assert(autoH264Level(1920, 1080, 30) == 14u);
        assert(autoH264Level(2520, 1680, 30) == 14u);
        assert(autoH264Level(2520, 1680, 60) == 16u);
        assert(autoH264Level(3840, 2160, 60) == 16u);
        assert(autoH264Level(7680, 4320, 60) == 17u);
        assert(autoHevcLevel(2520, 1680, 60) == 7u);
        assert(autoHevcLevel(3840, 2160, 60) == 8u);
        assert(autoHevcLevel(7680, 4320, 60) == 11u);

        auto verifyEsup = [](bool hevc) {
            Plist p;
            const int sup = buildEncoderSupportedProperties(p, hevc);
            assert(p.ok() && sup >= 0);
            uint8_t msg[4096] = {};
            uint8_t uuid[16] = {1, 2, 3, 4};
            Writer w(msg, sizeof(msg));
            w.header(cc("esup"), FlagReply, uuid, 42);
            w.s32(cc(",err"), 0);
            w.plist(cc(",sup"), p, sup);
            assert(w.ok() && w.size() > 64 && w.size() < sizeof(msg));

            Param supParam;
            assert(param(msg, w.size(), cc(",sup"), supParam) && supParam.type == cc("=pls"));
            BplistView bp;
            assert(bp.init(supParam.value, supParam.size));

            bool sawProfile = false, sawVbv = false, sawPrimaries = false, sawEntropy = false, sawHw = false;
            bool sawTemporal = false, sawMinQp = false, sawMaxQp = false, sawDpbReq = false;
            bool sawLowLatency = false, sawFieldCount = false, sawBitDepth = false, sawPriority = false;
            bool sawMaxPixRate = false, sawNumCores = false;
            bool sawTargetProfile = false;
            const char *wantProfile = hevc ? "HEVC_Main_AutoLevel" : "H264_High_AutoLevel";
            assert(bp.forEachDict(bp.top, [&](const char *k, uint64_t vi) {
                if (!strcmp(k, "UsingHardwareAcceleratedVideoEncoder")) sawHw = true;
                else if (!strcmp(k, "VBVMaxBitRate")) sawVbv = true;
                else if (!strcmp(k, "ColorPrimaries")) sawPrimaries = true;
                else if (!strcmp(k, "H264EntropyMode")) sawEntropy = true;
                else if (!strcmp(k, "AllowTemporalCompression")) sawTemporal = true;
                else if (!strcmp(k, "MinAllowedFrameQP")) sawMinQp = true;
                else if (!strcmp(k, "MaxAllowedFrameQP")) sawMaxQp = true;
                else if (!strcmp(k, "DPBRequirements")) sawDpbReq = true;
                else if (!strcmp(k, "EnableLowLatencyRateControl")) sawLowLatency = true;
                else if (!strcmp(k, "FieldCount")) sawFieldCount = true;
                else if (!strcmp(k, "OutputBitDepth")) sawBitDepth = true;
                else if (!strcmp(k, "Priority")) sawPriority = true;
                else if (!strcmp(k, "MaxEncoderPixelRate")) sawMaxPixRate = true;
                else if (!strcmp(k, "NumberOfCores")) sawNumCores = true;
                else if (!strcmp(k, "ProfileLevel")) {
                    sawProfile = true;
                    bool sawEnum = false, sawRw = false, sawList = false;
                    assert(bp.forEachDict(vi, [&](const char *pk, uint64_t pvi) {
                        char sval[64] = "";
                        if (!strcmp(pk, "PropertyType")) {
                            assert(bp.readString(pvi, sval, sizeof sval) && !strcmp(sval, "Enumeration"));
                            sawEnum = true;
                        } else if (!strcmp(pk, "ReadWriteStatus")) {
                            assert(bp.readString(pvi, sval, sizeof sval) && !strcmp(sval, "ReadWrite"));
                            sawRw = true;
                        } else if (!strcmp(pk, "SupportedValueList")) {
                            sawList = true;
                            uint64_t off = 0, cnt = 0, at = 0;
                            assert(bp.objectOffset(pvi, off) && (bp.p[off] & 0xf0u) == 0xa0u);
                            assert(bp.readCount(off, cnt, at));
                            assert(cnt == (hevc ? 1u : 33u));
                            for (uint64_t i = 0; i < cnt; ++i) {
                                uint64_t ref = 0;
                                assert(bp.readBe(at + i * bp.refSize, bp.refSize, ref));
                                char item[64] = "";
                                assert(bp.readString(ref, item, sizeof item));
                                if (!strcmp(item, wantProfile)) sawTargetProfile = true;
                            }
                        }
                    }));
                    assert(sawEnum && sawRw && sawList);
                }
            }));
            assert(sawHw && sawProfile && sawVbv && sawPrimaries && sawTargetProfile);
            assert(sawTemporal && sawMinQp && sawMaxQp && sawDpbReq);
            assert(sawLowLatency && sawFieldCount && sawBitDepth && sawPriority && sawMaxPixRate && sawNumCores);
            assert(sawEntropy == !hevc);
        };
        verifyEsup(false);
        verifyEsup(true);

        // 7. VideoProcessing LowLatencyRateControl & VCPRealtimeEncoder passthrough constants
        assert(!strcmp(kAvcEncoderId, "com.apple.videotoolbox.videoencoder.ave.avc"));
        assert(!strcmp(kHevcEncoderId, "com.apple.videotoolbox.videoencoder.ave.hevc"));
        static_assert(sizeof(kArmIoVmappleCompat) == 15, "exact 14-char arm-io,vmapple + NUL");
        assert(strlen(kArmIoVmappleCompat) == 14);
        assert(!strncmp(kArmIoVmappleCompat, "arm-io,vmapple", 14));
        assert(strcmp(kArmIoVmappleCompat, "arm-io,vmapple1") != 0);

        // 8. Standard 1024-byte Filler Data NAL (ITU-T H.264 NAL=12 / HEVC FD_NUT=38)
        {
            static_assert(kFillerNalPayloadBytes == 1024u && kFillerNalTotalBytes == 1028u, "filler size");
            std::vector<uint8_t> h264(16 + kFillerNalTotalBytes, 0xaa);
            // Empty input or insufficient capacity must leave size unchanged
            assert(appendFillerNal(h264.data(), 0, uint32_t(h264.size()), false) == 0);
            assert(appendFillerNal(h264.data(), 16, 16 + kFillerNalTotalBytes - 1, false) == 16);
            // H.264 Filler Data NAL (NAL=12, 0x0c, 1022x 0xff, 0x80)
            uint32_t outLen = appendFillerNal(h264.data(), 16, uint32_t(h264.size()), false);
            assert(outLen == 16u + kFillerNalTotalBytes);
            assert(be32(h264.data() + 16) == 1024u);
            assert(h264[20] == 0x0cu);
            for (uint32_t i = 21; i < 20 + 1023; ++i) assert(h264[i] == 0xffu);
            assert(h264[20 + 1023] == 0x80u);

            // HEVC Filler Data NAL (FD_NUT=38 -> 0x4c, 0x01, 1021x 0xff, 0x80)
            std::vector<uint8_t> hevc(12 + kFillerNalTotalBytes, 0x55);
            outLen = appendFillerNal(hevc.data(), 12, uint32_t(hevc.size()), true);
            assert(outLen == 12u + kFillerNalTotalBytes);
            assert(be32(hevc.data() + 12) == 1024u);
            assert(hevc[16] == 0x4cu && hevc[17] == 0x01u);
            for (uint32_t i = 18; i < 16 + 1023; ++i) assert(hevc[i] == 0xffu);
            assert(hevc[16 + 1023] == 0x80u);
        }

        // 9. Virtual AVE DPB state machine + wire atom serialization (DecodedPictureBuffer + SWRCMetaData 5 keys)
        {
            DpbState st = {};
            st.maxEntries = 3;

            // Frame 0: IDR without SetDPB -> 1 entry, NumberOfReferenceFrames == 0, frameNumber == 0
            advanceDpb(st, nullptr, true, false, 0, 30);
            assert(st.count == 1);
            assert(st.numberOfReferenceFrames() == 0);
            assert(st.frameNumberFromIdr == 0);
            assert(st.howManyShortTermFromIdr == 0);
            assert(st.entries[0].frameNumber == 0 && st.entries[0].referenceType == 0);

            // Default P-frame without SetDPB -> matches macOS 27.3 VCPRealtimeEncoder single-entry schema
            advanceDpb(st, nullptr, false, false, 1, 30);
            assert(st.count == 1 && st.numberOfReferenceFrames() == 0);
            assert(st.frameNumberFromIdr == 1 && st.howManyShortTermFromIdr == 1);
            assert(st.entries[0].frameNumber == 1 && st.entries[0].frameNumberFromIdr == 1);
            assert(st.entries[0].referenceType == 0 && st.entries[0].ptsValue == 1 && st.entries[0].ptsTimescale == 30);

            // Serialize DecodedPictureBuffer into real FigAtom + single-object bplist00 and verify every key/value!
            std::vector<uint8_t> atomBuf(8192, 0);
            AtomOut ao(atomBuf.data(), uint32_t(atomBuf.size()));
            const uint32_t dictAt = ao.begin(cc("dict"));
            appendDpbAttachment(ao, st, 1280, 720);
            ao.end(dictAt);
            assert(ao.ok() && ao.size() > 512 && ao.size() < 4096);

            auto readStrAtom = [](const Atom &a, char *dst, uint32_t dstCap) -> bool {
                BplistView bp;
                return a.type == cc("strk") && bp.init(a.body, a.size) && bp.readString(bp.top, dst, dstCap);
            };
            auto readIntAtom = [](const Atom &a, int64_t &out) -> bool {
                BplistView bp;
                return a.type == cc("nmbv") && bp.init(a.body, a.size) && bp.readInt64(bp.top, out);
            };

            Atom rootDict;
            assert(find(atomBuf.data(), ao.size(), cc("dict"), rootDict));
            Atom topKv;
            assert(find(rootDict.body, rootDict.size, cc("keyv"), topKv));
            const uint8_t *p = topKv.body, *end = topKv.body + topKv.size;
            Atom kAtom, vAtom;
            assert(next(p, end, kAtom) && next(p, end, vAtom));
            char kName[64] = "";
            assert(readStrAtom(kAtom, kName, sizeof kName) && !strcmp(kName, "DecodedPictureBuffer"));
            assert(vAtom.type == cc("dict"));

            bool sawFnIdr = false, sawLtIdr = false, sawStIdr = false, sawNumRef = false, sawRefs = false;
            bool sawSwrcAck = false, sawSwrcRes = false, sawSwrcCadIdx = false, sawSwrcCadAnc = false, sawSwrcRefFn = false;
            bool sawOrigW = false, sawOrigH = false, sawOrigSid = false;
            bool sawRvraW = false, sawRvraH = false, sawRvraSid = false;
            const uint8_t *dp = vAtom.body, *dend = vAtom.body + vAtom.size;
            Atom kv;
            while (next(dp, dend, kv)) {
                assert(kv.type == cc("keyv"));
                const uint8_t *kp = kv.body, *kend = kv.body + kv.size;
                Atom ka, va;
                assert(next(kp, kend, ka) && next(kp, kend, va));
                assert(readStrAtom(ka, kName, sizeof kName));
                int64_t iv = -999;
                if (!strcmp(kName, "FrameNumberFromIDR")) { assert(readIntAtom(va, iv) && iv == 1); sawFnIdr = true; }
                else if (!strcmp(kName, "LongTermFrameNumberFromIDR")) { assert(readIntAtom(va, iv) && iv == 0); sawLtIdr = true; }
                else if (!strcmp(kName, "HowManyShortTermFromIDR")) { assert(readIntAtom(va, iv) && iv == 1); sawStIdr = true; }
                else if (!strcmp(kName, "NumberOfReferenceFrames")) { assert(readIntAtom(va, iv) && iv == 0); sawNumRef = true; }
                else if (!strcmp(kName, "DPBReferenceFrames")) {
                    assert(va.type == cc("aray"));
                    sawRefs = true;
                    const uint8_t *ap = va.body, *aend = va.body + va.size;
                    Atom item;
                    assert(next(ap, aend, item) && item.type == cc("dict"));
                    const uint8_t *ip = item.body, *iend = item.body + item.size;
                    Atom ikv;
                    while (next(ip, iend, ikv)) {
                        const uint8_t *ikp = ikv.body, *ikend = ikv.body + ikv.size;
                        Atom ika, iva;
                        assert(next(ikp, ikend, ika) && next(ikp, ikend, iva));
                        char ikName[64] = "";
                        assert(readStrAtom(ika, ikName, sizeof ikName));
                        if (!strcmp(ikName, "SWRCMetaData")) {
                            assert(iva.type == cc("dict"));
                            const uint8_t *sp = iva.body, *send = iva.body + iva.size;
                            Atom skv;
                            while (next(sp, send, skv)) {
                                const uint8_t *skp = skv.body, *skend = skv.body + skv.size;
                                Atom ska, sva;
                                assert(next(skp, skend, ska) && next(skp, skend, sva));
                                char skName[64] = "";
                                assert(readStrAtom(ska, skName, sizeof skName) && readIntAtom(sva, iv) && iv == 0);
                                if (!strcmp(skName, "Acknowledged")) sawSwrcAck = true;
                                else if (!strcmp(skName, "Reserved")) sawSwrcRes = true;
                                else if (!strcmp(skName, "CadenceIndex")) sawSwrcCadIdx = true;
                                else if (!strcmp(skName, "CadenceAnchor")) sawSwrcCadAnc = true;
                                else if (!strcmp(skName, "RefFrameNum")) sawSwrcRefFn = true;
                            }
                        } else if (!strcmp(ikName, "OriginalBuffer")) {
                            assert(iva.type == cc("dict"));
                            const uint8_t *op = iva.body, *oend = iva.body + iva.size;
                            Atom okv;
                            while (next(op, oend, okv)) {
                                const uint8_t *okp = okv.body, *okend = okv.body + okv.size;
                                Atom oka, ova;
                                assert(next(okp, okend, oka) && next(okp, okend, ova));
                                char okName[64] = "";
                                assert(readStrAtom(oka, okName, sizeof okName) && readIntAtom(ova, iv));
                                if (!strcmp(okName, "Width")) { assert(iv == 1280); sawOrigW = true; }
                                else if (!strcmp(okName, "Height")) { assert(iv == 720); sawOrigH = true; }
                                else if (!strcmp(okName, "IOSurfaceID")) { assert(iv == 0); sawOrigSid = true; }
                            }
                        } else if (!strcmp(ikName, "RVRABuffer")) {
                            assert(iva.type == cc("dict"));
                            const uint8_t *rp = iva.body, *rend = iva.body + iva.size;
                            Atom rkv;
                            while (next(rp, rend, rkv)) {
                                const uint8_t *rkp = rkv.body, *rkend = rkv.body + rkv.size;
                                Atom rka, rva;
                                assert(next(rkp, rkend, rka) && next(rkp, rkend, rva));
                                char rkName[64] = "";
                                assert(readStrAtom(rka, rkName, sizeof rkName) && readIntAtom(rva, iv) && iv == 0);
                                if (!strcmp(rkName, "Width")) sawRvraW = true;
                                else if (!strcmp(rkName, "Height")) sawRvraH = true;
                                else if (!strcmp(rkName, "IOSurfaceID")) sawRvraSid = true;
                            }
                        }
                    }
                }
            }
            assert(sawFnIdr && sawLtIdr && sawStIdr && sawNumRef && sawRefs);
            assert(sawSwrcAck && sawSwrcRes && sawSwrcCadIdx && sawSwrcCadAnc && sawSwrcRefFn);
            assert(sawOrigW && sawOrigH && sawOrigSid && sawRvraW && sawRvraH && sawRvraSid);

            // Explicit SetDPB roundtrip via real bplist00 + LTR preservation on eviction
            Plist pl;
            int e0k[5] = {pl.string("FrameNumber"), pl.string("FrameNumberFromIDR"), pl.string("ReferenceType"),
                          pl.string("PresentationTimestamp"), pl.string("PTSTimescale")};
            int e0v[5] = {pl.integer(1), pl.integer(0), pl.integer(1), pl.integer(0), pl.integer(30)};
            int e0 = pl.dict(e0k, e0v, 5);
            int arr = pl.array(&e0, 1);
            int dk[5] = {pl.string("FrameNumberFromIDR"), pl.string("LongTermFrameNumberFromIDR"),
                         pl.string("HowManyShortTermFromIDR"), pl.string("NumberOfReferenceFrames"),
                         pl.string("DPBReferenceFrames")};
            int dv[5] = {pl.integer(0), pl.integer(0), pl.integer(1), pl.integer(0), arr};
            int top = pl.dict(dk, dv, 5);
            uint8_t buf[1024];
            uint32_t sz = pl.write(top, buf, sizeof buf);
            assert(sz > 40);
            BplistView bp;
            assert(bp.init(buf, sz));
            DpbState parsed = {};
            assert(parseDpbDict(bp, bp.top, parsed));
            assert(parsed.count == 1 && parsed.entries[0].frameNumber == 1 && parsed.entries[0].referenceType == 1);

            advanceDpb(st, &parsed, false, false, 2, 30);
            assert(st.count == 2 && st.numberOfReferenceFrames() == 1);
            assert(st.entries[0].frameNumber == 1 && st.entries[1].frameNumber == 2);

            // SetDPB promotes Frame 2 to LTR (type 2), eviction respects maxEntries=3 and keeps LTR
            DpbState ltrIn = {};
            ltrIn.frameNumberFromIdr = 1;
            ltrIn.longTermFromIdr = 1;
            ltrIn.howManyShortTermFromIdr = 1;
            ltrIn.count = 3;
            ltrIn.entries[0] = {2, 1, 2, 1, 30};
            ltrIn.entries[1] = {3, 2, 1, 2, 30};
            ltrIn.entries[2] = {4, 3, 1, 3, 30};
            advanceDpb(st, &ltrIn, false, false, 4, 30);
            assert(st.count == 3);
            assert(st.entries[0].frameNumber == 2 && st.entries[0].referenceType == 2);
            assert(st.entries[1].frameNumber == 4 && st.entries[2].frameNumber == 5);

            // Mid-stream IDR resets count to 1 while keeping strictly increasing frameNumber
            advanceDpb(st, nullptr, true, false, 5, 30);
            assert(st.count == 1 && st.numberOfReferenceFrames() == 0);
            assert(st.entries[0].frameNumber == 6 && st.entries[0].frameNumberFromIdr == 0);
        }
    }
}

int main() {
    testHardwareConstants();
    testUcRegionAndQueueWrap();
    testParseSysResponse();
    testVtWireBplistAndEncoderProps();
    std::printf("PASS: video_host_test (Iris4 alor regs + HFI Gen2 queues/wrap + SysInit/ImgVer + VtWire bplist00 ASan+UBSan 100%% OK)\n");
    return 0;
}
