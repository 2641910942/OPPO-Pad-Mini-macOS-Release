// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C real-source host unit test for OPD2515 DisplayPort Alt-Mode (Opd2515DpProto.h).
#include "Opd2515DpProto.h"
#include "Opd2515DpWide.h"
#include "qcom/ShengAudioReach.h"
#include "qcom/ShengAudioReach.c"
#define le32 gpr_host_le32
#include "qcom/ShengGpr.c"
#undef le32

#include <cassert>
#include <cstdio>
#include <cstring>

using namespace opd2515_dp;

static void testWas4783Arbitration() {
    // 1. Idle USB default: 0x04=0x98, 0x05=0x18
    //    OPD2515 project 0x6548 flips SBU polarity: Normal(CC1) -> 0x05[6:5]=0x60, Reverse(CC2) -> 0x05[6:5]=0x00
    const Was4783Plan norm = planWas4783DpAux(0x98u, 0x18u, true, false);
    assert(norm.changed);
    assert(norm.breakEn   == 0x98u); // MUST preserve USB 0x18 bits during break-before-make!
    assert(norm.targetSel == 0x78u); // 0x18 | 0x60
    assert(norm.targetEn  == 0xf8u); // 0x98 | 0x60

    const Was4783Plan rev = planWas4783DpAux(0x98u, 0x18u, true, true);
    assert(rev.changed);
    assert(rev.breakEn   == 0x98u);
    assert(rev.targetSel == 0x18u); // 0x18 | 0x00
    assert(rev.targetEn  == 0xf8u);

    // No-op when already configured in Normal orientation
    const Was4783Plan same = planWas4783DpAux(0xf8u, 0x78u, true, false);
    assert(!same.changed);

    // Flip Normal -> Reverse: breakEn clears ONLY 0x60, keeps USB 0x18 intact!
    const Was4783Plan flip = planWas4783DpAux(0xf8u, 0x78u, true, true);
    assert(flip.changed);
    assert(flip.breakEn   == 0x98u);
    assert(flip.targetSel == 0x18u);
    assert(flip.targetEn  == 0xf8u);

    // Disconnect clears SBU bits cleanly while keeping USB 0x18/0x98
    const Was4783Plan off = planWas4783DpAux(0xf8u, 0x78u, false, false);
    assert(off.changed);
    assert(off.targetSel == 0x18u);
    assert(off.targetEn  == 0x98u);

    // FastChg bit-masked RMW MUST preserve active DP SBU bits [6:5]
    uint8_t fc04 = 0u, fc05 = 0u;
    planWas4783FastChg(0xf8u, 0x78u, true, &fc04, &fc05);
    assert(fc04 == 0xf8u); // SBU enable 0x60 preserved!
    assert(fc05 == 0xe0u); // 0x80 (FastChg) | 0x60 (DP SBU Normal) preserved!
    planWas4783FastChg(fc04, fc05, false, &fc04, &fc05);
    assert(fc04 == 0xf8u);
    assert(fc05 == 0x78u); // Back to USB 0x18 | DP SBU Normal 0x60!

    assert(isWas4783AuxStatusValid(0x1cu));
    assert(isWas4783AuxStatusValid(0x23u));
    assert(!isWas4783AuxStatusValid(0x00u));
}

static void testQmpComCoexistence() {
    // Pin D 2-lane combo while USB3 Host is active: NEVER pulse COM SW_RESET, preserve USB3 mode bit
    const QmpComPlan c1 = planQmpComForDp(0x01u, true, false, true);
    assert(!c1.needComReset);
    assert(c1.modeCtrl == 0x03u);
    assert(c1.typecCtrl == 0x02u);
    assert(c1.resetOvrdMaskClear == 0x03u);

    const QmpComPlan c2 = planQmpComForDp(0x01u, true, true, false);
    assert(!c2.needComReset);
    assert(c2.modeCtrl == 0x03u);
    assert(c2.typecCtrl == 0x03u);

    // Pin C/E 4-lane DP-only when USB3 is NOT active: allowed to pulse COM reset & set mode=0x02
    const QmpComPlan c4 = planQmpComForDp(0x01u, false, true, false);
    assert(c4.needComReset);
    assert(c4.modeCtrl == 0x02u);
    assert(c4.typecCtrl == 0x03u);

    // Hardware COM register simulator: asserting SW_RESET (+0x04 = 1) resets PHY_MODE_CTRL (+0x00)
    // and POWER_DOWN_CTRL (+0x08) back to 0x00 inside QMP usb3_dp_com (`msm/dp/dp_catalog.c:1441-1446`).
    // Verify 4-lane DP-only init leaves POWER_DOWN_CTRL=0x01, PHY_MODE_CTRL=0x02, TYPEC_CTRL=0x02/0x03,
    // SW_RESET=0x00, RESET_OVRD_CTRL=0x00 after the full sequence completes.
    auto simQmpCom = [](const QmpComPlan &plan, uint32_t initOvrd, uint8_t regsOut[0x20]) {
        std::memset(regsOut, 0, 0x20u);
        regsOut[kComPhyModeCtrl]   = 0x01u;
        regsOut[kComPwrDownCtrl]   = 0x01u;
        regsOut[kComResetOvrdCtrl] = static_cast<uint8_t>(initOvrd & 0xffu);
        RegVal8 seq[10] = {};
        const uint32_t n = buildQmpComInitSeq(plan, initOvrd, seq);
        assert(n > 0u && n <= 10u);
        bool resetHeld = false;
        for (uint32_t i = 0u; i < n; ++i) {
            assert(seq[i].off < 0x20u);
            regsOut[seq[i].off] = seq[i].val;
            if (seq[i].off == kComSwReset) {
                resetHeld = (seq[i].val & 0x01u) != 0u;
            }
            if (resetHeld) {
                regsOut[kComPwrDownCtrl] = 0x00u;
                regsOut[kComPhyModeCtrl] = 0x00u;
            }
        }
    };
    uint8_t regs4LN[0x20] = {};
    const QmpComPlan c4Norm = planQmpComForDp(0x01u, false, false, false);
    simQmpCom(c4Norm, 0x00u, regs4LN);
    assert(regs4LN[kComSwReset]       == 0x00u);
    assert(regs4LN[kComPwrDownCtrl]   == 0x01u);
    assert(regs4LN[kComPhyModeCtrl]   == 0x02u);
    assert(regs4LN[kComTypecCtrl]     == 0x02u);
    assert(regs4LN[kComResetOvrdCtrl] == 0x00u);

    uint8_t regs2LC[0x20] = {};
    simQmpCom(c1, 0x0fu, regs2LC);
    assert(regs2LC[kComPwrDownCtrl]   == 0x01u);
    assert(regs2LC[kComPhyModeCtrl]   == 0x03u);
    assert(regs2LC[kComTypecCtrl]     == 0x02u);
    assert(regs2LC[kComResetOvrdCtrl] == 0x0cu);
}

static void testPllAndSwingTables() {
    const DpPllRateCfg *rbr  = findDpPllRate(kRateRbr);
    const DpPllRateCfg *hbr  = findDpPllRate(kRateHbr);
    const DpPllRateCfg *hbr2 = findDpPllRate(kRateHbr2);
    const DpPllRateCfg *hbr3 = findDpPllRate(kRateHbr3);
    assert(rbr && hbr && hbr2 && hbr3);
    assert(!findDpPllRate(0x00u));

    // Cross-verify HBR3 against live OPD2515 Android trace (`ipc_drm_dp.txt`)
    assert(hbr3->linkKhz == 810000u && hbr3->vcoDivKhz == 1350000u);
    assert(hbr3->hsclkSel1 == 0x00u && hbr3->decStart == 0x34u);
    assert(hbr3->frac1 == 0x00u && hbr3->frac2 == 0xc0u && hbr3->frac3 == 0x0bu);
    assert(hbr3->lockCmp1 == 0x17u && hbr3->lockCmp2 == 0x15u && hbr3->phyVcoDiv == 0x00u);
    assert(hbr3->nvidMult == 3u);

    // OPD2515 DT swing/pre-emphasis (live-verified HBR3 v=0/p=0 -> 0x22/0x20, v=2/p=0 -> 0x30/0x22)
    uint8_t vx = 0u, px = 0u;
    assert(lookupTxSwingPre(kRateHbr3, 0u, 0u, &vx, &px) && vx == 0x22u && px == 0x20u);
    assert(lookupTxSwingPre(kRateHbr3, 2u, 0u, &vx, &px) && vx == 0x30u && px == 0x22u);
    // OPD2515 RBR/HBR [2][0] diff vs SM8850: 0x38 / 0x22
    assert(lookupTxSwingPre(kRateHbr, 2u, 0u, &vx, &px) && vx == 0x38u && px == 0x22u);
    assert(!lookupTxSwingPre(kRateHbr3, 3u, 1u, &vx, &px)); // 0xff invalid

    assert(dpPhyPdCtl(2u, false) == 0x75u);
    assert(dpPhyPdCtl(2u, true)  == 0x6du);
    assert(dpPhyPdCtl(4u, false) == 0x7du);
    assert(dpPhyModeReg(false)   == 0x5cu);
    assert(dpPhyModeReg(true)    == 0x4cu);
    assert(dpPhySpare0(2u, false) == 0x12u);
    assert(dpPhySpare0(2u, true)  == 0x22u);
}

static void testAuxAndDpcd() {
    uint8_t req[20] = {};
    assert(buildAuxRequest(kAuxNativeRead, 0x00000u, nullptr, 16u, req) == 4u);
    assert(req[0] == 0x90u && req[1] == 0x00u && req[2] == 0x00u && req[3] == 0x0fu);

    const uint8_t wr[2] = { 0x1eu, 0x82u };
    assert(buildAuxRequest(kAuxNativeWrite, 0x00100u, wr, 2u, req) == 6u);
    assert(req[0] == 0x80u && req[1] == 0x01u && req[2] == 0x00u && req[3] == 0x01u);
    assert(req[4] == 0x1eu && req[5] == 0x82u);

    assert(buildDpAuxTransCtrl(true, true, false) == kAuxTransGo);
    assert(buildDpAuxTransCtrl(false, false, true) == (kAuxTransGo | kAuxTransI2c | kAuxTransNoStop | kAuxTransNoAddr));
    assert(buildDpAuxTransCtrl(false, true, true)  == (kAuxTransGo | kAuxTransI2c | kAuxTransNoStop));
    assert(decodeAuxReplyCmd(0x00u, false) == kAuxReplyAck);
    assert(decodeAuxReplyCmd(0x20u, false) == kAuxReplyDefer);
    assert(decodeAuxReplyCmd(0x80u, true)  == kAuxReplyDefer);

    const uint8_t rawDpcd[16] = {
        0x14u, 0x1eu, 0xc2u, 0x81u, 0x01u, 0x00u, 0x01u, 0x00u,
        0x02u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x80u, 0x00u
    };
    const DpcdCaps caps = parseDpcdCaps(rawDpcd);
    assert(caps.valid);
    assert(caps.rev == 0x14u && caps.maxBwCode == kRateHbr3 && caps.maxLanes == 2u);
    assert(caps.enhancedFrame && caps.tps3Supported && caps.tps4Supported && caps.downspread && caps.extCapsPresent);

    // VESA DP 1.3/1.4a §2.9.3.2 Extended Receiver Capability Field (`0x02200..0x0220F`) merge:
    //   - `0x0000E` (`TRAINING_AUX_RD_INTERVAL`) MUST NOT be overwritten by `0x0220E`!
    {
        uint8_t base13[16] = {
            0x12u, 0x14u, 0xc4u, 0x01u, 0x01u, 0x00u, 0x01u, 0x00u,
            0x02u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x82u, 0x00u
        };
        uint8_t ext14[16] = {
            0x14u, 0x1eu, 0xc4u, 0x81u, 0x01u, 0x00u, 0x01u, 0x00u,
            0x02u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u
        };
        const DpcdCaps merged = mergeDpcdExtCaps(parseDpcdCaps(base13), parseDpcdCaps(ext14));
        assert(merged.valid && merged.rev == 0x14u && merged.maxBwCode == kRateHbr3 && merged.tps4Supported);
        assert(merged.extCapsPresent && merged.raw[14] == 0x82u);
        assert(dpChannelEqDelayUs(merged.raw[14]) == 8000u);

        base13[14] = 0x80u;
        ext14[14]  = 0x03u;
        const DpcdCaps merged0 = mergeDpcdExtCaps(parseDpcdCaps(base13), parseDpcdCaps(ext14));
        assert(merged0.extCapsPresent && merged0.raw[14] == 0x80u);
        assert(dpChannelEqDelayUs(merged0.raw[14]) == 400u);

        ext14[0] = 0x11u;
        const DpcdCaps ignored = mergeDpcdExtCaps(parseDpcdCaps(base13), parseDpcdCaps(ext14));
        assert(ignored.rev == 0x12u && ignored.maxBwCode == kRateHbr2);
    }
}

static const uint8_t kDellEdid[256] = {
    0x00,0xff,0xff,0xff,0xff,0xff,0xff,0x00,0x10,0xac,0x11,0x20,0x45,0x58,0x36,0x35,
    0x0c,0x1f,0x01,0x04,0xc5,0x35,0x1e,0x78,0x3a,0xa3,0xa5,0xa7,0x56,0x51,0x9c,0x22,
    0x0f,0x50,0x54,0xa5,0x4b,0x00,0x71,0x4f,0x81,0x80,0xa9,0xc0,0xd1,0xc0,0x01,0x01,
    0x01,0x01,0x01,0x01,0x01,0x01,0x02,0x3a,0x80,0x18,0x71,0x38,0x2d,0x40,0x58,0x2c,
    0x45,0x00,0x0f,0x28,0x21,0x00,0x00,0x1e,0x00,0x00,0x00,0xfd,0x00,0x38,0x4c,0x1e,
    0x53,0x11,0x00,0x0a,0x20,0x20,0x20,0x20,0x20,0x20,0x00,0x00,0x00,0xfc,0x00,0x44,
    0x45,0x4c,0x4c,0x20,0x44,0x32,0x34,0x32,0x31,0x48,0x0a,0x20,0x00,0x00,0x00,0xff,
    0x00,0x42,0x52,0x46,0x48,0x4b,0x33,0x33,0x0a,0x20,0x20,0x20,0x20,0x20,0x01,0x2e,
    0x02,0x03,0x1d,0xf3,0x49,0x90,0x04,0x03,0x02,0x90,0x00,0x12,0x13,0x1f,0x23,0x09,
    0x07,0x07,0x67,0x03,0x0c,0x00,0x10,0x00,0x02,0x3a,0xe2,0x0f,0x01,0x01,0x1d,0x80,
    0x18,0x71,0x1c,0x16,0x20,0x58,0x2c,0x25,0x00,0x0f,0x28,0x21,0x00,0x00,0x9e,0x01,
    0x1d,0x00,0x72,0x51,0xd0,0x1e,0x20,0x6e,0x28,0x55,0x00,0x0f,0x28,0x21,0x00,0x00,
    0x1e,0x8c,0x0a,0xd0,0x8a,0x20,0xe0,0x2d,0x10,0x10,0x3e,0x96,0x00,0x0f,0x28,0x21,
    0x00,0x00,0x18,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x5e
};

static void testRealCapturedDellD2421hEdid() {
    const EdidSummary e = parseEdid(kDellEdid, sizeof(kDellEdid));
    assert(e.valid);
    assert(std::strcmp(e.mfg, "DEL") == 0);
    assert(e.productCode == 0x2011u);
    assert(std::strcmp(e.name, "DELL D2421H") == 0);
    assert(e.widthMm == 530u && e.heightMm == 300u);
    assert(e.extCount == 1u && e.extValid && e.basicAudio);
    assert(e.modeCount >= 3u);
    // Preferred mode: 1920x1080@60Hz (148.5 MHz, hfp=88, hsync=44, hbp=148, vfp=4, vsync=5, vbp=36)
    assert(e.modes[0].preferred == 1u);
    assert(e.modes[0].hdisplay == 1920u && e.modes[0].vdisplay == 1080u);
    assert(e.modes[0].pclkKhz == 148500u);
    assert(e.modes[0].hfp == 88u && e.modes[0].hsync == 44u && e.modes[0].hbp == 148u);
    assert(e.modes[0].vfp == 4u && e.modes[0].vsync == 5u && e.modes[0].vbp == 36u);
    assert(e.modes[0].vrefreshMhz == 60000u);

    // Corrupt checksum must fail cleanly
    uint8_t bad[128];
    std::memcpy(bad, kDellEdid, 128u);
    bad[127] ^= 1u;
    assert(!parseEdid(bad, 128u).valid);

    // Phase 3: range limits, standard timings, CTA SVDs, established 75Hz & refresh-rate dedup
    assert(!e.placeholder);
    assert(e.rangeVmin == 56u && e.rangeVmax == 76u);
    assert(e.rangeHminKhz == 30u && e.rangeHmaxKhz == 83u);
    assert(e.rangePclkKhz == 170000u);
    assert(e.modeCount >= 14u); // DTD + std(75Hz) + established(60/75Hz) + CTA SVDs(50/60Hz)
    auto hasMode = [&](uint16_t w, uint16_t h, uint32_t hz) {
        for (uint32_t i = 0; i < e.modeCount; ++i) {
            const auto &m = e.modes[i];
            if (m.hdisplay == w && m.vdisplay == h &&
                m.vrefreshMhz + 500u >= hz * 1000u && m.vrefreshMhz <= hz * 1000u + 500u) {
                return dpModeFitsAll(m, e, kRateHbr3, 2u, 2560u, 0u);
            }
        }
        return false;
    };
    // Both 60Hz and 50Hz MUST survive dedup and rangeVmin=56 (same pclk=148.5/74.25 MHz!)
    assert(hasMode(1920u, 1080u, 60u));
    assert(hasMode(1920u, 1080u, 50u));
    assert(hasMode(1280u,  720u, 60u));
    assert(hasMode(1280u,  720u, 50u));
    // Established & Standard 75Hz modes MUST survive alongside 60Hz
    assert(hasMode(1280u, 1024u, 60u) && hasMode(1280u, 1024u, 75u));
    assert(hasMode(1152u,  864u, 75u));
    assert(hasMode(1024u,  768u, 60u) && hasMode(1024u,  768u, 75u));
    assert(hasMode( 800u,  600u, 60u) && hasMode( 800u,  600u, 75u));
    assert(hasMode( 640u,  480u, 60u) && hasMode( 640u,  480u, 75u));
    const int best = pickBestDpMode(e, kRateHbr3, 2u, 2560u, 0u);
    assert(best == 0); // 1920x1080@60 preferred
    assert(pickMinRateIdxForMode(e.modes[best].pclkKhz, 3, 2u) == 1); // HBR (2.7G) is minimum for 1080p60 x2L

    // High-refresh & 4K60 CTA-861 VIC lookup + hardware width/link bounds
    EdidSummary hi = {};
    findAndAppendBuiltin(&hi, 0u, 0u, 0u, 16u); // 1080p60
    findAndAppendBuiltin(&hi, 0u, 0u, 0u, 63u); // 1080p120
    findAndAppendBuiltin(&hi, 2560u, 1440u, 120u, 0u);
    findAndAppendBuiltin(&hi, 0u, 0u, 0u, 97u); // 4K60
    assert(hi.modeCount == 4u);
    assert(dpModeFitsAll(hi.modes[1], hi, kRateHbr3, 2u, 2560u, 0u));  // 1080p120 fits 2L HBR3 & 2560px LM
    assert(dpModeFitsAll(hi.modes[2], hi, kRateHbr3, 2u, 2560u, 0u));  // 1440p120 fits 2L HBR3 (497.75 <= 536.76 MHz)
    assert(!dpModeFitsAll(hi.modes[3], hi, kRateHbr3, 2u, 2560u, 0u)); // 4K60 rejected by 2560px single-LM & 2L BW
    assert(dpModeFitsAll(hi.modes[3], hi, kRateHbr2, 4u, 3840u, 0u));  // 4K60 fits 4L HBR2 when maxW=3840
}

static void testPixel0MndAndTu() {
    // 148.5 MHz from 1350 MHz (HBR/HBR2/HBR3 vco_div_clk): exact M=11, N=100
    const Pixel0Mnd m1080 = solvePixel0Mnd(148500u, 1350000u);
    assert(m1080.useMnd && m1080.m == 11u && m1080.n == 100u && m1080.d == 100u);
    assert(m1080.mReg == 11u);
    assert(m1080.nReg == ((~(100u - 11u)) & 0xffffu));
    assert(m1080.dReg == ((~100u) & 0xffffu));

    // 74.25 MHz from 1350 MHz: exact M=11, N=200
    const Pixel0Mnd m720 = solvePixel0Mnd(74250u, 1350000u);
    assert(m720.useMnd && m720.m == 11u && m720.n == 200u);

    // 25.175 MHz from 810 MHz (RBR): exact 1007 / 32400
    const Pixel0Mnd mVga = solvePixel0Mnd(25175u, 810000u);
    assert(mVga.useMnd && mVga.m == 1007u && mVga.n == 32400u);

    // Non-exact rational approximation (`else` branch in solvePixel0Mnd, denominator > 0xffff):
    // 4K 59.94 Hz wideBus pixel0_clk (`296,705 kHz` from `1,350,000 kHz`, reduced `59341 / 270000` > 65535):
    const Pixel0Mnd m4k5994 = solvePixel0Mnd(296705u, 1350000u);
    assert(m4k5994.useMnd && m4k5994.m > 0u && m4k5994.n > 0u && m4k5994.n <= 0xffffu);
    const uint64_t approxHz = (1350000000ULL * m4k5994.m + m4k5994.n / 2ULL) / m4k5994.n;
    assert(approxHz >= 296704000ULL && approxHz <= 296706000ULL);

    // Stock Android OPD2515 verified HBR3 2L TU vector (`ipc_drm_dp.txt`: TU: 11 43 0 0 0 0 31)
    DpTimingMode fhd = {};
    fhd.pclkKhz = 148500u; fhd.hdisplay = 1920u; fhd.hfp = 88u; fhd.hsync = 44u; fhd.hbp = 148u;
    fhd.vdisplay = 1080u; fhd.vfp = 4u; fhd.vsync = 5u; fhd.vbp = 36u;
    const DpTuResult tuHbr3 = calcDpTu(fhd, kRateHbr3, 2u);
    assert(tuHbr3.fromTable);
    assert(tuHbr3.tuReg == 0x1fu);
    assert(tuHbr3.validBoundary == 0x002b000bu);
    assert(tuHbr3.validBoundary2 == 0u);

    // Linux moderated row: 1080p60 HBR2 2L
    const DpTuResult tuHbr2 = calcDpTu(fhd, kRateHbr2, 2u);
    assert(tuHbr2.fromTable && tuHbr2.tuReg == 31u);
    assert((tuHbr2.validBoundary & 0xffffu) == 14u && (tuHbr2.validBoundary >> 16) == 38u);
    assert((tuHbr2.validBoundary2 & 1u) == 1u);

    // Q32.32 fallback: 1080p60 HBR 2L
    const DpTuResult tuHbr = calcDpTu(fhd, kRateHbr, 2u);
    assert(!tuHbr.fromTable && tuHbr.tuReg >= 31u && tuHbr.tuReg <= 63u);
    assert((tuHbr.validBoundary & 0xffffu) >= 1u && (tuHbr.validBoundary & 0xffffu) <= (tuHbr.tuReg + 1u));
}

static void testLinkTrainingAndFallback() {
    const uint8_t crPass2L[6] = { 0x11u, 0x00u, 0x00u, 0x00u, 0x55u, 0x00u };
    assert(dpCrOk(crPass2L, 2u));
    assert(!dpCrOk(crPass2L, 4u));
    assert(!dpEqOk(crPass2L, 2u));

    const uint8_t eqPass2L[6] = { 0x77u, 0x00u, 0x01u, 0x00u, 0x00u, 0x00u };
    assert(dpCrOk(eqPass2L, 2u) && dpEqOk(eqPass2L, 2u));

    uint8_t v = 0u, p = 0u;
    const uint8_t reqAdj[6] = { 0x11u, 0x00u, 0x00u, 0x00u, 0x2au, 0x00u }; // ln0: v=2,p=2 -> clamp p=1; ln1: v=2,p=0
    dpAdjustLevels(reqAdj, 2u, &v, &p);
    assert(v == 2u && p == 1u);
    assert(dpEncodeTrainLaneByte(3u, 0u) == 0x07u); // max swing bit2 set

    int ri = 2; uint8_t ln = 2u;
    const uint8_t failAll[6] = {};
    assert(dpTrainFallback(false, failAll, &ri, 3, &ln) && ri == 1 && ln == 2u);
    assert(dpTrainFallback(false, failAll, &ri, 3, &ln) && ri == 0 && ln == 2u);
    const uint8_t cr1Only[6] = { 0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u };
    assert(dpTrainFallback(false, cr1Only, &ri, 3, &ln) && ri == 3 && ln == 1u);
    assert(dpTrainFallback(true, cr1Only, &ri, 3, &ln) == false); // 1 lane EQ fail -> stop

    // VESA DP 1.2 vs DP 1.4 TRAINING_AUX_RD_INTERVAL Clock Recovery & Channel EQ delays (`drm_dp_helper.c`):
    assert(dpClockRecoveryDelayUs(0x14u, 0x00u) == 100u);
    assert(dpClockRecoveryDelayUs(0x14u, 0x84u) == 100u);
    assert(dpChannelEqDelayUs(0x80u) == 400u);
    assert(dpChannelEqDelayUs(0x82u) == 8000u);
    assert(dpClockRecoveryDelayUs(0x12u, 0x00u) == 400u);
    assert(dpClockRecoveryDelayUs(0x12u, 0x01u) == 4000u);
    assert(dpClockRecoveryDelayUs(0x12u, 0x02u) == 8000u);
    assert(dpClockRecoveryDelayUs(0x12u, 0x03u) == 12000u);
    assert(dpClockRecoveryDelayUs(0x12u, 0x04u) == 16000u);
    assert(dpClockRecoveryDelayUs(0x12u, 0x09u) == 16000u);

    // VESA DP CTS 4.3.1.4 CR retry state machine:
    {
        uint8_t sw = 0u, pre = 0u, prevSw = 0u;
        uint32_t same = 0u;
        const uint8_t reqP1[6] = { 0x00u, 0x00u, 0x00u, 0x00u, 0x44u, 0x44u };
        const uint8_t reqP2[6] = { 0x00u, 0x00u, 0x00u, 0x00u, 0x88u, 0x88u };
        const uint8_t reqP3[6] = { 0x00u, 0x00u, 0x00u, 0x00u, 0xccu, 0xccu };
        const uint8_t reqV1[6] = { 0x00u, 0x00u, 0x00u, 0x00u, 0x11u, 0x11u };
        assert(dpCrAdvanceOrAbort(reqP1, 4u, &sw, &pre, &prevSw, &same) && sw == 0u && pre == 1u && same == 1u);
        assert(dpCrAdvanceOrAbort(reqP2, 4u, &sw, &pre, &prevSw, &same) && sw == 0u && pre == 2u && same == 2u);
        assert(dpCrAdvanceOrAbort(reqP3, 4u, &sw, &pre, &prevSw, &same) && sw == 0u && pre == 3u && same == 3u);
        assert(dpCrAdvanceOrAbort(reqP3, 4u, &sw, &pre, &prevSw, &same) && sw == 0u && pre == 3u && same == 4u);
        assert(dpCrAdvanceOrAbort(reqV1, 4u, &sw, &pre, &prevSw, &same) && sw == 1u && pre == 0u);
    }
    {
        uint8_t sw = 0u, pre = 0u, prevSw = 0u;
        uint32_t same = 0u;
        const uint8_t stuckP1[6] = { 0x00u, 0x00u, 0x00u, 0x00u, 0x44u, 0x44u };
        for (uint32_t k = 1u; k <= 4u; ++k) {
            assert(dpCrAdvanceOrAbort(stuckP1, 4u, &sw, &pre, &prevSw, &same) && same == k);
        }
        assert(!dpCrAdvanceOrAbort(stuckP1, 4u, &sw, &pre, &prevSw, &same));
    }
    {
        uint8_t sw = 3u, pre = 0u, prevSw = 2u;
        uint32_t same = 1u;
        const uint8_t askV3[6] = { 0x00u, 0x00u, 0x00u, 0x00u, 0x33u, 0x33u };
        assert(!dpCrAdvanceOrAbort(askV3, 4u, &sw, &pre, &prevSw, &same));
        sw = 0u; pre = 0u; prevSw = 0u; same = 0u;
        assert(!dpCrAdvanceOrAbort(askV3, 0u, &sw, &pre, &prevSw, &same));
        assert(!dpCrAdvanceOrAbort(askV3, 8u, &sw, &pre, &prevSw, &same));
    }
    {
        int r4 = 1; uint8_t l4 = 4u;
        uint32_t steps = 1u;
        while (dpTrainFallback(false, failAll, &r4, 2, &l4)) {
            steps++;
            assert(steps <= kDpTrainMaxAttempts);
        }
        assert(steps == 5u && l4 == 2u && r4 == 0);
    }
    {
        int rFull = 3; uint8_t lFull = 4u;
        uint32_t steps = 1u;
        for (;;) {
            const uint8_t *st = (lFull == 2u && rFull == 0) ? cr1Only : failAll;
            if (!dpTrainFallback(false, st, &rFull, 3, &lFull)) break;
            steps++;
            assert(steps <= kDpTrainMaxAttempts);
        }
        assert(steps == 12u && lFull == 1u && rFull == 0);
    }
}

static void testDpoIntfTiming() {
    // 1920x1080@60 CEA VIC 16 (wideBus=false)
    const DpoIntfTiming t = computeDpoIntfTiming(1920u, 88u, 44u, 148u, 1080u, 4u, 5u, 36u, 0u, 0u, false);
    assert(t.hsync == ((2200u << 16) | 44u));
    assert(t.vper == 1125u * 2200u);
    assert(t.vpw == 5u * 2200u);
    assert(t.dhctl == (((192u + 1920u - 1u) << 16) | 192u));
    assert(t.dvs == 41u * 2200u + 192u);
    assert(t.dve == 1121u * 2200u - 1u - 88u);
    assert(t.pol == 0u);
    assert(t.cfg2 == (1u << 4));
    assert(t.fetch == 0u); // vbp+vsw = 41 >= 24

    // Wide bus halves horizontal active/sync/bp
    const DpoIntfTiming tw = computeDpoIntfTiming(1920u, 88u, 44u, 148u, 1080u, 4u, 5u, 36u, 1u, 1u, true);
    assert(tw.hsync == ((1100u << 16) | 22u));
    assert(tw.pol == 3u);
    assert(tw.cfg2 == ((1u << 4) | 1u));

    // Short vbp+vsw triggers programmable fetch
    const DpoIntfTiming ts = computeDpoIntfTiming(1920u, 88u, 44u, 148u, 1080u, 10u, 5u, 10u, 0u, 0u, false);
    assert(ts.fetch != 0u);

    EdidSummary dummyEdid = {};
    DpTimingMode qhd60 = {};
    qhd60.pclkKhz = 241500u; qhd60.vrefreshMhz = 59951u;
    qhd60.hdisplay = 2560u; qhd60.hfp = 48u; qhd60.hsync = 32u; qhd60.hbp = 80u;
    qhd60.vdisplay = 1440u; qhd60.vfp = 3u;  qhd60.vsync = 5u;  qhd60.vbp = 33u;

    // Cross-layer NativeLegacyDisplay::dpoFits refresh-rate contract ([23, 241] Hz):
    DpTimingMode fhd280 = qhd60;
    fhd280.hdisplay = 1920u; fhd280.vdisplay = 1080u;
    fhd280.pclkKhz = 649000u; fhd280.vrefreshMhz = 240000u;
    assert(dpModeFitsAll(fhd280, dummyEdid, kRateHbr3, 4u, 2560u, 0u));
    fhd280.vrefreshMhz = 280000u;
    assert(!dpModeFitsAll(fhd280, dummyEdid, kRateHbr3, 4u, 2560u, 0u));
    DpTimingMode low20 = qhd60;
    low20.pclkKhz = 80000u; low20.vrefreshMhz = 20000u;
    assert(!dpModeFitsAll(low20, dummyEdid, kRateHbr3, 2u, 2560u, 0u));

    // Post-fallback published lane & bandwidth caps:
    assert(dpEffectivePublishLaneCap(1u, 4u, 4u) == 4u);
    assert(dpEffectivePublishLaneCap(1u, 4u, 2u) == 2u);
    assert(dpEffectivePublishLaneCap(2u, 4u, 2u) == 2u);
    const uint8_t fbCapLn = dpEffectivePublishLaneCap(1u, 4u, 2u);
    assert(dpModeFitsAll(qhd60, dummyEdid, kRateHbr, 4u, 2560u, 0u));
    assert(!dpModeFitsAll(qhd60, dummyEdid, kRateHbr, fbCapLn, 2560u, 0u));
    assert(dpModeFitsAll(qhd60, dummyEdid, kRateHbr2, fbCapLn, 2560u, 0u));

    int maxTr = dpUpdateMaxTrainableRateIdx(-1, 3, /*startRi=*/1, /*startLn=*/2u, /*trRi=*/1, /*trLn=*/2u);
    assert(maxTr == 3);
    assert(dpEffectivePublishBwCode(kRateHbr3, maxTr, kRateHbr) == kRateHbr3);
    maxTr = dpUpdateMaxTrainableRateIdx(maxTr, 3, /*startRi=*/2, /*startLn=*/2u, /*trRi=*/1, /*trLn=*/2u);
    assert(maxTr == 1);
    const uint8_t fbCapBw = dpEffectivePublishBwCode(kRateHbr3, maxTr, kRateHbr);
    assert(fbCapBw == kRateHbr);
    assert(!dpModeFitsAll(qhd60, dummyEdid, fbCapBw, 2u, 2560u, 0u));
    const int maxTrLnDrop = dpUpdateMaxTrainableRateIdx(-1, 2, /*startRi=*/1, /*startLn=*/4u, /*trRi=*/1, /*trLn=*/2u);
    assert(maxTrLnDrop == 1);
    assert(dpEffectivePublishBwCode(kRateHbr2, maxTrLnDrop, kRateHbr) == kRateHbr);
}

static void testMsaAndLinkBudget() {
    // Verify widebus + HBR3 NVID x3 scaling
    uint32_t mvid = 0u, nvid = 0u;
    computeDpMvidNvid(11u, 200u, kRateHbr3, true, &mvid, &nvid);
    // factor = 0x8000 / 200 = 163; mvid = 11*5*163*2 = 17930; nvid = 200*163*3 = 97800
    assert(mvid == 17930u && nvid == 97800u);

    // 1080p60 (148.5 MHz @ 24bpp = 3.564 Gbps) fits HBR 2-lane (4.32 Gbps) & HBR3 2-lane (12.96 Gbps), not RBR 2-lane (2.59 Gbps)
    assert(!dpModeFitsLink(148500u, kRateRbr, 2u, 24u));
    assert(dpModeFitsLink(148500u, kRateHbr, 2u, 24u));
    assert(dpModeFitsLink(148500u, kRateHbr3, 2u, 24u));
    // 4K60 (594 MHz @ 24bpp = 14.256 Gbps) fits HBR2 4-lane (17.28 Gbps), not HBR2 2-lane (8.64 Gbps)
    assert(!dpModeFitsLink(594000u, kRateHbr2, 2u, 24u));
    assert(dpModeFitsLink(594000u, kRateHbr2, 4u, 24u));
}

static void testDpAudioHelpersAndAudioReach() {
    // 1. ACR register values verified against msm_drm.ko `dp_catalog_audio_config_acr`
    assert(dpAudioAcrReg(0) == 0x80004100u); // RBR
    assert(dpAudioAcrReg(1) == 0x80004110u); // HBR
    assert(dpAudioAcrReg(2) == 0x80004120u); // HBR2
    assert(dpAudioAcrReg(3) == 0x80004130u); // HBR3
    assert(dpAudioAcrReg(9) == 0x80004130u); // clamped

    // 2. Safe-to-exit levels (stock 2L = 8, 4L = 5, 1L = 14)
    assert(dpAudioSafeToExitLevel(4u) == 5u);
    assert(dpAudioSafeToExitLevel(2u) == 8u);
    assert(dpAudioSafeToExitLevel(1u) == 14u);

    // 3. SDP config bits
    const uint32_t sdpNoIsrc = dpAudioSdpCfgVal(0u, false);
    const uint32_t sdpIsrc   = dpAudioSdpCfgVal(0u, true);
    assert((sdpNoIsrc & (1u << 6)) == 0u && (sdpNoIsrc & (1u << 20)) != 0u);
    assert((sdpIsrc & (1u << 6)) != 0u);

    // 4. EDID monitor name sanitizer
    char nm[32] = {};
    dpAudioSanitizeName("DELL D2421H  ", nm, sizeof(nm));
    assert(std::strcmp(nm, "DELL D2421H") == 0);
    dpAudioSanitizeName("AAA", nm, sizeof(nm));
    assert(std::strcmp(nm, "DisplayPort") == 0);
    dpAudioSanitizeName("", nm, sizeof(nm));
    assert(std::strcmp(nm, "DisplayPort") == 0);

    // 5. AudioReach DISPLAY_PORT_RX_0 packet builders
    uint8_t pkt[512] = {};
    const ArFormat fmt = { 48000u, 16u, 2u };
    const uint32_t nBeOpen  = ar_open_dp_device(pkt, sizeof(pkt), 0x2004u, 1u);
    assert(nBeOpen > 24u && nBeOpen <= 512u);
    const uint32_t nBeCfg   = ar_config_dp_device(pkt, sizeof(pkt), 0x2004u, 2u, &fmt, 0u, 0u, 0u);
    assert(nBeCfg > 24u && nBeCfg <= 512u);
    const uint32_t nFeOpen  = ar_open_dp_stream(pkt, sizeof(pkt), 0x2004u, 3u);
    assert(nFeOpen > 24u && nFeOpen <= 512u);
    const uint32_t nFeCfg   = ar_config_dp_stream(pkt, sizeof(pkt), 0x2004u, 4u, &fmt);
    assert(nFeCfg > 24u && nFeCfg <= 512u);
    const uint32_t nFeShmem = ar_config_dp_shmem(pkt, sizeof(pkt), 0x2004u, 5u, &fmt);
    assert(nFeShmem > 24u && nFeShmem <= 512u);
    const uint32_t nWr      = ar_write_dp(pkt, sizeof(pkt), 0x2004u, 16u, 0x120010000ULL, 0x99u, 1920u);
    assert(nWr == 68u);
}

struct MockBridge {
    const uint8_t *src;
    uint8_t  blockBase;
    uint32_t curOff;
    uint32_t motReadIdx;
    uint32_t offsetWrites;
    uint32_t segReads;
    uint32_t motReads;
    uint32_t segAttempts;
    uint32_t segFailAttempts;
    bool     segAlwaysCorrupt;
    bool     motWorks;
    bool     motIgnoresOffset;
    bool     motActive;
    bool     abortOnDelay;
    uint32_t delayCalls;
    uint32_t lastDelayMs;
    uint32_t lastSegTries;
};

static bool mockWriteOffset(void *ctx, uint8_t off, bool noStop, uint32_t tries) {
    (void)tries;
    MockBridge *m = static_cast<MockBridge *>(ctx);
    m->offsetWrites++;
    m->curOff = off;
    if (noStop) {
        m->motActive = true;
        m->motReadIdx = 0u;
    } else {
        m->motActive = false;
        if (off == m->blockBase) m->segAttempts++;
    }
    return true;
}

static bool mockRead16(void *ctx, uint8_t *dst, bool noStop, uint32_t tries) {
    MockBridge *m = static_cast<MockBridge *>(ctx);
    const bool mot = m->motActive;
    if (mot) {
        m->motReads++;
    } else {
        m->segReads++;
        m->lastSegTries = tries;
    }
    bool good = false;
    uint32_t srcOff = m->curOff;
    if (mot) {
        good = m->motWorks;
        if (m->motIgnoresOffset) {
            srcOff = m->motReadIdx * 16u;
            m->motReadIdx++;
        }
    } else {
        good = (m->segAttempts > m->segFailAttempts) && !m->segAlwaysCorrupt;
    }
    if (good && srcOff + 16u <= 256u) {
        std::memcpy(dst, m->src + srcOff, 16u);
    } else {
        std::memset(dst, 0xff, 16u);
    }
    m->curOff += 16u;
    if (!noStop) m->motActive = false;
    return true;
}

static bool mockDelayMs(void *ctx, uint32_t ms) {
    MockBridge *m = static_cast<MockBridge *>(ctx);
    m->delayCalls++;
    m->lastDelayMs = ms;
    return !m->abortOnDelay;
}

static void testEdidBlockBridgeRetry() {
    // Independent vector: real 256-byte Dell D2421H EDID captured on stock OPD2515
    // (base block 0..127 header+checksum; CTA-861 extension block 128..255 checksum).
    assert(edidBlockContentOk(kDellEdid, true));
    assert(edidBlockContentOk(kDellEdid + 128u, false));

    // Header/extension-tag/checksum validation edge cases.
    uint8_t bad[128];
    std::memcpy(bad, kDellEdid, 128u);
    bad[127] ^= 0x01u;
    assert(!edidBlockContentOk(bad, true));        // corrupted base checksum
    assert(!edidBlockContentOk(bad, false));
    std::memcpy(bad, kDellEdid + 128u, 128u);
    bad[127] ^= 0x01u;
    assert(!edidBlockContentOk(bad, false));       // corrupted extension checksum
    std::memset(bad, 0x00, 128u);
    assert(!edidBlockContentOk(bad, true));
    assert(!edidBlockContentOk(bad, false));       // all-0x00 extension readback rejected
    std::memset(bad, 0xff, 128u);
    assert(!edidBlockContentOk(bad, true));        // all-0xFF readback
    assert(!edidBlockContentOk(bad, false));       // 128*0xFF checksum != 0
    // Repeated Base Block returned for an extension read (checksum is valid, must reject)
    assert(!edidBlockContentOk(kDellEdid, false));
    // Broken base header with fixed checksum: base rejects header, checksum-only accepts
    std::memcpy(bad, kDellEdid, 128u);
    bad[0] = 0x01u;
    uint8_t sum = 0u;
    for (int j = 0; j < 127; ++j) sum = static_cast<uint8_t>(sum + bad[j]);
    bad[127] = static_cast<uint8_t>(0u - sum);
    assert(!edidBlockContentOk(bad, true));
    assert(edidBlockContentOk(bad, false));
    // Other valid non-zero extension tags (e.g. DisplayID 0x70) with fixed checksum
    std::memcpy(bad, kDellEdid + 128u, 128u);
    bad[0] = 0x70u;
    sum = 0u;
    for (int j = 0; j < 127; ++j) sum = static_cast<uint8_t>(sum + bad[j]);
    bad[127] = static_cast<uint8_t>(0u - sum);
    assert(edidBlockContentOk(bad, false));

    // Red: legacy MOT chained read alone fails on a bridge that does not support MOT
    // (all chained 16-byte reads return 0xFF), even when the sink EDID is valid.
    MockBridge legacy = {};
    legacy.src = kDellEdid;
    legacy.blockBase = 0x00u;
    legacy.motWorks = false;
    EdidBlockIo legacyIo = { &legacy, mockWriteOffset, mockRead16, mockDelayMs };
    uint8_t legacyBuf[128];
    std::memset(legacyBuf, 0x5a, sizeof(legacyBuf));
    assert(!readEdidBlockLegacyMot(legacyIo, 0x00u, legacyBuf, true));
    assert(legacy.motReads == 8u && legacy.segReads == 0u);

    // Green: AG9311-style bridge fails MOT first, then is still loading EDID for the
    // first 2 segmented attempts (0xFF fails checksum), then returns the real Dell EDID.
    MockBridge bridge = {};
    bridge.src = kDellEdid;
    bridge.blockBase = 0x00u;
    bridge.segFailAttempts = 2;
    bridge.motWorks = false;
    EdidBlockIo io = { &bridge, mockWriteOffset, mockRead16, mockDelayMs };
    EdidBlockStats stats = {};
    uint8_t base[128];
    std::memset(base, 0x00, sizeof(base));
    assert(readEdidBlockRobust(io, 0x00u, base, true, &stats));
    assert(std::memcmp(base, kDellEdid, 128u) == 0);
    assert(stats.motAttempts == 1u && stats.segAttempts == 3u && stats.segRetries == 2u);
    assert(bridge.motReads == 8u);
    assert(bridge.segAttempts == 3u);
    assert(bridge.offsetWrites == 1u + 3u * 8u);
    assert(bridge.segReads == 3u * 8u);
    assert(bridge.lastSegTries == 8u);             // auxTry tries=8 margin retained
    assert(bridge.delayCalls == 2u && bridge.lastDelayMs == kEdidBlockRetryMs);

    // Fast path: normal DP sink supporting MOT succeeds on the first legacy read with
    // zero segmented reads, zero retries and zero extra delay/AUX traffic.
    MockBridge normal = {};
    normal.src = kDellEdid;
    normal.blockBase = 0x00u;
    normal.motWorks = true;
    normal.segAlwaysCorrupt = true;
    EdidBlockIo normalIo = { &normal, mockWriteOffset, mockRead16, mockDelayMs };
    EdidBlockStats normalStats = {};
    uint8_t normalBuf[128];
    std::memset(normalBuf, 0x00, sizeof(normalBuf));
    assert(readEdidBlockRobust(normalIo, 0x00u, normalBuf, true, &normalStats));
    assert(std::memcmp(normalBuf, kDellEdid, 128u) == 0);
    assert(normalStats.motAttempts == 1u && normalStats.segAttempts == 0u && normalStats.segRetries == 0u);
    assert(normal.motReads == 8u && normal.segReads == 0u);
    assert(normal.delayCalls == 0u);

    // Extension block after AG9311 fallback: MOT fails, segmented read succeeds once.
    MockBridge ext = {};
    ext.src = kDellEdid;
    ext.blockBase = 0x80u;
    ext.motWorks = false;
    EdidBlockIo extIo = { &ext, mockWriteOffset, mockRead16, mockDelayMs };
    EdidBlockStats extStats = {};
    uint8_t extBuf[128];
    std::memset(extBuf, 0x00, sizeof(extBuf));
    assert(readEdidBlockRobust(extIo, 0x80u, extBuf, false, &extStats));
    assert(std::memcmp(extBuf, kDellEdid + 128u, 128u) == 0);
    assert(extStats.motAttempts == 1u && extStats.segAttempts == 1u && extStats.segRetries == 0u);
    assert(ext.motReads == 8u && ext.segReads == 8u && ext.segAttempts == 1u);
    assert(ext.offsetWrites == 1u + 8u);

    // Repeated-start DP sink whose MOT read ignores offset 0x80 and returns Block 0:
    // extension content check must reject it (duplicate Base Block) and fall back to
    // segmented reads that fetch the real CTA-861 extension block.
    MockBridge dup = {};
    dup.src = kDellEdid;
    dup.blockBase = 0x80u;
    dup.motWorks = true;
    dup.motIgnoresOffset = true;
    EdidBlockIo dupIo = { &dup, mockWriteOffset, mockRead16, mockDelayMs };
    EdidBlockStats dupStats = {};
    uint8_t dupBuf[128];
    std::memset(dupBuf, 0x00, sizeof(dupBuf));
    assert(readEdidBlockRobust(dupIo, 0x80u, dupBuf, false, &dupStats));
    assert(std::memcmp(dupBuf, kDellEdid + 128u, 128u) == 0);
    assert(dupStats.motAttempts == 1u && dupStats.segAttempts == 1u && dupStats.segRetries == 0u);
    assert(dup.motReads == 8u && dup.segReads == 8u);

    // Bounded failure: MOT fails and all 6 segmented retries fail -> returns false,
    // retries capped at kEdidBlockAttempts with kEdidBlockRetryMs spacing.
    MockBridge dead = {};
    dead.src = kDellEdid;
    dead.blockBase = 0x00u;
    dead.segFailAttempts = 100;
    dead.motWorks = false;
    EdidBlockIo deadIo = { &dead, mockWriteOffset, mockRead16, mockDelayMs };
    EdidBlockStats deadStats = {};
    uint8_t deadBuf[128];
    assert(!readEdidBlockRobust(deadIo, 0x00u, deadBuf, true, &deadStats));
    assert(deadStats.motAttempts == 1u && deadStats.segAttempts == kEdidBlockAttempts);
    assert(deadStats.segRetries == kEdidBlockAttempts - 1u);
    assert(dead.delayCalls == kEdidBlockAttempts - 1u);
    assert(dead.offsetWrites == 1u + kEdidBlockAttempts * 8u);
    assert(dead.segReads == kEdidBlockAttempts * 8u && dead.motReads == 8u);

    // Abort semantics: if the retry delay callback reports HPD lost, stop retrying
    // immediately instead of waiting through the remaining attempts.
    MockBridge unplug = {};
    unplug.src = kDellEdid;
    unplug.blockBase = 0x00u;
    unplug.segFailAttempts = 100;
    unplug.motWorks = false;
    unplug.abortOnDelay = true;
    EdidBlockIo unplugIo = { &unplug, mockWriteOffset, mockRead16, mockDelayMs };
    EdidBlockStats unplugStats = {};
    uint8_t unplugBuf[128];
    assert(!readEdidBlockRobust(unplugIo, 0x00u, unplugBuf, true, &unplugStats));
    assert(unplugStats.segAttempts == 1u && unplugStats.segRetries == 1u);
    assert(unplug.delayCalls == 1u);
}

static const uint8_t kLgUltraFine4kEdid[256] = {
    0x00,0xff,0xff,0xff,0xff,0xff,0xff,0x00,0x1e,0x6d,0x7b,0x5b,0xa5,0x76,0x01,0x00,
    0x0b,0x1e,0x01,0x04,0xb5,0x35,0x1e,0x78,0x80,0x3e,0x31,0xae,0x50,0x47,0xac,0x27,
    0x0c,0x50,0x54,0x20,0x00,0x00,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,
    0x01,0x01,0x01,0x01,0x01,0x01,0x50,0xd0,0x00,0xa0,0xf0,0x70,0x3e,0x80,0x30,0x20,
    0x63,0x0c,0x0d,0x27,0x21,0x00,0x00,0x1a,0x00,0x00,0x00,0xff,0x00,0x30,0x31,0x31,
    0x4e,0x54,0x4b,0x46,0x32,0x54,0x39,0x30,0x39,0x0a,0x00,0x00,0x00,0xfd,0x00,0x30,
    0x3c,0x1e,0x87,0x3c,0x01,0x0a,0x20,0x20,0x20,0x20,0x20,0x20,0x00,0x00,0x00,0xfc,
    0x00,0x4c,0x47,0x20,0x55,0x6c,0x74,0x72,0x61,0x46,0x69,0x6e,0x65,0x0a,0x02,0x98,
    0x70,0x12,0x79,0x00,0x00,0x01,0x00,0x0c,0x8e,0x12,0x6e,0x0a,0x00,0x10,0x00,0x09,
    0x50,0x78,0x4e,0x77,0x29,0x00,0x10,0x6b,0xed,0x88,0x22,0xd6,0x3b,0x47,0x15,0xae,
    0x75,0x66,0x62,0x7c,0xaa,0xae,0xc2,0x03,0x00,0x3c,0xbb,0x9c,0x00,0x04,0x1f,0x0d,
    0x4f,0x00,0x07,0x80,0x1f,0x00,0x61,0x07,0x35,0x00,0x00,0x00,0x07,0x00,0xa2,0x5b,
    0x00,0x04,0xff,0x09,0x4f,0x00,0x07,0x80,0x1f,0x00,0x9f,0x05,0x28,0x00,0x00,0x00,
    0x07,0x00,0x13,0x34,0x00,0x04,0x7f,0x07,0x4f,0x00,0x07,0x80,0x1f,0x00,0x37,0x04,
    0x1e,0x00,0x00,0x00,0x07,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x2b,0x90
};

struct MockEddcSink {
    const uint8_t *src;
    uint32_t srcLen;
    uint8_t  curSeg;
    uint8_t  curOff;
    bool     motWorks;
    bool     ignoreSegment;
    bool     failSegAttemptsOnce;
    bool     abortOnDelay;
    uint32_t segWrites;
    uint32_t segChunkAttempts;
    uint32_t delayCalls;
};

static bool mockEddcWriteSeg(void *ctx, uint8_t seg, bool noStop, uint32_t tries) {
    (void)tries;
    MockEddcSink *s = static_cast<MockEddcSink *>(ctx);
    s->segWrites++;
    if (!s->ignoreSegment) s->curSeg = seg;
    if (!noStop) s->curSeg = 0u;
    return true;
}

static bool mockEddcWriteOff(void *ctx, uint8_t off, bool noStop, uint32_t tries) {
    (void)tries;
    MockEddcSink *s = static_cast<MockEddcSink *>(ctx);
    s->curOff = off;
    if (s->curSeg > 0u && (off == 0x00u || off == 0x80u) && !s->motWorks) {
        s->segChunkAttempts++;
    }
    if (!noStop) s->curSeg = 0u;
    return true;
}

static bool mockEddcRead16(void *ctx, uint8_t *dst, bool noStop, uint32_t tries) {
    (void)tries;
    MockEddcSink *s = static_cast<MockEddcSink *>(ctx);
    const bool motChainRead = noStop;
    const bool corruptSeg1 = (s->curSeg > 0u && s->failSegAttemptsOnce && s->segChunkAttempts <= 2u);
    const uint32_t absOff = static_cast<uint32_t>(s->curSeg) * 256u + s->curOff;
    if ((!motChainRead || s->motWorks) && !corruptSeg1 && absOff + 16u <= s->srcLen) {
        std::memcpy(dst, s->src + absOff, 16u);
    } else {
        std::memset(dst, 0xff, 16u);
    }
    s->curOff = static_cast<uint8_t>(s->curOff + 16u);
    if (!noStop) s->curSeg = 0u;
    return true;
}

static bool mockEddcDelayMs(void *ctx, uint32_t ms) {
    (void)ms;
    MockEddcSink *s = static_cast<MockEddcSink *>(ctx);
    s->delayCalls++;
    return !s->abortOnDelay;
}

static void fixEdidChecksum(uint8_t blk[128]) {
    uint8_t sum = 0u;
    for (uint32_t i = 0u; i < 127u; ++i) sum = static_cast<uint8_t>(sum + blk[i]);
    blk[127] = static_cast<uint8_t>(0u - sum);
}

static void testLgUltraFineDisplayIdAndMultiBlockEdid() {
    const EdidProductIdentity pid = decodeEdidProductIdentity(kLgUltraFine4kEdid, sizeof(kLgUltraFine4kEdid));
    assert(pid.valid);
    assert(std::strcmp(pid.mfg, "GSM") == 0);
    assert(pid.vendorId == 0x1e6du);
    assert(pid.productId == 0x5b7bu);
    assert(pid.serialNumber == 0x000176a5u);
    assert(pid.week == 11u && pid.year == 2020u);
    assert(std::strcmp(pid.name, "LG UltraFine") == 0);

    uint8_t zeroVendor[128];
    std::memcpy(zeroVendor, kLgUltraFine4kEdid, 128u);
    zeroVendor[8] = 0x00u; zeroVendor[9] = 0x00u;
    zeroVendor[16] = 0xffu;
    fixEdidChecksum(zeroVendor);
    const EdidProductIdentity zpid = decodeEdidProductIdentity(zeroVendor, 128u);
    assert(zpid.valid && zpid.mfg[0] == '\0' && zpid.vendorId == 0u && zpid.week == 0u && zpid.year == 2020u);

    // Default `dp-wide=0` path (`parseEdidWithExtensions`): parses DisplayID Type I modes -> selects 2560x1440@60!
    const EdidSummary lg = parseEdidWithExtensions(kLgUltraFine4kEdid, sizeof(kLgUltraFine4kEdid));
    assert(lg.valid && lg.extCount == 2u && lg.extValid);
    assert(lg.modeCount == 5u);

    auto findMode = [&](const EdidSummary &s, uint16_t w, uint16_t h) -> const DpTimingMode * {
        for (uint32_t i = 0u; i < s.modeCount; ++i) {
            if (s.modes[i].hdisplay == w && s.modes[i].vdisplay == h) return &s.modes[i];
        }
        return nullptr;
    };
    const DpTimingMode *m4k  = findMode(lg, 3840u, 2160u);
    const DpTimingMode *m3k  = findMode(lg, 3360u, 1890u);
    const DpTimingMode *mQhd = findMode(lg, 2560u, 1440u);
    const DpTimingMode *mFhd = findMode(lg, 1920u, 1080u);
    const DpTimingMode *mVga = findMode(lg,  640u,  480u);
    assert(m4k && m3k && mQhd && mFhd && mVga);
    assert(mQhd->pclkKhz == 234590u && mQhd->vrefreshMhz == 60000u);
    assert(mFhd->pclkKhz == 133320u && mFhd->vrefreshMhz == 60000u);

    const int bestLg = pickBestDpMode(lg, kRateHbr2, 4u, 2560u, 0u);
    assert(bestLg >= 0 && lg.modes[bestLg].hdisplay == 2560u && lg.modes[bestLg].vdisplay == 1440u);

    uint8_t clean[kMaxEdidBytes] = {};
    const uint32_t cleanLen256 = sanitizePublishedEdid(kLgUltraFine4kEdid, 256u, clean);
    assert(cleanLen256 == 256u && clean[126] == 1u);
    assert(edidBlockContentOk(clean, true) && edidBlockContentOk(clean + 128u, false));

    // Full 3-block (384B) EDID: Block 1 = DisplayID 0x70, Block 2 = CTA-861 0x02 with audio & 720p60:
    uint8_t edid384[384] = {};
    std::memcpy(edid384, kLgUltraFine4kEdid, 256u);
    std::memcpy(edid384 + 256u, kDellEdid + 128u, 128u);

    MockEddcSink sinkMot = {};
    sinkMot.src = edid384;
    sinkMot.srcLen = sizeof(edid384);
    sinkMot.motWorks = true;
    EdidBlockIo motIo = { &sinkMot, mockEddcWriteOff, mockEddcRead16, mockEddcDelayMs };
    EdidBlockStats motSt = {};
    uint32_t segFails = 0u;
    uint8_t out384[kMaxEdidBytes] = {};
    assert(readEdidAllBlocksRobust(motIo, mockEddcWriteSeg, out384, &motSt, &segFails) == 384u);
    assert(std::memcmp(out384, edid384, 384u) == 0 && segFails == 0u);
    assert(sinkMot.segWrites == 1u && motSt.segAttempts == 0u);

    MockEddcSink sinkSeg = {};
    sinkSeg.src = edid384;
    sinkSeg.srcLen = sizeof(edid384);
    sinkSeg.motWorks = false;
    sinkSeg.failSegAttemptsOnce = true;
    EdidBlockIo segIo = { &sinkSeg, mockEddcWriteOff, mockEddcRead16, mockEddcDelayMs };
    EdidBlockStats segSt = {};
    std::memset(out384, 0, sizeof(out384));
    assert(readEdidAllBlocksRobust(segIo, mockEddcWriteSeg, out384, &segSt, &segFails) == 384u);
    assert(std::memcmp(out384, edid384, 384u) == 0 && segFails == 0u);
    assert(sinkSeg.delayCalls == 1u);

    const EdidSummary lg3 = parseEdidWithExtensions(out384, 384u);
    assert(lg3.valid && lg3.extValid && lg3.basicAudio);
    assert(findMode(lg3, 2560u, 1440u) != nullptr && findMode(lg3, 1280u, 720u) != nullptr);
    assert(sanitizePublishedEdid(out384, 384u, clean) == 384u && clean[126] == 2u);

    // `dp-wide=1` path (`parseEdidInto` + `parseEdidExtensions(..., /*addModes=*/false)` + `completeModes`):
    // sets `extValid = true` and `basicAudio = true` from Block 2 CTA-861, adds DisplayID modes with
    // `preferred` preserved, and ALSO parses Block 2 CTA-861 standard SVDs (`VIC 4` = 1280x720@60)!
    EdidSummary lgWide = {};
    parseEdidInto(out384, 384u, &lgWide);
    assert(lgWide.valid && !lgWide.basicAudio && lgWide.modeCount == 2u);
    parseEdidExtensions(out384, 384u, &lgWide, false);
    assert(lgWide.extValid && lgWide.basicAudio && lgWide.modeCount == 2u);
    opd2515_dpwide::Extras lgWideEx = {};
    opd2515_dpwide::completeModes(out384, 384u, kRateHbr2, 4u, &lgWide, &lgWideEx);
    assert(lgWideEx.badBlocks == 0u);
    assert(findMode(lgWide, 3840u, 2160u) != nullptr && findMode(lgWide, 3840u, 2160u)->preferred == 1u);
    assert(findMode(lgWide, 2560u, 1440u) != nullptr);
    assert(findMode(lgWide, 1280u, 720u) != nullptr); // Block 2 CTA-861 VIC 4 SVD preserved in dp-wide=1!

    MockEddcSink sinkNoSeg = {};
    sinkNoSeg.src = edid384;
    sinkNoSeg.srcLen = sizeof(edid384);
    sinkNoSeg.motWorks = true;
    sinkNoSeg.ignoreSegment = true;
    EdidBlockIo noSegIo = { &sinkNoSeg, mockEddcWriteOff, mockEddcRead16, mockEddcDelayMs };
    assert(readEdidAllBlocksRobust(noSegIo, mockEddcWriteSeg, out384, nullptr, &segFails) == 256u);
    assert(segFails == 1u);

    MockEddcSink sinkAbort = {};
    sinkAbort.src = edid384;
    sinkAbort.srcLen = sizeof(edid384);
    sinkAbort.motWorks = false;
    sinkAbort.failSegAttemptsOnce = true;
    sinkAbort.abortOnDelay = true;
    EdidBlockIo abortIo = { &sinkAbort, mockEddcWriteOff, mockEddcRead16, mockEddcDelayMs };
    assert(readEdidAllBlocksRobust(abortIo, mockEddcWriteSeg, out384, nullptr, &segFails) == 0u);
    assert(segFails == 1u); // HPD abort does not count as segmentFail

    // DisplayID v2.0 (`0x20`) extension block containing BOTH Type VII (`0x22`, 21-byte stride)
    // AND legacy Type I (`0x03`, 10 kHz units, e.g. 1920x1080@60) + DisplayID CTA (`0x81`, VIC 4 + VIC 97)
    uint8_t did2[256] = {};
    std::memcpy(did2, kLgUltraFine4kEdid, 128u);
    did2[126] = 1u;
    fixEdidChecksum(did2);
    uint8_t *x = did2 + 128u;
    x[0] = 0x70u; x[1] = 0x20u; x[2] = 53u;
    // Block A: Type VII (`0x22`, rev=2 with 1 extra byte -> 21-byte stride), 2560x1440@60 preferred
    x[5] = 0x22u; x[6] = 0x12u; x[7] = 21u;
    std::memcpy(x + 8u, kLgUltraFine4kEdid + 128u + 42u + 20u, 20u);
    x[8] = 0x5du; x[9] = 0x94u; x[10] = 0x03u;
    x[11] = 0x84u; // preferred bit 7 = 1
    x[28] = 0xaau;
    // Block B: Type I (`0x03`, 10 kHz units) inside a DisplayID 2.0 (`0x20`) section (1920x1080@60)
    x[29] = 0x03u; x[30] = 0x00u; x[31] = 20u;
    std::memcpy(x + 32u, kLgUltraFine4kEdid + 128u + 42u + 40u, 20u);
    // Block C: DisplayID CTA data block (`0x81`) advertising VIC 4 (1280x720@60) & VIC 90 (2560x1080@60)
    x[52] = 0x81u; x[53] = 0x00u; x[54] = 3u;
    x[55] = 0x42u; x[56] = 4u; x[57] = 90u;
    uint8_t dsum = 0u;
    for (uint32_t i = 1u; i < 5u + 53u; ++i) dsum = static_cast<uint8_t>(dsum + x[i]);
    x[5u + 53u] = static_cast<uint8_t>(0u - dsum);
    fixEdidChecksum(x);

    const EdidSummary eDid2 = parseEdidWithExtensions(did2, sizeof(did2));
    assert(eDid2.valid && eDid2.extValid);
    const DpTimingMode *mDid2 = findMode(eDid2, 2560u, 1440u);
    assert(mDid2 && mDid2->pclkKhz == 234590u && mDid2->preferred == 1u);
    // Both Type I (`0x03`) and DisplayID CTA (`0x81`) modes MUST be parsed under DisplayID 2.0 (`0x20`)!
    assert(findMode(eDid2, 1920u, 1080u) != nullptr);
    assert(findMode(eDid2, 1280u, 720u) != nullptr);
    assert(findMode(eDid2, 2560u, 1080u) != nullptr);

    // Same DisplayID 2.0 vector through `dp-wide=1` (`completeModes`): preserves `preferred == 1u` & `0x81` SVDs!
    {
        uint8_t did2NoBase4k[256] = {};
        std::memcpy(did2NoBase4k, did2, sizeof(did2));
        // Replace Block 0 DTD #0 with an empty descriptor so 2560x1440@60 `preferred` comes solely from DisplayID!
        std::memset(did2NoBase4k + 54u, 0, 18u);
        did2NoBase4k[57] = 0x10u;
        fixEdidChecksum(did2NoBase4k);
        EdidSummary sWideDid2 = {};
        opd2515_dpwide::Extras exDid2 = {};
        parseEdidInto(did2NoBase4k, sizeof(did2NoBase4k), &sWideDid2);
        parseEdidExtensions(did2NoBase4k, sizeof(did2NoBase4k), &sWideDid2, false);
        opd2515_dpwide::completeModes(did2NoBase4k, sizeof(did2NoBase4k), kRateHbr2, 4u, &sWideDid2, &exDid2);
        assert(exDid2.badBlocks == 0u && sWideDid2.extValid);
        const DpTimingMode *wQhd = findMode(sWideDid2, 2560u, 1440u);
        assert(wQhd && wQhd->preferred == 1u);
        assert(findMode(sWideDid2, 1920u, 1080u) != nullptr);
        assert(findMode(sWideDid2, 1280u, 720u) != nullptr);
        assert(findMode(sWideDid2, 2560u, 1080u) != nullptr);
    }

    // Corrupt DisplayID inner checksum MUST be rejected in BOTH `dp-wide=0` and `dp-wide=1` (`completeModes`)!
    x[8] ^= 0x01u;
    fixEdidChecksum(x);
    const EdidSummary eBadDid = parseEdidWithExtensions(did2, sizeof(did2));
    assert(eBadDid.valid && !eBadDid.extValid && findMode(eBadDid, 2560u, 1440u) == nullptr);
    {
        EdidSummary eBadWide = {};
        opd2515_dpwide::Extras exBad = {};
        parseEdidInto(did2, sizeof(did2), &eBadWide);
        parseEdidExtensions(did2, sizeof(did2), &eBadWide, false);
        opd2515_dpwide::completeModes(did2, sizeof(did2), kRateHbr2, 4u, &eBadWide, &exBad);
        assert(eBadWide.valid && !eBadWide.extValid && exBad.badBlocks == 1u);
        assert(findMode(eBadWide, 2560u, 1440u) == nullptr && findMode(eBadWide, 1920u, 1080u) == nullptr);
    }

    uint8_t ovfDesc[20] = {};
    ovfDesc[4] = 0xffu; ovfDesc[5] = 0xffu;
    ovfDesc[6] = 0x4fu; ovfDesc[12] = 0x9fu; ovfDesc[13] = 0x05u; ovfDesc[14] = 0x28u;
    DpTimingMode dummyM = {};
    assert(!parseDisplayIdDetailedTiming(ovfDesc, false, &dummyM));

    // Publication, S1 rebuild, seqcount mode-switch, single-flight work queue, and IODisplay sync tests:
    {
        const EdidSummary eLgPub = parseEdidWithExtensions(kLgUltraFine4kEdid, sizeof(kLgUltraFine4kEdid));
        int qhdIdx = -1, fhdIdx = -1;
        for (uint32_t i = 0u; i < eLgPub.modeCount; ++i) {
            if (eLgPub.modes[i].hdisplay == 2560u && eLgPub.modes[i].vdisplay == 1440u) qhdIdx = static_cast<int>(i);
            if (eLgPub.modes[i].hdisplay == 1920u && eLgPub.modes[i].vdisplay == 1080u) fhdIdx = static_cast<int>(i);
        }
        assert(qhdIdx >= 0 && fhdIdx >= 0);
        uint8_t pubMap[32] = {};
        uint32_t pubCnt = 0u, pubChosen = 0u;

        assert(selectDpPublishedModes(true, true, true, true, eLgPub, qhdIdx, 0x0au, 4u, 0x0au, 4u, 2560u, 0u,
                                      32u, pubMap, &pubCnt, &pubChosen));
        assert(pubCnt == 3u && pubChosen < pubCnt && pubMap[pubChosen] == static_cast<uint8_t>(qhdIdx));
        assert(selectDpPublishedModes(true, true, true, true, eLgPub, qhdIdx, 0x0au, 4u, 0x0au, 4u, 2560u, 0u,
                                      1u, pubMap, &pubCnt, &pubChosen));
        assert(pubCnt == 1u && pubChosen == 0u && pubMap[0] == static_cast<uint8_t>(qhdIdx));
        assert(!selectDpPublishedModes(true, false, true, true, eLgPub, qhdIdx, 0x0au, 4u, 0x0au, 4u, 2560u, 0u,
                                       32u, pubMap, &pubCnt, &pubChosen));
        assert(!selectDpPublishedModes(true, true, false, true, eLgPub, fhdIdx, 0x06u, 4u, 0x14u, 2u, 2560u, 0u,
                                       32u, pubMap, &pubCnt, &pubChosen));
        assert(!selectDpPublishedModes(true, true, true, true, eLgPub, fhdIdx, 0x06u, 4u, 0x14u, 2u, 2560u, 0u,
                                       32u, pubMap, &pubCnt, &pubChosen));
        assert(!selectDpPublishedModes(true, true, true, true, eLgPub, fhdIdx, 0x06u, 2u, 0x14u, 2u, 2560u, 0u,
                                       32u, pubMap, &pubCnt, &pubChosen));
        // If `chosenEdidIdx` fits `fitTrained` but does NOT fit `fitCap` when `maxOutModes` truncates: MUST reject!
        assert(!selectDpPublishedModesChecked(
            true, true, true, true, 3u, /*chosenEdidIdx=*/2, 4u, 4u, /*maxOutModes=*/1u,
            pubMap, &pubCnt, &pubChosen,
            [](uint32_t) { return true; },
            [](uint32_t idx) { return idx != 2u; }));

        assert(!dpNeedsS1Rebuild(false, false, false, true, true));
        assert(!dpNeedsS1Rebuild(true, false, false, false, false));
        assert(dpNeedsS1Rebuild(true, false, false, false, true));
        assert(dpNeedsS1Rebuild(true, false, true,  false, false));
        assert(dpNeedsS1Rebuild(true, false, true,  true,  true));

        assert(!dpShouldAbortTrain(true, false, false, true, false, false, false, false, 4));
        assert(!dpShouldAbortTrain(true, false, false, true, false, false, false, false, 2));
        assert(dpShouldAbortTrain(true, true, false, true, false, false, true, false, 4));
        assert(dpShouldAbortTrain(true, false, true, true, false, false, false, false, 4));
        assert(dpShouldAbortTrain(false, false, false, true, false, false, false, false, 4));
        assert(dpShouldAbortTrain(true, false, false, false, false, false, false, false, 4));
        assert(dpShouldAbortTrain(true, false, false, true, false, false, false, true, 4));
        assert(dpShouldAbortTrain(true, false, false, true, false, false, false, false, 1)); // S1-only MUST abort S2 train!
        assert(dpShouldAbortTrain(true, false, false, true, false, false, false, false, 0));

        assert(dpShouldReconcileAfterModeSwitchFail(5u, 5u));  // recovers on BOTH dp-wide=0 and dp-wide=1
        assert(!dpShouldReconcileAfterModeSwitchFail(5u, 6u)); // sleep/wake epoch advanced -> screenOn owns reconcile

        bool retry = false;
        uint8_t edidIdx = 0xffu;
        assert(!finalizeDpModeEdidIdxAttempt(2u, 1u, 5u, 2u, 32u, 3u, 4u, &retry, &edidIdx));
        assert(retry && edidIdx == 0xffu);
        edidIdx = 2u;
        assert(!finalizeDpModeEdidIdxAttempt(4u, 1u, 2u, 0xffu, 32u, 3u, 4u, &retry, &edidIdx));
        assert(!retry && edidIdx == 0xffu);
        uint64_t packedReq = 0ULL;
        assert(finalizeDpModeEdidIdxAttempt(4u, 1u, 2u, 1u, 32u, 1u, 4u, &retry, &edidIdx, 9u, &packedReq));
        assert(!retry && edidIdx == 1u && packedReq != 0ULL);

        int decIdx = -1;
        assert(decodeDpPendingModeReq(packedReq, 9u, true, 3u, &decIdx) && decIdx == 1);
        assert(!decodeDpPendingModeReq(packedReq, 10u, true, 3u, &decIdx) && decIdx == -1);
        assert(!decodeDpPendingModeReq(packedReq, 9u, false, 3u, &decIdx));
        assert(!decodeDpPendingModeReq(packedReq, 9u, true, 1u, &decIdx));

        {
            int ri = 0; uint8_t ln = 4u;
            const uint8_t crLostUpper2[6] = { 0x77u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u };
            assert(dpTrainFallback(true, crLostUpper2, &ri, 2, &ln) && ln == 2u && ri == 2);
            ri = 0; ln = 2u;
            const uint8_t crLostLane1[6] = { 0x07u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u };
            assert(dpTrainFallback(true, crLostLane1, &ri, 2, &ln) && ln == 1u && ri == 2);
            ri = 0; ln = 1u;
            const uint8_t crLostAll[6] = { 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u };
            assert(!dpTrainFallback(true, crLostAll, &ri, 2, &ln));
        }

        {
            volatile uint32_t pending = 0u, running = 0u;
            assert(!queueDpWorkBits(&pending, 0u));
            assert(queueDpWorkBits(&pending, 1u << 6));
            assert(tryEnterDpWork(&running) && running == 1u);
            assert(nextDpWorkMaskOrExit(&pending, &running) == (1u << 6));
            assert(queueDpWorkBits(&pending, 1u << 6));
            assert(queueDpWorkBits(&pending, 1u << 7));
            assert(!tryEnterDpWork(&running));
            assert(nextDpWorkMaskOrExit(&pending, &running) == ((1u << 6) | (1u << 7)));
            assert(nextDpWorkMaskOrExit(&pending, &running) == 0u && running == 0u);
        }

        {
            uint8_t cleanBuf[512] = {};
            const DpOutIoDisplayProps badProps = computeDpOutIoDisplayProps(nullptr, 0u, cleanBuf);
            assert(!badProps.hasValidEdid && badProps.vendorId == 0x55d8u && badProps.productId == 0xd6u);

            // Valid EDID with zero/non-PNP vendor bytes MUST normalize to `(0x55d8u, 0xd6u)` matching parent `IOMobileFramebuffer`!
            uint8_t zeroVend128[128] = {};
            std::memcpy(zeroVend128, zeroVendor, 128u);
            zeroVend128[126] = 0u;
            fixEdidChecksum(zeroVend128);
            const DpOutIoDisplayProps zvProps = computeDpOutIoDisplayProps(zeroVend128, sizeof(zeroVend128), cleanBuf);
            assert(zvProps.hasValidEdid && zvProps.vendorId == 0x55d8u && zvProps.productId == 0xd6u);

            DpOutDisplaySyncState syncSt = {};
            bool pubUuid = false;
            assert(planDpOutDisplaySync(&syncSt, false, 0u, 0u, &pubUuid) == kDpOutDispNoAttach);
            assert(pubUuid && !syncSt.attachInFlight && !syncSt.childAttached);

            uint8_t dellEdid[128] = {};
            std::memcpy(dellEdid, kDellEdid, 128u);
            dellEdid[126] = 0u;
            fixEdidChecksum(dellEdid);
            const DpOutIoDisplayProps dellProps = computeDpOutIoDisplayProps(dellEdid, sizeof(dellEdid), cleanBuf);
            assert(dellProps.hasValidEdid && dellProps.vendorId == 0x10acu && dellProps.productId == 0x2011u);
            assert(planDpOutDisplaySync(&syncSt, true, dellProps.vendorId, dellProps.productId, &pubUuid) == kDpOutDispSpawnAttach);
            assert(!pubUuid && syncSt.attachInFlight);

            const DpOutIoDisplayProps lgProps = computeDpOutIoDisplayProps(kLgUltraFine4kEdid, sizeof(kLgUltraFine4kEdid), cleanBuf);
            assert(lgProps.hasValidEdid && lgProps.vendorId == 0x1e6du && lgProps.productId == 0x5b7bu);
            assert(planDpOutDisplaySync(&syncSt, true, lgProps.vendorId, lgProps.productId, &pubUuid) == kDpOutDispNoAttach);

            bool finValid = false; uint32_t finV = 0u, finP = 0u;
            assert(finishDpOutDisplayAttach(&syncSt, true, &finValid, &finV, &finP));
            assert(finValid && finV == 0x1e6du && finP == 0x5b7bu);
            assert(planDpOutDisplaySync(&syncSt, true, dellProps.vendorId, dellProps.productId, &pubUuid) == kDpOutDispRefreshChild);
            assert(planDpOutDisplaySync(&syncSt, false, 0u, 0u, &pubUuid) == kDpOutDispRefreshChild);
            assert(!syncSt.latestHasValidEdid && syncSt.latestVendorId == 0x55d8u && syncSt.latestProductId == 0xd6u);
        }

        // Regression (`[OPEN-1]`): When USB3 SuperSpeed Host is active (`usb3HostActive == true`) on a
        // Pin C/E 4-lane Alt-Mode notification (`panMode == 1u`), `planQmpComForDp` keeps `usb3_dp_com`
        // in 2-lane combo mode (`!needComReset`, `modeCtrl == 0x03`). S1 `s1Combo`, S2 `dpEffectiveMaxLanes`,
        // `dpEffectivePublishLaneCap`, and `dpNeedsS1Rebuild` MUST all honor `s1Combo = !cplan.needComReset`
        // (2 lanes while USB3 SS is live, then rebuild to 4 lanes once `usb3HostActive` becomes `false`).
        {
            const QmpComPlan cplanUsb3Live = planQmpComForDp(0x03u, /*comboTwoLane=*/false, /*reverse=*/false, /*usb3HostActive=*/true);
            const bool s1ComboRecorded = !cplanUsb3Live.needComReset;
            assert(s1ComboRecorded && cplanUsb3Live.modeCtrl == 0x03u);
            assert(dpEffectiveWantCombo(/*panMode=*/1u, /*usb3HostActive=*/true));
            assert(!dpEffectiveWantCombo(/*panMode=*/1u, /*usb3HostActive=*/false));
            assert(dpEffectiveWantCombo(/*panMode=*/2u, /*usb3HostActive=*/false));
            assert(dpEffectiveMaxLanes(/*panMode=*/1u, s1ComboRecorded, /*dpcdMaxLanes=*/4u) == 2u);
            assert(dpEffectiveMaxLanes(/*panMode=*/1u, /*s1Combo=*/false, /*dpcdMaxLanes=*/4u) == 4u);
            assert(dpEffectivePublishLaneCap(/*panMode=*/1u, /*dpcdMaxLanes=*/4u, /*trainedLanes=*/0u, s1ComboRecorded) == 2u);
            assert(dpEffectivePublishLaneCap(/*panMode=*/1u, /*dpcdMaxLanes=*/4u, /*trainedLanes=*/4u, /*s1Combo=*/false) == 4u);
            assert(!dpNeedsS1Rebuild(/*s1Up=*/true, /*sbuRev=*/false, s1ComboRecorded,
                                     /*wantRev=*/false, dpEffectiveWantCombo(1u, /*usb3HostActive=*/true)));
            assert(dpNeedsS1Rebuild(/*s1Up=*/true, /*sbuRev=*/false, s1ComboRecorded,
                                    /*wantRev=*/false, dpEffectiveWantCombo(1u, /*usb3HostActive=*/false)));
            assert(!dpNeedsS1RebuildForPan(/*s1Up=*/true, /*sbuRev=*/false, s1ComboRecorded,
                                           /*panOrient=*/1u, /*panMode=*/1u, /*usb3HostActive=*/true));
            assert(dpNeedsS1RebuildForPan(/*s1Up=*/true, /*sbuRev=*/false, s1ComboRecorded,
                                          /*panOrient=*/1u, /*panMode=*/1u, /*usb3HostActive=*/false));
            assert(dpNeedsS1RebuildForPan(/*s1Up=*/true, /*sbuRev=*/false, s1ComboRecorded,
                                          /*panOrient=*/2u, /*panMode=*/1u, /*usb3HostActive=*/true));
        }

        // Regression (`[OPEN-2]`): `parseDisplayIdDetailedTiming` MUST reject adversarial `ha`, `va`,
        // `hbl`, or `vbl` > `0x3fff` so `htot = ha + hbl` and `vtot = va + vbl` never exceed `0xffff`
        // (16-bit `DP_TOTAL_HOR_VER` / `computeDpoIntfTiming` fields) or overflow 32-bit `vtot * htot`.
        {
            uint8_t badDid[256] = {};
            std::memcpy(badDid, kLgUltraFine4kEdid, 256u);
            badDid[126] = 1u;
            fixEdidChecksum(badDid);
            uint8_t *ext = badDid + 128u;
            std::memset(ext, 0, 128u);
            // 4-byte DisplayID section header at ext[1..4]; data blocks start at ext[5]; checksum at ext[5 + 23].
            ext[0] = 0x70u; ext[1] = 0x12u; ext[2] = 23u; ext[3] = 0x00u; ext[4] = 0x00u;
            ext[5] = 0x03u; ext[6] = 0x00u; ext[7] = 20u;
            uint8_t *dtd = ext + 8u;
            // rawClk = 14849 -> 148500 kHz, ha = 1920 (1919), hbl = 64000 (63999 -> htot = 65920 > 0xffff!),
            // va = 1080 (1079), vbl = 65000 (64999 -> vtot = 66080 > 0xffff!).
            dtd[0] = 0x01u; dtd[1] = 0x3au; dtd[2] = 0x00u; dtd[3] = 0x80u;
            dtd[4] = 0x7fu; dtd[5] = 0x07u; // ha = 1920
            dtd[6] = 0xffu; dtd[7] = 0xf9u; // hbl = 64000 (> 0x3fff!)
            dtd[8] = 0x63u; dtd[9] = 0x00u; // hfp = 100
            dtd[10] = 0x63u; dtd[11] = 0x00u; // hsw = 100
            dtd[12] = 0x37u; dtd[13] = 0x04u; // va = 1080
            dtd[14] = 0xe7u; dtd[15] = 0xfdu; // vbl = 65000 (> 0x3fff!)
            dtd[16] = 0x09u; dtd[17] = 0x00u; // vfp = 10
            dtd[18] = 0x09u; dtd[19] = 0x00u; // vsw = 10
            uint8_t innerSum = 0u;
            for (uint32_t i = 1u; i <= 4u + 23u; ++i) innerSum = static_cast<uint8_t>(innerSum + ext[i]);
            ext[5u + 23u] = static_cast<uint8_t>((256u - innerSum) & 0xffu);
            fixEdidChecksum(ext);

            DpTimingMode tmpMode = {};
            assert(!parseDisplayIdDetailedTiming(dtd, false, &tmpMode));
            EdidSummary badSum = {};
            parseEdidInto(badDid, 256u, &badSum);
            const uint32_t baseModes = badSum.modeCount;
            parseEdidExtensions(badDid, 256u, &badSum, true);
            assert(badSum.extValid && badSum.modeCount == baseModes);
        }

        // Regression (`[OPEN-3]`): Post-S1-failure reconcile symmetry when `screenOff`, `enableMode <= 0`,
        // or `!panLive` raced with an in-progress S1 probe while avoiding reconcile loops on active ports.
        {
            assert(!dpNeedsPostS1FailReconcile(/*curMode=*/4, /*screenOff=*/false, /*panLive=*/true, /*s1HasState=*/true));
            assert(!dpNeedsPostS1FailReconcile(/*curMode=*/1, /*screenOff=*/false, /*panLive=*/true, /*s1HasState=*/true));
            assert(!dpNeedsPostS1FailReconcile(/*curMode=*/4, /*screenOff=*/true,  /*panLive=*/false, /*s1HasState=*/false));
            assert(dpNeedsPostS1FailReconcile(/*curMode=*/4, /*screenOff=*/true,  /*panLive=*/true,  /*s1HasState=*/true));
            assert(dpNeedsPostS1FailReconcile(/*curMode=*/0, /*screenOff=*/false, /*panLive=*/true,  /*s1HasState=*/true));
            assert(dpNeedsPostS1FailReconcile(/*curMode=*/4, /*screenOff=*/false, /*panLive=*/false, /*s1HasState=*/true));
        }
    }
}

int main() {
    testWas4783Arbitration();
    testQmpComCoexistence();
    testPllAndSwingTables();
    testAuxAndDpcd();
    testRealCapturedDellD2421hEdid();
    testPixel0MndAndTu();
    testLinkTrainingAndFallback();
    testDpoIntfTiming();
    testMsaAndLinkBudget();
    testDpAudioHelpersAndAudioReach();
    testEdidBlockBridgeRetry();
    testLgUltraFineDisplayIdAndMultiBlockEdid();
    std::printf("dp_host_test: ALL PASS (12/12 suites)\n");
    return 0;
}
