// Gate C real shared-source host unit test for BOE XN254 OLED / DPU 13.0 / DSI0 protocol codec.
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "../board/opd2515/package/Opd2515DisplayProto.h"

#include "../board/opd2515/package/Opd2515Backlight.h"
#include "idle_display_cases.h"
using namespace opd2515_disp;

static void test_fps_modes_and_batches() {
    assert(findModeByHz(144u) && findModeByHz(144u)->timingId == kTimingId144Hz && findModeByHz(144u)->dcs2fVal == 0x00u);
    assert(findModeByHz(120u) && findModeByHz(120u)->timingId == kTimingId120Hz && findModeByHz(120u)->dcs2fVal == 0x01u);
    assert(findModeByHz(90u)  && findModeByHz(90u)->timingId  == kTimingId90Hz  && findModeByHz(90u)->dcs2fVal  == 0x02u);
    assert(findModeByHz(60u)  && findModeByHz(60u)->timingId  == kTimingId60Hz  && findModeByHz(60u)->dcs2fVal  == 0x03u);
    assert(findModeByHz(75u) == nullptr);
    assert(findModeByTimingId(1000u)->hz == 120u);
    assert(findModeByTimingId(1001u)->hz == 144u);
    assert(findModeByTimingId(1002u)->hz == 90u);
    assert(findModeByTimingId(1003u)->hz == 60u);
    assert(findModeByTimingId(999u) == nullptr);

    // 144 Hz batch exact live.dts verification
    DsiCmdBatch b144 = {};
    assert(buildFpsSwitchBatch(144u, &b144));
    assert(b144.count == 9u);
    assert(b144.cmds[0].words[0] == 0x8015002fu); // DCS 2F 00
    assert(b144.cmds[1].words[0] == 0xc0390006u); // Page 0 unlock (6 bytes)
    assert(b144.cmds[1].words[1] == 0x52aa55f0u);
    assert(b144.cmds[1].words[2] == 0x00000008u);
    assert(b144.cmds[2].words[0] == 0x8015416fu); // 6F 41
    assert(b144.cmds[3].words[0] == 0x80154bbeu); // BE 4B
    assert(b144.cmds[4].words[2] == 0x00000808u); // Page 8 unlock (08 08)
    assert(b144.cmds[5].words[0] == 0x8015106fu); // 6F 10
    assert(b144.cmds[6].words[0] == 0xc0390011u); // B7 17 bytes
    assert(b144.cmds[6].nWords == 6u);
    assert((b144.cmds[6].words[4] >> 8) == 0x08ca08u); // bytes 13..15 = 08 ca 08
    assert((b144.cmds[6].words[5] & 0xffu) == 0xcau);  // byte 16 = ca
    assert(b144.cmds[7].words[0] == 0x8015206fu); // 6F 20
    assert(b144.cmds[8].words[0] == 0xc039000fu); // B7 15 bytes
    assert(b144.cmds[8].words[1] == 0x093809b7u); // b7 09 38 09

    // 120 / 90 / 60 Hz specific values
    DsiCmdBatch b120 = {}, b90 = {}, b60 = {};
    assert(buildFpsSwitchBatch(120u, &b120));
    assert(b120.cmds[0].words[0] == 0x8015012fu);
    assert(b120.cmds[3].words[0] == 0x80154bbeu);
    assert(b120.cmds[8].words[1] == 0x06fe06b7u); // b7 06 fe 06

    assert(buildFpsSwitchBatch(90u, &b90));
    assert(b90.cmds[0].words[0] == 0x8015022fu);
    assert(b90.cmds[3].words[0] == 0x801540beu); // BE 40

    assert(buildFpsSwitchBatch(60u, &b60));
    assert(b60.cmds[0].words[0] == 0x8015032fu);
    assert(b60.cmds[3].words[0] == 0x80155fbeu); // BE 5F

    DsiCmdBatch bad = {};
    assert(!buildFpsSwitchBatch(48u, &bad));
}

static void testScreenOffPacing() {
    assert(screenOffDelayUs(false, 100, 101) == 0);
    assert(screenOffDelayUs(true, 0, 101) == 0);
    assert(screenOffDelayUs(true, 101, 100) == 0);
    assert(screenOffDelayUs(true, 100, 50100) == 450000);
    assert(screenOffDelayUs(true, 100, 500099) == 1);
    assert(screenOffDelayUs(true, 100, 500100) == 0);
    assert(screenOffDelayUs(true, 100, UINT64_MAX) == 0);
    assert(screenOffTimerUs(0) == 0);
    assert(screenOffTimerUs(123) == 123);
    assert(screenOffTimerUs(500000) == 100000);
}

static void test_ulps_helpers() {
    // Active-low bits [12:8] in DSI_LANE_STATUS (+0x0a8)
    assert(dsiLanesInUlps(0x00001f00u) == 0x00u); // all 5 active (none in ULPS)
    assert(dsiLanesInUlps(0x00000000u) == 0x1fu); // all 5 in ULPS
    assert(dsiLanesInUlps(0x00001000u) == 0x0fu); // 4 data lanes in ULPS, clk active
    assert(dsiLanesInUlps(0x00000f00u) == 0x10u); // clk lane in ULPS only

    // DSI PHY v7.2 (+0x148 active-LOW ULPS status, +0x14c active-HIGH idle status)
    assert(dsiPhyLanesInUlps(0x1fu) == 0x00u);
    assert(dsiPhyLanesInUlps(0x00u) == 0x1fu);
    assert(dsiPhyLanesInUlps(0x10u) == 0x0fu);
    assert(dsiPhyLanesIdle(0x1fu, kDsiLanesAll5));
    assert(!dsiPhyLanesIdle(0x1eu, kDsiLanesAll5));

    // Preserve bit 24 on exit/clear/idle per msm_drm.ko dsi_ctrl_hw_cmn_ulps_exit
    const uint32_t cur = 0x0100001fu;
    assert(dsiUlpsReqWord(0x01000000u, kDsiLanesAll5) == 0x0100001fu);
    assert(dsiUlpsExitWord(cur, kDsiLanesAll5) == 0x01001f00u);
    assert(dsiUlpsClearWord(cur, kDsiLanesAll5) == 0x011f0000u);
    assert(dsiUlpsIdleWord(cur) == 0x01000000u);
}

static void test_dci_p3_edid_chromaticity() {
    // Verify sRGB round-trip matches standard EDID bytes
    uint8_t srgb[10] = {};
    encodeEdidChromaticityQ16(41943u, 21627u, 19661u, 39322u, 9830u, 3932u, 20493u, 21561u, srgb);
    // Red (0.64, 0.33) -> 655/1024 (0x28f -> hi=0xa3, lo=3), 338/1024 (0x152 -> hi=0x54, lo=2)
    assert(srgb[2] == 0xa3u);
    assert(srgb[3] == 0x54u);

    // Verify BOE XN254 DCI-P3 D65 (R: 0.680,0.320 G: 0.265,0.690 B: 0.150,0.060 W: 0.3127,0.3290)
    uint8_t p3[10] = {};
    encodeEdidChromaticityQ16(kP3RedX_Q16, kP3RedY_Q16, kP3GreenX_Q16, kP3GreenY_Q16,
                              kP3BlueX_Q16, kP3BlueY_Q16, kD65WhiteX_Q16, kD65WhiteY_Q16, p3);
    // Reconstruct 10-bit values and verify within 0.002 of DCI-P3 spec
    uint32_t rx = (uint32_t(p3[2]) << 2) | ((p3[0] >> 6) & 3u);
    uint32_t ry = (uint32_t(p3[3]) << 2) | ((p3[0] >> 4) & 3u);
    uint32_t gx = (uint32_t(p3[4]) << 2) | ((p3[0] >> 2) & 3u);
    uint32_t gy = (uint32_t(p3[5]) << 2) | (p3[0] & 3u);
    uint32_t bx = (uint32_t(p3[6]) << 2) | ((p3[1] >> 6) & 3u);
    uint32_t by = (uint32_t(p3[7]) << 2) | ((p3[1] >> 4) & 3u);
    uint32_t wx = (uint32_t(p3[8]) << 2) | ((p3[1] >> 2) & 3u);
    uint32_t wy = (uint32_t(p3[9]) << 2) | (p3[1] & 3u);
    assert(rx == 696u && ry == 328u);   // 0.6797, 0.3203
    assert(gx == 271u && gy == 707u);   // 0.2646, 0.6904
    assert(bx == 154u && by == 61u);    // 0.1504, 0.0596
    assert(wx == 320u && wy == 337u);   // 0.3125, 0.3291
}

static void testNativeBrightness() {
    using namespace opd2515_bl;
    assert(pctFromFixedNits(-1) == 5 && pctFromFixedNits(0) == 5);
    assert(pctFromFixedNits(300 << 16) == 50 && pctFromFixedNits(INT32_MAX) == 100);
    assert(pctFromSlider(0) == 5 && pctFromSlider(65536) == 100);
    assert(pctFromSlider(UINT32_MAX) == 100 && dbv(100) == kDsiBlNormalMax);
    for (int p = 5; p <= 100; ++p) {
        assert(pctFromSlider(slider(p)) == static_cast<unsigned>(p));
        assert(pctFromFixedNits((6 * p) << 16) == static_cast<unsigned>(p));
        assert(dbv(p) > 0 && dbv(p) <= kDsiBlNormalMax);
        if (p > 5) assert(dbv(p) > dbv(p-1));
    }
}

// While HDR content is shown macOS asks for up to `headroom` times the nits and draws white darker by as much: white has to keep its light.
// The light grows with the 2.2 power of the level, as measured on the panel (oledLeakMilliLux in Opd2515AuxProto.h).
// This is about the value only. That the service publishes it, and that macOS takes it, shows on the tablet alone.
static double whiteDuringHdr(double headroom, int pct) {
    using namespace opd2515_bl;
    const int32_t nits = (6 * pct) << 16, raised = static_cast<int32_t>(nits * headroom);
    const double level = dbv(static_cast<int>(pctFromFixedNits(nits))), high = dbv(static_cast<int>(pctFromFixedNits(raised)));
    return pow(high / level, 2.2) / headroom;
}
static void testHdrKeepsWhite() {
    for (int p = 5; p <= 100; ++p) assert(fabs(whiteDuringHdr(opd2515_bl::kHeadroom / 65536.0, p) - 1.0) < 0.01);
    assert(whiteDuringHdr(2.0, 30) > 2.0);   // what macOS assumes without the value
}

static void testFpsSwitchBacklightGuard() {
    using namespace opd2515_bl;
    // Guard window duration must be 800 ms.
    static_assert(kFpsSwitchGuardNs == 800000000ULL, "expected 800 ms fps-switch backlight guard");

    // Time-window boundaries: unarmed (0), before deadline, exact deadline, past deadline.
    assert(!inFpsSwitchGuard(0ULL, 0ULL));
    assert(!inFpsSwitchGuard(1000ULL, 0ULL));
    assert(inFpsSwitchGuard(999ULL, 1000ULL));
    assert(!inFpsSwitchGuard(1000ULL, 1000ULL));
    assert(!inFpsSwitchGuard(1001ULL, 1000ULL));
    assert(inFpsSwitchGuard(UINT64_MAX - 1ULL, UINT64_MAX));
    assert(!inFpsSwitchGuard(UINT64_MAX, UINT64_MAX));

    // Real macOS corebrightnessd transient SDR reset (~200 nits -> 33%) right after setDigitalOutMode().
    const uint32_t resetPct = pctFromFixedNits(200 << 16);
    assert(resetPct == 33u);
    assert(shouldIgnoreFpsReconfig(true, resetPct, 72));
    assert(shouldIgnoreFpsReconfig(true, resetPct, 55));
    // Same-percentage re-assertion inside guard does not need suppression.
    assert(!shouldIgnoreFpsReconfig(true, resetPct, 33));
    assert(!shouldIgnoreFpsReconfig(true, 72u, 72));
    // Once the guard window expires, normal brightness requests must pass through.
    assert(!shouldIgnoreFpsReconfig(false, resetPct, 72));
    assert(!shouldIgnoreFpsReconfig(false, 100u, 55));
    // Out-of-range currentPct is clamped consistently with clampPct().
    assert(!shouldIgnoreFpsReconfig(true, kMinPct, 0));
    assert(shouldIgnoreFpsReconfig(true, 50u, 0));
    assert(!shouldIgnoreFpsReconfig(true, 100u, 150));
    assert(shouldIgnoreFpsReconfig(true, 50u, 150));
}

static void test_dpu_vblank_irq_state_machine() {
    // Independent hardware truth assertions from alor-sde-common.dtsi & DPU 13.0 INTF_1 map:
    static_assert(kMdssGicSpi == 83u && kMdssGicIntId == 115u, "MDSS GIC SPI 83 -> INTID 115");
    static_assert(kMdssHwIntrStatusOff == 0x00010u && kMdssIntrMdpBit == 0x1u, "MDSS HW_INTR_STATUS");
    static_assert(kIntf1TearIntrEnOff == 0x18f800u && kIntf1TearIntrStatOff == 0x18f804u &&
                  kIntf1TearIntrClrOff == 0x18f808u, "SM8845P INTF_1 TEAR IRQ offsets");
    static_assert(kIntf1TearIrqRdPtr == (1u << 2), "INTF_TEAR RD_PTR = BIT(2)");

    struct MockHw {
        uint32_t hwIntrStatus = 0u;
        uint32_t tearEn = 0x09u; // pre-existing unrelated bits (BIT(0) | BIT(3)) must be preserved
        uint32_t tearStat = 0u;
        uint32_t tearClrWrites = 0u;
        uint32_t lastTearClr = 0u;
        bool gicMasked = true;
        uint32_t maskCalls = 0u;
        uint32_t barriers = 0u;
        uint64_t clock = 1000000ULL;
        uint32_t cbCount = 0u;
        // L-09 lock discipline instrumentation
        bool irqsDisabled = false;
        uint32_t threadLockDepth = 0u;
        uint32_t isrLockDepth = 0u;
        uint32_t threadLockCalls = 0u;
        uint32_t isrLockCalls = 0u;
        uint32_t cbSawLockDepth = 99u;
        uint32_t cbSawInFlight = 0u;
        // L-20 teardown drain instrumentation
        DpuVblankState *drainState = nullptr;
        uint32_t drainClearAtPause = 0u;
        uint32_t pauseCalls = 0u;
        bool pauseVerifiedPhase1 = false;
    } hw;

    DpuVblankIo io = {
        &hw,
        [](void *c, uint32_t off) -> uint32_t {
            auto *m = static_cast<MockHw *>(c);
            if (off == kMdssHwIntrStatusOff) return m->hwIntrStatus;
            if (off == kIntf1TearIntrEnOff) return m->tearEn;
            if (off == kIntf1TearIntrStatOff) return m->tearStat;
            return 0u;
        },
        [](void *c, uint32_t off, uint32_t val) {
            auto *m = static_cast<MockHw *>(c);
            if (off == kIntf1TearIntrEnOff) {
                // L-09: every RMW write to TEAR_INTR_EN must hold either thread IRQ-disabled lock or ISR lock.
                assert((m->threadLockDepth == 1u && m->irqsDisabled) || m->isrLockDepth == 1u);
                m->tearEn = val;
            } else if (off == kIntf1TearIntrClrOff) {
                assert((m->threadLockDepth == 1u && m->irqsDisabled) || m->isrLockDepth == 1u);
                m->tearClrWrites++;
                m->lastTearClr = val;
                m->tearStat &= ~val;
            }
        },
        [](void *c, bool masked) {
            auto *m = static_cast<MockHw *>(c);
            assert((m->threadLockDepth == 1u && m->irqsDisabled) || m->isrLockDepth == 1u);
            m->gicMasked = masked;
            m->maskCalls++;
        },
        [](void *c) -> uint64_t {
            return static_cast<MockHw *>(c)->clock;
        },
        [](void *c) {
            static_cast<MockHw *>(c)->barriers++;
        },
        [](void *c) -> uintptr_t {
            auto *m = static_cast<MockHw *>(c);
            assert(m->threadLockDepth == 0u && m->isrLockDepth == 0u);
            const uintptr_t prev = m->irqsDisabled ? 0u : 1u;
            m->irqsDisabled = true;
            m->threadLockDepth++;
            m->threadLockCalls++;
            return prev;
        },
        [](void *c, uintptr_t flags) {
            auto *m = static_cast<MockHw *>(c);
            assert(m->threadLockDepth == 1u && m->irqsDisabled);
            m->threadLockDepth--;
            m->irqsDisabled = (flags == 0u);
        },
        [](void *c) {
            auto *m = static_cast<MockHw *>(c);
            assert(m->isrLockDepth == 0u && m->threadLockDepth == 0u);
            m->isrLockDepth++;
            m->isrLockCalls++;
        },
        [](void *c) {
            auto *m = static_cast<MockHw *>(c);
            assert(m->isrLockDepth == 1u);
            m->isrLockDepth--;
        },
        [](void *c) {
            auto *m = static_cast<MockHw *>(c);
            m->pauseCalls++;
            // Phase 2 drain must run outside the spinlock with IRQs enabled and HW already masked.
            assert(m->threadLockDepth == 0u && m->isrLockDepth == 0u && !m->irqsDisabled);
            assert(m->tearEn == 0x09u && m->gicMasked);
            if (m->drainState) {
                assert(m->drainState->cb == nullptr || m->drainState->suspended == 1u);
                m->pauseVerifiedPhase1 = true;
                if (m->drainClearAtPause > 0u && m->pauseCalls >= m->drainClearAtPause) {
                    __atomic_store_n(&m->drainState->inFlightIsr, 0u, __ATOMIC_RELEASE);
                }
            }
        },
    };

    DpuVblankState st = {};
    struct CbCtx { MockHw *hw; DpuVblankState *st; } cbCtx = { &hw, &st };
    auto onVblank = [](void *ctx) {
        auto *c = static_cast<CbCtx *>(ctx);
        c->hw->cbCount++;
        // Callback must run outside the spinlock while still tracked by inFlightIsr (L-20).
        c->hw->cbSawLockDepth = c->hw->threadLockDepth + c->hw->isrLockDepth;
        c->hw->cbSawInFlight = __atomic_load_n(&c->st->inFlightIsr, __ATOMIC_ACQUIRE);
    };

    vblankInit(&st, io);

    // 1. Before attach: register must fail, arm must not touch hardware registers.
    assert(vblankRegister(&st, onVblank, &cbCtx) == -1);
    vblankArm(&st, true);
    assert(hw.tearEn == 0x09u && hw.gicMasked && hw.maskCalls == 0u);

    // 2. Attach & register: arm(true) sets only BIT(2) via locked RMW and unmasks GIC.
    st.attached = 1u;
    assert(vblankRegister(&st, onVblank, &cbCtx) == 0);
    vblankArm(&st, true);
    assert(hw.tearEn == (0x09u | kIntf1TearIrqRdPtr));
    assert(!hw.gicMasked && hw.lastTearClr == kIntf1TearIrqRdPtr && hw.barriers >= 2u);
    assert(hw.threadLockCalls >= 2u && hw.threadLockDepth == 0u && !hw.irqsDisabled);

    // 3. Valid INTF_1 TEAR RD_PTR interrupt: clears only BIT(2), timestamps, invokes callback outside lock.
    hw.hwIntrStatus = kMdssIntrMdpBit | (1u << 4);
    hw.tearStat = kIntf1TearIrqRdPtr | kIntf1TearIrqWrPtr;
    hw.clock = 2500000ULL;
    vblankHandleIrq(&st);
    assert(hw.cbCount == 1u && hw.cbSawLockDepth == 0u && hw.cbSawInFlight == 1u);
    assert(st.inFlightIsr == 0u && hw.isrLockCalls == 1u && hw.isrLockDepth == 0u);
    assert(st.irqCount == 1ULL && vblankLastAbs(&st) == 2500000ULL);
    assert(hw.lastTearClr == kIntf1TearIrqRdPtr);
    assert(hw.tearStat == kIntf1TearIrqWrPtr); // unrelated WR_PTR bit untouched
    assert(st.spuriousStreak == 0u && st.nonMdpStreak == 0u && st.emptyIrqs == 0u);

    // 4. Benign empty IRQ (hwIntrStatus == 0 after race with disarm/CLR): counted in emptyIrqs only.
    const uint32_t clrBeforeEmpty = hw.tearClrWrites;
    hw.hwIntrStatus = 0u;
    hw.tearStat = 0u;
    for (uint32_t i = 0; i < 10u; ++i) vblankHandleIrq(&st);
    assert(hw.cbCount == 1u && hw.tearClrWrites == clrBeforeEmpty);
    assert(st.emptyIrqs == 10u && st.nonMdpIrqs == 0u && st.spuriousTotal == 0u && st.faulted == 0u);
    assert(!hw.gicMasked);

    // 5. Non-MDP shared MDSS IRQ (e.g. DP hwirq 12 / DSI0 hwirq 4): decoupled from MDP spurious counter.
    // Firing more than kVblankMaxSpurious (4096) must NOT pollute spuriousTotal or trip faulted=1.
    const uint32_t clrBeforeNonMdp = hw.tearClrWrites;
    hw.hwIntrStatus = (1u << 12) | (1u << 4);
    hw.tearStat = kIntf1TearIrqRdPtr;
    for (uint32_t i = 0; i < kVblankMaxSpurious + 50u; ++i) vblankHandleIrq(&st);
    assert(hw.cbCount == 1u && hw.tearClrWrites == clrBeforeNonMdp);
    assert(st.nonMdpIrqs == kVblankMaxSpurious + 50u);
    assert(st.nonMdpSeenMask == ((1u << 12) | (1u << 4)) && st.nonMdpLastMask == ((1u << 12) | (1u << 4)));
    assert(st.spuriousTotal == 0u && st.spuriousStreak == 0u && st.faulted == 0u && !hw.gicMasked);

    // 6. Next valid RD_PTR resets both spuriousStreak and nonMdpStreak.
    hw.hwIntrStatus = kMdssIntrMdpBit;
    hw.tearStat = kIntf1TearIrqRdPtr;
    hw.clock = 3333333ULL;
    vblankHandleIrq(&st);
    assert(hw.cbCount == 2u && st.spuriousStreak == 0u && st.nonMdpStreak == 0u && st.spuriousTotal == 0u);
    assert(vblankLastAbs(&st) == 3333333ULL);

    // 7. Suspend / Resume (DSI ULPS / panel sleep): two-phase drain + deferred arm + clean restore.
    hw.drainState = &st;
    hw.pauseCalls = 0u;
    hw.pauseVerifiedPhase1 = false;
    hw.drainClearAtPause = 2u;
    st.inFlightIsr = 1u;
    assert(vblankSuspendAndDrain(&st));
    assert(hw.pauseVerifiedPhase1 && hw.pauseCalls == 2u && st.inFlightIsr == 0u);
    assert(hw.tearEn == 0x09u && hw.gicMasked && st.suspended == 1u);
    vblankArm(&st, true); // armed intent recorded, HW stays masked while suspended
    assert(hw.tearEn == 0x09u && hw.gicMasked);
    vblankResume(&st);
    assert(hw.tearEn == (0x09u | kIntf1TearIrqRdPtr) && !hw.gicMasked);

    // 8. Soft hot-toggle off/on (dpu vblank off / on) for A/B testing without reboot.
    vblankSetSoftEnable(&st, false);
    assert(hw.tearEn == 0x09u && hw.gicMasked);
    vblankSetSoftEnable(&st, true);
    assert(hw.tearEn == (0x09u | kIntf1TearIrqRdPtr) && !hw.gicMasked);

    // 9. L-20 two-phase teardown barrier: masks HW + clears callback before draining inFlightIsr == 0.
    hw.pauseCalls = 0u;
    hw.pauseVerifiedPhase1 = false;
    hw.drainClearAtPause = 3u;
    st.inFlightIsr = 1u;
    assert(vblankUnregisterAndDrain(&st));
    assert(hw.pauseVerifiedPhase1 && hw.pauseCalls == 3u && st.inFlightIsr == 0u);
    assert(st.cb == nullptr && st.cbCtx == nullptr && st.armed == 0u);
    assert(hw.tearEn == 0x09u && hw.gicMasked && st.drainLoops == 5u);

    // Bounded timeout check if inFlightIsr never clears within maxSpins.
    hw.pauseCalls = 0u;
    hw.drainClearAtPause = 0u;
    st.inFlightIsr = 1u;
    assert(!vblankUnregisterAndDrain(&st, 4u));
    assert(hw.pauseCalls == 4u);
    st.inFlightIsr = 0u;
    hw.drainState = nullptr;

    // 10. Late RD_PTR and empty IRQ received while disarmed: clears pending, stays masked, no callback.
    assert(vblankRegister(&st, onVblank, &cbCtx) == 0);
    vblankArm(&st, false);
    assert(hw.tearEn == 0x09u && hw.gicMasked);
    hw.hwIntrStatus = kMdssIntrMdpBit;
    hw.tearStat = kIntf1TearIrqRdPtr;
    vblankHandleIrq(&st);
    assert(hw.cbCount == 2u && st.disarmedIrqs == 1u && hw.tearEn == 0x09u && hw.gicMasked);
    hw.hwIntrStatus = 0u;
    vblankHandleIrq(&st);
    assert(st.emptyIrqs == 11u && hw.tearEn == 0x09u && hw.gicMasked);

    // 11. Independent non-MDP level-high storm guard trips at > kVblankMaxNonMdpStorm.
    vblankArm(&st, true);
    assert(!hw.gicMasked);
    hw.hwIntrStatus = 1u << 4;
    for (uint32_t i = 0; i <= kVblankMaxNonMdpStorm; ++i) {
        vblankHandleIrq(&st);
    }
    assert(st.nonMdpStorm == 1u && st.faulted == 1u && st.spuriousTotal == 0u);
    assert(hw.tearEn == 0x09u && hw.gicMasked);
    vblankArm(&st, true);
    vblankResume(&st);
    assert(hw.tearEn == 0x09u && hw.gicMasked); // latched fault stays off

    // 12. Genuine MDP spurious storm guard trips at > kVblankMaxSpurious on fresh state.
    DpuVblankState st2 = {};
    vblankInit(&st2, io);
    st2.attached = 1u;
    vblankArm(&st2, true);
    assert(!hw.gicMasked);
    hw.hwIntrStatus = kMdssIntrMdpBit;
    hw.tearStat = kIntf1TearIrqWrPtr; // MDP set, but no RD_PTR
    for (uint32_t i = 0; i <= kVblankMaxSpurious; ++i) {
        vblankHandleIrq(&st2);
    }
    assert(st2.faulted == 1u && st2.nonMdpStorm == 0u && st2.spuriousTotal == kVblankMaxSpurious + 1u);
    assert(hw.tearEn == 0x09u && hw.gicMasked);
    vblankArm(&st2, true);
    vblankResume(&st2);
    assert(hw.tearEn == 0x09u && hw.gicMasked);
    assert(hw.threadLockDepth == 0u && hw.isrLockDepth == 0u && !hw.irqsDisabled);

    // 13. Wedge recovery predicate (retireSwap failure must clear transferred iff retirement is enabled).
    assert(!shouldReleaseWedgedSwap(false, false));
    assert(!shouldReleaseWedgedSwap(true, true));
    assert(shouldReleaseWedgedSwap(true, false));
}

static void test_hidpi_scaling_and_product_id() {
    // 1. Apple internal display vendor/product IDs and SkyLight ASCII 'A<decimal>' codec
    static_assert(kPanelVendorIdApple == 0x0610u && kPanelVendorIdApple == 1552u,
                  "Apple internal vendor ID must be 0x0610 (1552)");
    static_assert(kPanelProductIdOpd2515 == 0x2515u && kPanelProductIdOpd2515 == 9493u,
                  "OPD2515 product ID must be 0x2515 (9493)");
    static_assert(kPanelProductIdEncoded == 0x3339343941ULL,
                  "0x2515 must encode as little-endian ASCII 'A9493'");

    // Round-trip valid range including boundary values 0 and 9999999
    assert(encodeAppleInternalProductId(0x2515u) == 0x3339343941ULL);
    assert(decodeAppleInternalProductId(0x3339343941ULL) == 0x2515u);
    assert(encodeAppleInternalProductId(0u) == 0x3041ULL);
    assert(decodeAppleInternalProductId(0x3041ULL) == 0u);
    assert(encodeAppleInternalProductId(9999999u) == 0x3939393939393941ULL);
    assert(decodeAppleInternalProductId(0x3939393939393941ULL) == 9999999u);
    const uint32_t sampleIds[] = { 1u, 9u, 10u, 42u, 1000u, 9493u, 65535u, 1234567u };
    for (uint32_t id : sampleIds) {
        const uint64_t enc = encodeAppleInternalProductId(id);
        assert(enc != 0ULL);
        assert(decodeAppleInternalProductId(enc) == id);
    }

    // Out-of-range inputs return 0 on encode and decode to 'unkn'
    assert(encodeAppleInternalProductId(10000000u) == 0ULL);
    assert(encodeAppleInternalProductId(UINT32_MAX) == 0ULL);
    assert(decodeAppleInternalProductId(0ULL) == kPanelProductIdUnknown);

    // 32-bit truncation regression: passing bits=32 drops byte 4 ('3'), yielding "A949" != 0x2515
    const uint64_t truncated32 = static_cast<uint32_t>(kPanelProductIdEncoded);
    assert(truncated32 == 0x39343941ULL);
    assert(decodeAppleInternalProductId(truncated32) == 949u);
    assert(decodeAppleInternalProductId(truncated32) != kPanelProductIdOpd2515);

    // Invalid encodings fall back to 'unkn' (0x756e6b6e)
    assert(decodeAppleInternalProductId(0x2515ULL) == kPanelProductIdUnknown);     // raw int, missing 'A'
    assert(decodeAppleInternalProductId(0x41ULL) == kPanelProductIdUnknown);       // 'A' with 0 digits
    assert(decodeAppleInternalProductId(0x3142ULL) == kPanelProductIdUnknown);     // wrong prefix 'B'
    assert(decodeAppleInternalProductId(0x3161ULL) == kPanelProductIdUnknown);     // lowercase prefix 'a'
    assert(decodeAppleInternalProductId(0x2f41ULL) == kPanelProductIdUnknown);     // '/' (< '0')
    assert(decodeAppleInternalProductId(0x3a41ULL) == kPanelProductIdUnknown);     // ':' (> '9')
    assert(decodeAppleInternalProductId(0x583941ULL) == kPanelProductIdUnknown);   // "A9X"
    assert(decodeAppleInternalProductId(0x203941ULL) == kPanelProductIdUnknown);   // "A9 "
    assert(decodeAppleInternalProductId(0x33003941ULL) == kPanelProductIdUnknown); // embedded NUL "A9\03"

    // 2. IOMFBScalingLimits constants and QuartzCore scale range acceptance/rejection
    static_assert(kPanelRgbMinScaleFraction == 1u, "Built-in MinScaleFraction must be 1");
    static_assert(kPanelRgbMaxScale == 2u, "Built-in MaxScale must be 2");
    static_assert(kDpoutScaleLimit == 1u, "dpout scaling limits must remain {1, 1}");

    const double builtinMinScale = 1.0 / static_cast<double>(kPanelRgbMinScaleFraction);
    const double builtinMaxScale = static_cast<double>(kPanelRgbMaxScale);
    const double dpoutMinScale   = 1.0 / static_cast<double>(kDpoutScaleLimit);
    const double dpoutMaxScale   = static_cast<double>(kDpoutScaleLimit);

    const double scale20xW   = static_cast<double>(kPanelWidthPx)  / static_cast<double>(kDefaultHiDpiLogicalW * 2u);
    const double scale20xH   = static_cast<double>(kPanelHeightPx) / static_cast<double>(kDefaultHiDpiLogicalH * 2u);
    const double scale25xW   = static_cast<double>(kPanelWidthPx)  / static_cast<double>(kScaled25xBackingW);
    const double scale25xH   = static_cast<double>(kPanelHeightPx) / static_cast<double>(kScaled25xBackingH);
    const double scale2625xW = static_cast<double>(kPanelWidthPx)  / static_cast<double>(kScaled2625xBackingW);
    const double scale2625xH = static_cast<double>(kPanelHeightPx) / static_cast<double>(kScaled2625xBackingH);
    const double scaleOverW  = static_cast<double>(kPanelWidthPx)  / 3360.0; // oversized 3360x5040 backing

    assert(scale20xW == 1.0 && scale20xH == 1.0);
    assert(scale25xW == 1.25 && scale25xH == 1.25);
    assert(scale2625xW == 1.3125 && scale2625xH == 1.3125);
    assert(scale25xW >= builtinMinScale && scale25xW <= builtinMaxScale);
    assert(scale2625xW >= builtinMinScale && scale2625xW <= builtinMaxScale);
    assert(scaleOverW == 0.5 && scaleOverW < builtinMinScale);
    assert(!(scale25xW >= dpoutMinScale && scale25xW <= dpoutMaxScale));
    assert(!(scale2625xW >= dpoutMinScale && scale2625xW <= dpoutMaxScale));

    // 3. Big-endian resolution byte codecs matching DisplayProductID-2515 plist entries
    uint8_t defBytes[12] = {};
    encodeDefaultResolutionBe(kDefaultHiDpiLogicalW, kDefaultHiDpiLogicalH, 0u, defBytes);
    const uint8_t expectDef[12] = {
        0x00u, 0x00u, 0x03u, 0x48u, // 840
        0x00u, 0x00u, 0x04u, 0xecu, // 1260
        0x00u, 0x00u, 0x00u, 0x00u, // flags=0
    };
    assert(memcmp(defBytes, expectDef, sizeof(expectDef)) == 0);

    uint8_t defWithFlags[12] = {};
    encodeDefaultResolutionBe(kDefaultHiDpiLogicalW, kDefaultHiDpiLogicalH, 0x01020304u, defWithFlags);
    assert(defWithFlags[8] == 0x01u && defWithFlags[9] == 0x02u &&
           defWithFlags[10] == 0x03u && defWithFlags[11] == 0x04u);

    uint8_t s25Bytes[8] = {};
    encodeScaleResolutionBe(kScaled25xBackingW, kScaled25xBackingH, s25Bytes);
    const uint8_t expectS25[8] = {
        0x00u, 0x00u, 0x05u, 0x40u, // 1344
        0x00u, 0x00u, 0x07u, 0xe0u, // 2016
    };
    assert(memcmp(s25Bytes, expectS25, sizeof(expectS25)) == 0);

    uint8_t s2625Bytes[8] = {};
    encodeScaleResolutionBe(kScaled2625xBackingW, kScaled2625xBackingH, s2625Bytes);
    const uint8_t expectS2625[8] = {
        0x00u, 0x00u, 0x05u, 0x00u, // 1280
        0x00u, 0x00u, 0x07u, 0x80u, // 1920
    };
    assert(memcmp(s2625Bytes, expectS2625, sizeof(expectS2625)) == 0);

    // Null output buffer guard
    encodeScaleResolutionBe(kScaled25xBackingW, kScaled25xBackingH, nullptr);
    encodeDefaultResolutionBe(kDefaultHiDpiLogicalW, kDefaultHiDpiLogicalH, 0u, nullptr);
}

static void test_content_protection_contract() {
    using namespace opd2515_disp;

    // Ground truth from 26C5035r kernelcache.decompressed:
    //   - IOMobileFramebuffer::protection_bits() (0xfffffe000ac337e8, vtable slot 367, diversity 0x3ede)
    //     defaults to `mov w0, #7; ret` (0x7ULL), falsely advertising HDCP / FairPlay scanout protection.
    //   - SM8845P / OPD2515 has no Apple SEP / DCP protected scanout or AdrenoMetal protected queue, and
    //     IOSurfaceClient::init skips userspace VA mapping (`IOSurfaceGetBaseAddress == NULL`) whenever
    //     protectionOptions != 0, causing WindowServer display freeze + Transition::PopulateCapture SIGABRT.
    static_assert(kLegacyIomfbDefaultProtectionBits == 0x7ULL,
                  "Apple IOMobileFramebuffer::protection_bits() default must be 0x7");
    static_assert(kOpd2515ProtectionBits == 0x0ULL,
                  "OPD2515 displays must report zero hardware content-protection bits");
    static_assert(displayProtectionBits(true, false) == 0x0ULL,
                  "Primary BOE XN254 DSI0 panel must report 0 protection bits");
    static_assert(displayProtectionBits(false, true) == 0x0ULL,
                  "External USB-C DP-out display must report 0 protection bits");
    static_assert(displayProtectionBits(false, false) == 0x0ULL,
                  "Secondary/fallback display must report 0 protection bits");
    static_assert(displayProtectionBits(true, true) == 0x0ULL,
                  "Combined primary+dpout flags must still report 0 protection bits");

    // Null-pointer safety for IOMobileFramebufferLegacy::get_protection_options(uint64_t *out) (slot 301)
    assert(!fillDisplayProtectionOptions(true, false, nullptr));
    assert(!fillDisplayProtectionOptions(false, true, nullptr));

    // Full 64-bit output write (`str x8, [x19]` in s_get_protection_options / get_protection_options_gated):
    // must clear all 64 bits including high 32 bits and legacy 0x7 bits.
    uint64_t outOpts = 0xffffffffffffffffULL;
    assert(fillDisplayProtectionOptions(true, false, &outOpts));
    assert(outOpts == 0x0ULL);

    outOpts = kLegacyIomfbDefaultProtectionBits;
    assert(fillDisplayProtectionOptions(false, true, &outOpts));
    assert(outOpts == 0x0ULL);
}

static void test_subrect_letterbox_swaps() {
    using namespace opd2515_disp;

    // 1. Full-panel native mode (1680x2520) stays fullRect -> zero-copy direct DPU path.
    const uint32_t fullSr[4] = {0u, 0u, 1680u, 2520u};
    const uint32_t fullDr[4] = {0u, 0u, 1680u, 2520u};
    assert(isFullPanelRect(fullSr, fullDr, 1680u, 2520u));
    uint32_t needW = 0u, needH = 0u;
    assert(validateSubrectSwap(1680u, 2520u, fullSr, fullDr, &needW, &needH));
    assert(needW == 1680u && needH == 2520u);

    // 2. Exact Issue #338 desktop freeze rect: sr=(0,0,1680,1260), dr=(0,0,1680,1260) on 1680x2520.
    const uint32_t srDesk[4] = {0u, 0u, 1680u, 1260u};
    const uint32_t drDesk[4] = {0u, 0u, 1680u, 1260u};
    assert(!isFullPanelRect(srDesk, drDesk, 1680u, 2520u));
    assert(validateSubrectSwap(1680u, 2520u, srDesk, drDesk, &needW, &needH));
    assert(needW == 1680u && needH == 1260u);

    // 3. Exact Issue #338 reboot Apple-logo letterbox rect: sr=(0,0,1680,1576), dr=(0,472,1680,1576) on 1680x2520.
    const uint32_t srBoot[4] = {0u, 0u, 1680u, 1576u};
    const uint32_t drBoot[4] = {0u, 472u, 1680u, 1576u};
    assert(!isFullPanelRect(srBoot, drBoot, 1680u, 2520u));
    assert(validateSubrectSwap(1680u, 2520u, srBoot, drBoot, &needW, &needH));
    assert(needW == 1680u && needH == 1576u);

    // 4. Reject invalid / null / scaled / out-of-bounds / overflowing subrects.
    assert(!isFullPanelRect(nullptr, fullDr, 1680u, 2520u));
    assert(!isFullPanelRect(fullSr, nullptr, 1680u, 2520u));
    assert(!validateSubrectSwap(1680u, 2520u, nullptr, fullDr, &needW, &needH));
    assert(!validateSubrectSwap(1680u, 2520u, fullSr, nullptr, &needW, &needH));
    const uint32_t zeroW[4] = {0u, 0u, 0u, 100u};
    assert(!validateSubrectSwap(1680u, 2520u, zeroW, zeroW, &needW, &needH));
    const uint32_t scaledDr[4] = {0u, 0u, 1680u, 2520u};
    assert(!validateSubrectSwap(1680u, 2520u, srBoot, scaledDr, &needW, &needH));
    const uint32_t oobDr[4] = {0u, 1000u, 1680u, 1576u}; // 1000 + 1576 > 2520
    assert(!validateSubrectSwap(1680u, 2520u, srBoot, oobDr, &needW, &needH));
    const uint32_t ovfSr[4] = {0xfffffff0u, 0u, 32u, 16u};
    const uint32_t ovfDr[4] = {0u, 0u, 32u, 16u};
    assert(!validateSubrectSwap(1680u, 2520u, ovfSr, ovfDr, &needW, &needH));
    const uint32_t ovfSrY[4] = {0u, 0xfffffff0u, 16u, 32u};
    const uint32_t ovfDrY[4] = {0u, 0u, 16u, 32u};
    assert(!validateSubrectSwap(1680u, 2520u, ovfSrY, ovfDrY, &needW, &needH));
    const uint32_t ovfDrX[4] = {0xfffffff0u, 0u, 32u, 16u};
    assert(!validateSubrectSwap(1680u, 2520u, ovfDr, ovfDrX, &needW, &needH));
    assert(!validateSubrectSwap(0u, 2520u, fullSr, fullDr, &needW, &needH));

    // 5. Pixel-exact copySubrectWithBlackBars verification with padded strides, source offset,
    //    top/bottom letterbox AND left/right pillarbox bars (ASan verifies zero OOB reads/writes).
    constexpr uint32_t kDstW = 12u, kDstH = 10u;
    constexpr uint32_t kDstStridePx = 16u; // 64 B/row (> 48 B visible)
    constexpr uint32_t kSrcH = 8u;
    constexpr uint32_t kSrcStridePx = 12u; // 48 B/row (> 40 B visible)
    uint32_t srcBuf[kSrcH * kSrcStridePx];
    uint32_t dstBuf[kDstH * kDstStridePx];
    for (uint32_t y = 0u; y < kSrcH; ++y) {
        for (uint32_t x = 0u; x < kSrcStridePx; ++x) {
            srcBuf[y * kSrcStridePx + x] = 0xAA000000u | (y << 8) | x;
        }
    }
    const uint32_t kPadSentinel = 0xDEADBEEFu;
    for (uint32_t i = 0u; i < kDstH * kDstStridePx; ++i) dstBuf[i] = kPadSentinel;

    const uint32_t srBox[4] = {2u, 1u, 6u, 4u}; // source subrect: x=[2..8), y=[1..5)
    const uint32_t drBox[4] = {3u, 2u, 6u, 4u}; // dest subrect: x=[3..9), y=[2..6) inside 12x10
    assert(copySubrectWithBlackBars(
        dstBuf, sizeof(dstBuf), kDstStridePx * 4u, kDstW, kDstH,
        srcBuf, sizeof(srcBuf), kSrcStridePx * 4u, srBox, drBox));

    for (uint32_t y = 0u; y < kDstH; ++y) {
        for (uint32_t x = 0u; x < kDstStridePx; ++x) {
            const uint32_t got = dstBuf[y * kDstStridePx + x];
            if (x >= kDstW) {
                assert(got == kPadSentinel); // row padding untouched
            } else if (x >= drBox[0] && x < drBox[0] + drBox[2] &&
                       y >= drBox[1] && y < drBox[1] + drBox[3]) {
                const uint32_t sy = srBox[1] + (y - drBox[1]);
                const uint32_t sx = srBox[0] + (x - drBox[0]);
                assert(got == (0xAA000000u | (sy << 8) | sx));
            } else {
                assert(got == 0xff000000U); // top/bottom/left/right black bars
            }
        }
    }

    // 6. Verify copySubrectWithBlackBars fails cleanly on null, unaligned, or truncated buffers.
    assert(!copySubrectWithBlackBars(nullptr, sizeof(dstBuf), kDstStridePx * 4u, kDstW, kDstH,
                                     srcBuf, sizeof(srcBuf), kSrcStridePx * 4u, srBox, drBox));
    assert(!copySubrectWithBlackBars(dstBuf, sizeof(dstBuf), kDstStridePx * 4u, kDstW, kDstH,
                                     nullptr, sizeof(srcBuf), kSrcStridePx * 4u, srBox, drBox));
    assert(!copySubrectWithBlackBars(reinterpret_cast<uint8_t *>(dstBuf) + 1, sizeof(dstBuf) - 1,
                                     kDstStridePx * 4u, kDstW, kDstH,
                                     srcBuf, sizeof(srcBuf), kSrcStridePx * 4u, srBox, drBox));
    assert(!copySubrectWithBlackBars(dstBuf, sizeof(dstBuf), kDstStridePx * 4u + 2u, kDstW, kDstH,
                                     srcBuf, sizeof(srcBuf), kSrcStridePx * 4u, srBox, drBox));
    assert(!copySubrectWithBlackBars(dstBuf, (kDstH - 1u) * kDstStridePx * 4u, kDstStridePx * 4u, kDstW, kDstH,
                                     srcBuf, sizeof(srcBuf), kSrcStridePx * 4u, srBox, drBox));
    assert(!copySubrectWithBlackBars(dstBuf, sizeof(dstBuf), kDstStridePx * 4u, kDstW, kDstH,
                                     srcBuf, (4u * kSrcStridePx) * 4u, kSrcStridePx * 4u, srBox, drBox));

    // 7. Tight last-row exact byte count: (dstH - 1) * dstStride + dstW * 4 passes, -4 fails.
    const uint64_t tightDstBytes = uint64_t(kDstH - 1u) * (kDstStridePx * 4u) + uint64_t(kDstW) * 4u;
    const uint64_t tightSrcBytes = uint64_t(5u - 1u) * (kSrcStridePx * 4u) + uint64_t(8u) * 4u;
    assert(copySubrectWithBlackBars(dstBuf, tightDstBytes, kDstStridePx * 4u, kDstW, kDstH,
                                    srcBuf, tightSrcBytes, kSrcStridePx * 4u, srBox, drBox));
    assert(!copySubrectWithBlackBars(dstBuf, tightDstBytes - 4u, kDstStridePx * 4u, kDstW, kDstH,
                                     srcBuf, tightSrcBytes, kSrcStridePx * 4u, srBox, drBox));
    assert(!copySubrectWithBlackBars(dstBuf, tightDstBytes, kDstStridePx * 4u, kDstW, kDstH,
                                     srcBuf, tightSrcBytes - 4u, kSrcStridePx * 4u, srBox, drBox));

    // 8. Surface pixel bounds validation for both 32-bit BGRA (4 Bpp) and 64-bit RGhA (8 Bpp).
    //    Issue #338 fallback: RGhA surfaces with 4*w <= stride < 8*w MUST be rejected at validation time.
    assert(validateSurfacePixelBounds(1680u, 1260u, 4u, 1680u * 4u, 1680ULL * 4ULL * 1260ULL, 1680ULL * 4ULL * 1260ULL));
    assert(validateSurfacePixelBounds(1680u, 1576u, 8u, 1680u * 8u, 1680ULL * 8ULL * 1576ULL, 1680ULL * 8ULL * 1576ULL));
    assert(!validateSurfacePixelBounds(1680u, 1576u, 8u, 1680u * 4u, 1680ULL * 8ULL * 1576ULL, 1680ULL * 8ULL * 1576ULL));
    assert(!validateSurfacePixelBounds(1680u, 1576u, 8u, 1680u * 8u + 4u, 32ULL << 20, 32ULL << 20)); // unaligned to 8B
    assert(!validateSurfacePixelBounds(1680u, 1576u, 4u, 1680u * 4u + 2u, 32ULL << 20, 32ULL << 20)); // unaligned to 4B
    assert(!validateSurfacePixelBounds(1680u, 1576u, 8u, 1680u * 8u, 1680ULL * 8ULL * 1576ULL - 8ULL, 32ULL << 20));
    assert(!validateSurfacePixelBounds(1680u, 1576u, 8u, 1680u * 8u, 1680ULL * 8ULL * 1576ULL, 1680ULL * 8ULL * 1576ULL - 8ULL));
    assert(!validateSurfacePixelBounds(0u, 100u, 4u, 400u, 40000u, 40000u));
    assert(!validateSurfacePixelBounds(16385u, 100u, 4u, 16385u * 4u, 1ULL << 30, 1ULL << 30));
    assert(!validateSurfacePixelBounds(100u, 100u, 6u, 600u, 60000u, 60000u));

    // 9. Pixel-exact 64-bit half-float ('RGhA') subrect conversion with black bars.
    //    Build a 32768-entry LUT matching NativeLegacyDisplay halfTable() contract:
    //      - 0x0000 (+0.0)   -> 0
    //      - 0x3800 (+0.5)   -> 188 (sRGB encoded ~0.735)
    //      - 0x3c00 (+1.0)   -> 255
    //      - 0x4000 (+2.0)   -> 255
    //      - 0x7c00 (+Inf)   -> 255
    //      - 0x7e00 (NaN)    -> 0
    //      - negative (bit15)-> 0 (clamped before LUT lookup)
    uint8_t halfLut[32768];
    memset(halfLut, 0, sizeof(halfLut));
    halfLut[0x0000u] = 0u;
    halfLut[0x3400u] = 64u;
    halfLut[0x3800u] = 188u;
    halfLut[0x3c00u] = 255u;
    halfLut[0x4000u] = 255u;
    halfLut[0x7c00u] = 255u;
    halfLut[0x7e00u] = 0u;

    alignas(8) uint64_t halfSrcBuf[kSrcH * kSrcStridePx];
    for (uint32_t i = 0u; i < kSrcH * kSrcStridePx; ++i) halfSrcBuf[i] = 0ULL;
    auto packHalfPx = [](uint16_t r, uint16_t g, uint16_t b, uint16_t a) -> uint64_t {
        return uint64_t(r) | (uint64_t(g) << 16) | (uint64_t(b) << 32) | (uint64_t(a) << 48);
    };
    // Populate distinct test cases across active subrect srBox=(2,1,6,4)
    for (uint32_t y = 0u; y < kSrcH; ++y) {
        for (uint32_t x = 0u; x < kSrcStridePx; ++x) {
            if ((x + y) % 4u == 0u) {
                halfSrcBuf[y * kSrcStridePx + x] = packHalfPx(0x3c00u, 0x3800u, 0x3400u, 0x3c00u); // (255,188,64)
            } else if ((x + y) % 4u == 1u) {
                halfSrcBuf[y * kSrcStridePx + x] = packHalfPx(0xbc00u, 0x7c00u, 0x7e00u, 0x0000u); // (-1->0, +Inf->255, NaN->0)
            } else if ((x + y) % 4u == 2u) {
                halfSrcBuf[y * kSrcStridePx + x] = packHalfPx(0x4000u, 0x8000u, 0x3c00u, 0x3c00u); // (2.0->255, -0->0, 1.0->255)
            } else {
                halfSrcBuf[y * kSrcStridePx + x] = packHalfPx(0x0000u, 0x3400u, 0x3800u, 0x3c00u); // (0, 64, 188)
            }
        }
    }
    for (uint32_t i = 0u; i < kDstH * kDstStridePx; ++i) dstBuf[i] = kPadSentinel;

    assert(convertHalfSubrectWithBlackBars(
        dstBuf, sizeof(dstBuf), kDstStridePx * 4u, kDstW, kDstH,
        halfSrcBuf, sizeof(halfSrcBuf), kSrcStridePx * 8u, srBox, drBox, halfLut));

    for (uint32_t y = 0u; y < kDstH; ++y) {
        for (uint32_t x = 0u; x < kDstStridePx; ++x) {
            const uint32_t got = dstBuf[y * kDstStridePx + x];
            if (x >= kDstW) {
                assert(got == kPadSentinel);
            } else if (x >= drBox[0] && x < drBox[0] + drBox[2] &&
                       y >= drBox[1] && y < drBox[1] + drBox[3]) {
                const uint32_t sy = srBox[1] + (y - drBox[1]);
                const uint32_t sx = srBox[0] + (x - drBox[0]);
                uint32_t want = 0xff000000u;
                if ((sx + sy) % 4u == 0u)      want = 0xff000000u | (255u << 16) | (188u << 8) | 64u;
                else if ((sx + sy) % 4u == 1u) want = 0xff000000u | (0u << 16)   | (255u << 8) | 0u;
                else if ((sx + sy) % 4u == 2u) want = 0xff000000u | (255u << 16) | (0u << 8)   | 255u;
                else                           want = 0xff000000u | (0u << 16)   | (64u << 8)  | 188u;
                assert(got == want);
            } else {
                assert(got == 0xff000000U);
            }
        }
    }

    // 10. convertHalfSubrectWithBlackBars negative/boundary guards (null, alignment, tight last-row bounds).
    const uint64_t tightHalfSrcBytes = uint64_t(5u - 1u) * (kSrcStridePx * 8u) + uint64_t(8u) * 8u;
    assert(convertHalfSubrectWithBlackBars(
        dstBuf, tightDstBytes, kDstStridePx * 4u, kDstW, kDstH,
        halfSrcBuf, tightHalfSrcBytes, kSrcStridePx * 8u, srBox, drBox, halfLut));
    assert(!convertHalfSubrectWithBlackBars(
        dstBuf, tightDstBytes - 4u, kDstStridePx * 4u, kDstW, kDstH,
        halfSrcBuf, tightHalfSrcBytes, kSrcStridePx * 8u, srBox, drBox, halfLut));
    assert(!convertHalfSubrectWithBlackBars(
        dstBuf, tightDstBytes, kDstStridePx * 4u, kDstW, kDstH,
        halfSrcBuf, tightHalfSrcBytes - 8u, kSrcStridePx * 8u, srBox, drBox, halfLut));
    assert(!convertHalfSubrectWithBlackBars(
        dstBuf, sizeof(dstBuf), kDstStridePx * 4u, kDstW, kDstH,
        halfSrcBuf, sizeof(halfSrcBuf), kSrcStridePx * 8u, srBox, drBox, nullptr));
    assert(!convertHalfSubrectWithBlackBars(
        dstBuf, sizeof(dstBuf), kDstStridePx * 4u, kDstW, kDstH,
        reinterpret_cast<const uint8_t *>(halfSrcBuf) + 4, sizeof(halfSrcBuf) - 4,
        kSrcStridePx * 8u, srBox, drBox, halfLut)); // 4-byte aligned src (must be 8-byte aligned)
    assert(!convertHalfSubrectWithBlackBars(
        dstBuf, sizeof(dstBuf), kDstStridePx * 4u, kDstW, kDstH,
        halfSrcBuf, sizeof(halfSrcBuf), kSrcStridePx * 8u + 4u, srBox, drBox, halfLut)); // stride not 8B-aligned
}

int main() {
    testNativeBrightness();
    testHdrKeepsWhite();
    testFpsSwitchBacklightGuard();
    test_fps_modes_and_batches();
    test_ulps_helpers();
    testScreenOffPacing();
    test_dci_p3_edid_chromaticity();
    test_dpu_vblank_irq_state_machine();
    test_hidpi_scaling_and_product_id();
    test_content_protection_contract();
    test_subrect_letterbox_swaps();
    if (idle_display_tests::run() != 0) return 1;
    printf("display_host_test: ALL PASS (fps batches, DSI0 ULPS, DCI-P3 EDID, DPU13 VBlank IRQ, HiDPI 2.5x/2.625x, content protection 0x0, subrect letterbox)\n");
    return 0;
}
