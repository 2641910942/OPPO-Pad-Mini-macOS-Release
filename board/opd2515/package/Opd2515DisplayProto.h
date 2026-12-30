// SPDX-License-Identifier: BSD-2-Clause-Patent
// Zero-kernel-dependency BOE XN254 OLED / DPU 13.0 / DSI0 v2.10 protocol & display capability codec.
// Shared by:
//   - board/opd2515/package/Opd2515DpuProbe.cpp
//   - work/UniXNU/drivers/GopFramebuffer/NativeLegacyDisplay.cpp (patched via build-opd2515-drivers.py)
//   - tests/display_host_test.cpp (Gate C Mac host ASan+UBSan real-source tests)
//
// Ground truth sources:
//   - capture/live.dts:36824-37019 (BOE XN254 dsi_panel_boe_xn254_144/120/90/60hz timing & v2 DCS sequences)
//   - capture/groundtruth/ko/display/msm_drm.ko (dsi_ctrl_hw_cmn_ulps_request/exit/get_lanes_in_ulps)
//   - capture/groundtruth/display_color/qdcm_calib_data_boe_xn254_25928.xml (native DCI-P3 D65 primaries)

#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>

namespace opd2515_disp {

// Pace queued lock-screen frames only. Do not synthesize completions, bypass
// GPU fences or delay the initial blank frame. Timestamps are monotonic us.
constexpr uint32_t kScreenOffFrameGapUs = 500000;
// Re-check wake at least every 100 ms while the queue is held. With no
// pending surface there is no timer and no periodic wakeup.
constexpr uint32_t screenOffTimerUs(uint32_t delayUs) {
    return delayUs > 100000 ? 100000 : delayUs;
}
constexpr uint32_t screenOffDelayUs(bool off, uint64_t retiredUs, uint64_t nowUs) {
    return !off || !retiredUs || nowUs < retiredUs || nowUs - retiredUs >= kScreenOffFrameGapUs
        ? 0u : kScreenOffFrameGapUs - static_cast<uint32_t>(nowUs - retiredUs);
}

// ============================================================================
// 1. Panel Geometry, Physical Size & DCI-P3 D65 Native Chromaticity
// ============================================================================
constexpr uint32_t kPanelWidthPx       = 1680u;
constexpr uint32_t kPanelHeightPx      = 2520u;
constexpr uint32_t kPanelWidthMm       = 124u;  // capture/live.dts panel-width-mm / 8.8" 2:3 OLED
constexpr uint32_t kPanelHeightMm      = 186u;  // 124 x 186 mm (~343.6 PPI)
constexpr uint32_t kPanelWidthCm       = 12u;
constexpr uint32_t kPanelHeightCm      = 19u;

// CIE 1931 DCI-P3 D65 primaries in CoreDisplay Q16 (round(coord * 65536))
// Red (0.680, 0.320), Green (0.265, 0.690), Blue (0.150, 0.060), White D65 (0.3127, 0.3290)
constexpr uint32_t kP3RedX_Q16         = 44564u; // 0.6800
constexpr uint32_t kP3RedY_Q16         = 20972u; // 0.3200
constexpr uint32_t kP3GreenX_Q16       = 17367u; // 0.2650
constexpr uint32_t kP3GreenY_Q16       = 45220u; // 0.6900
constexpr uint32_t kP3BlueX_Q16        =  9830u; // 0.1500
constexpr uint32_t kP3BlueY_Q16        =  3932u; // 0.0600
constexpr uint32_t kD65WhiteX_Q16      = 20493u; // 0.3127
constexpr uint32_t kD65WhiteY_Q16      = 21561u; // 0.3290

// Encode Q16 CIE 1931 chromaticity into 10-byte EDID 1.4 chromaticity block (bytes 25..34)
inline void encodeEdidChromaticityQ16(uint32_t rx, uint32_t ry,
                                      uint32_t gx, uint32_t gy,
                                      uint32_t bx, uint32_t by,
                                      uint32_t wx, uint32_t wy,
                                      uint8_t out[10]) {
    auto to10 = [](uint32_t q16) -> uint32_t {
        uint32_t v = (q16 + 32u) >> 6; // round(q16 / 64) == round(coord * 1024)
        return (v > 1023u) ? 1023u : v;
    };
    const uint32_t r10x = to10(rx), r10y = to10(ry);
    const uint32_t g10x = to10(gx), g10y = to10(gy);
    const uint32_t b10x = to10(bx), b10y = to10(by);
    const uint32_t w10x = to10(wx), w10y = to10(wy);

    out[0] = static_cast<uint8_t>(((r10x & 3u) << 6) | ((r10y & 3u) << 4) |
                                  ((g10x & 3u) << 2) | (g10y & 3u));
    out[1] = static_cast<uint8_t>(((b10x & 3u) << 6) | ((b10y & 3u) << 4) |
                                  ((w10x & 3u) << 2) | (w10y & 3u));
    out[2] = static_cast<uint8_t>(r10x >> 2);
    out[3] = static_cast<uint8_t>(r10y >> 2);
    out[4] = static_cast<uint8_t>(g10x >> 2);
    out[5] = static_cast<uint8_t>(g10y >> 2);
    out[6] = static_cast<uint8_t>(b10x >> 2);
    out[7] = static_cast<uint8_t>(b10y >> 2);
    out[8] = static_cast<uint8_t>(w10x >> 2);
    out[9] = static_cast<uint8_t>(w10y >> 2);
}

// ============================================================================
// 2. BOE XN254 Discrete Refresh Rate Modes (60 / 90 / 120 / 144 Hz)
// ============================================================================
constexpr uint32_t kNumFpsModes        = 4u;
constexpr uint32_t kTimingId120Hz      = 1000u; // Boot default (matches vsync=120)
constexpr uint32_t kTimingId144Hz      = 1001u;
constexpr uint32_t kTimingId90Hz       = 1002u;
constexpr uint32_t kTimingId60Hz       = 1003u;

struct FpsModeSpec {
    uint32_t timingId;
    uint32_t score;
    uint32_t hz;
    uint8_t  dcs2fVal; // DCS 0x2F: 00=144Hz, 01=120Hz, 02=90Hz, 03=60Hz
    uint8_t  dcsBeVal; // Page 0 reg 0xBE (offset 0x41): 4b=144/120, 40=90, 5f=60
    uint8_t  use144Page8; // 1 for 144Hz Page 8 0xB7 lut, 0 for 120/90/60Hz
};

// Ordered with 120 Hz highest score (default boot mode matching UEFI/vsync=120)
static constexpr FpsModeSpec kFpsModes[kNumFpsModes] = {
    { kTimingId120Hz, 4000u, 120u, 0x01u, 0x4bu, 0u },
    { kTimingId144Hz, 3000u, 144u, 0x00u, 0x4bu, 1u },
    { kTimingId90Hz,  2000u,  90u, 0x02u, 0x40u, 0u },
    { kTimingId60Hz,  1000u,  60u, 0x03u, 0x5fu, 0u },
};

inline const FpsModeSpec *findModeByHz(uint32_t hz) {
    for (uint32_t i = 0; i < kNumFpsModes; ++i) {
        if (kFpsModes[i].hz == hz) return &kFpsModes[i];
    }
    return nullptr;
}

inline const FpsModeSpec *findModeByTimingId(uint32_t timingId) {
    for (uint32_t i = 0; i < kNumFpsModes; ++i) {
        if (kFpsModes[i].timingId == timingId) return &kFpsModes[i];
    }
    return nullptr;
}

// ============================================================================
// 3. DSI 6G v2.10 DMA Packet Builder (BOE XN254 v2 Refresh-Switch Sequence)
// ============================================================================
constexpr uint32_t kDsiMaxPktWords     = 8u;
constexpr uint32_t kFpsSwitchMaxCmds   = 9u;

struct DsiDmaPkt {
    uint32_t words[kDsiMaxPktWords];
    uint32_t nWords;
    uint32_t byteLen;
};

struct DsiCmdBatch {
    DsiDmaPkt cmds[kFpsSwitchMaxCmds];
    uint32_t  count;
};

// Encode a single DSI 6G CMD_DMA packet (DT 0x05/0x15 short or 0x39 long, flags=LAST)
inline bool encodeDsiDmaPacket(uint8_t dt, const uint8_t *payload, uint8_t len, DsiDmaPkt *out) {
    if (!out || !payload || len == 0u) return false;
    memset(out, 0, sizeof(*out));
    if (dt == 0x05u) {
        if (len != 1u) return false;
        out->words[0] = (0x80u << 24) | (0x05u << 16) | static_cast<uint32_t>(payload[0]);
        out->nWords   = 1u;
        out->byteLen  = 4u;
        return true;
    }
    if (dt == 0x15u) {
        if (len != 2u) return false;
        out->words[0] = (0x80u << 24) | (0x15u << 16) |
                        (static_cast<uint32_t>(payload[1]) << 8) |
                        static_cast<uint32_t>(payload[0]);
        out->nWords   = 1u;
        out->byteLen  = 4u;
        return true;
    }
    if (dt == 0x39u) {
        const uint32_t payloadWords = (static_cast<uint32_t>(len) + 3u) / 4u;
        if (1u + payloadWords > kDsiMaxPktWords) return false;
        // Header word: [wc_lo, wc_hi, dt=0x39, flags=0xc0 (LAST | LONG)]
        out->words[0] = (0xc0u << 24) | (0x39u << 16) | static_cast<uint32_t>(len);
        for (uint8_t i = 0; i < len; ++i) {
            out->words[1u + (i / 4u)] |= static_cast<uint32_t>(payload[i]) << ((i % 4u) * 8u);
        }
        out->nWords  = 1u + payloadWords;
        out->byteLen = out->nWords * 4u;
        return true;
    }
    return false;
}

// Build complete 8-command BOE XN254 v2 DCS sequence from capture/live.dts:36824-37019
inline bool buildFpsSwitchBatch(uint32_t hz, DsiCmdBatch *batch) {
    if (!batch) return false;
    const FpsModeSpec *spec = findModeByHz(hz);
    if (!spec) return false;
    memset(batch, 0, sizeof(*batch));

    auto push = [&](uint8_t dt, const uint8_t *p, uint8_t n) -> bool {
        if (batch->count >= kFpsSwitchMaxCmds) return false;
        if (!encodeDsiDmaPacket(dt, p, n, &batch->cmds[batch->count])) return false;
        batch->count++;
        return true;
    };

    const uint8_t cmd0[2] = { 0x2fu, spec->dcs2fVal };
    const uint8_t cmd1[6] = { 0xf0u, 0x55u, 0xaau, 0x52u, 0x08u, 0x00u };
    const uint8_t cmd2[2] = { 0x6fu, 0x41u };
    const uint8_t cmd3[2] = { 0xbeu, spec->dcsBeVal };
    const uint8_t cmd4[6] = { 0xf0u, 0x55u, 0xaau, 0x52u, 0x08u, 0x08u };
    const uint8_t cmd5[2] = { 0x6fu, 0x10u };

    static constexpr uint8_t kB7_10_144[17] = {
        0xb7u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x08u, 0xcau, 0x08u, 0xcau
    };
    static constexpr uint8_t kB7_10_Std[17] = {
        0xb7u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x05u, 0xdcu, 0x05u, 0xdcu
    };
    const uint8_t cmd7_off[2] = { 0x6fu, 0x20u };
    static constexpr uint8_t kB7_20_144[15] = {
        0xb7u, 0x09u, 0x38u, 0x09u, 0x38u, 0x09u, 0x90u, 0x09u, 0x90u,
        0x09u, 0xe0u, 0x09u, 0xe0u, 0x09u, 0xe0u
    };
    static constexpr uint8_t kB7_20_Std[15] = {
        0xb7u, 0x06u, 0xfeu, 0x06u, 0xfeu, 0x07u, 0x58u, 0x07u, 0x58u,
        0x07u, 0xa8u, 0x07u, 0xa8u, 0x08u, 0x00u
    };

    const uint8_t *b7_10 = spec->use144Page8 ? kB7_10_144 : kB7_10_Std;
    const uint8_t *b7_20 = spec->use144Page8 ? kB7_20_144 : kB7_20_Std;
    return push(0x15u, cmd0, sizeof(cmd0)) &&
           push(0x39u, cmd1, sizeof(cmd1)) &&
           push(0x15u, cmd2, sizeof(cmd2)) &&
           push(0x15u, cmd3, sizeof(cmd3)) &&
           push(0x39u, cmd4, sizeof(cmd4)) &&
           push(0x15u, cmd5, sizeof(cmd5)) &&
           push(0x39u, b7_10, 17u) &&
           push(0x15u, cmd7_off, sizeof(cmd7_off)) &&
           push(0x39u, b7_20, 15u);
}

// ============================================================================
// 4. DSI PHY v7.2 (3nm) & DSI0 ULPS (verified from msm_drm.ko dsi_phy_hw_v7_2_*)
// ============================================================================
constexpr uint32_t kDsiLaneStatusOff   = 0x0a8u;
constexpr uint32_t kDsiLaneCtrlOff     = 0x0acu;
constexpr uint32_t kDsiClkCtrlOff      = 0x118u;
constexpr uint32_t kDsiClkStatusOff    = 0x120u;
constexpr uint64_t kDsiPhy0Phys        = 0x09ac1000ULL;
constexpr uint64_t kDsiPhy0Size        = 0x00001000ULL;

// SM8845P / OPD2515 DSI PHY v7.2 (qcom,dsi-phy-v7.2) ULPS registers @ 0x09ac1000:
constexpr uint32_t kDsiPhyUlpsReqOff   = 0x0a4u; // write lanes (0x1f) to request ULPS
constexpr uint32_t kDsiPhyUlpsExitOff  = 0x0a8u; // write lanes (0x1f) + 1.1 ms T_WAKEUP to exit
constexpr uint32_t kDsiPhyUlpsClrOff   = 0x0acu; // pulse lanes (0x1f) -> 0 to clear ULPS
constexpr uint32_t kDsiPhyUlpsStatOff  = 0x148u; // active-LOW: (val & lanes) == 0 => in ULPS
constexpr uint32_t kDsiPhyIdleStatOff  = 0x14cu; // active-HIGH: (val & lanes) == lanes => idle
constexpr uint32_t kDsiPhyClkLnCfgOff  = 0x414u; // lane 4 (clk) * 0x80 + 0x214 (zero in ULPS, restore on exit)

constexpr uint32_t kDsiLaneData0       = 1u << 0;
constexpr uint32_t kDsiLaneData1       = 1u << 1;
constexpr uint32_t kDsiLaneData2       = 1u << 2;
constexpr uint32_t kDsiLaneData3       = 1u << 3;
constexpr uint32_t kDsiLaneClk         = 1u << 4;
constexpr uint32_t kDsiLanesData4      = 0x0fu;
constexpr uint32_t kDsiLanesAll5       = 0x1fu;
constexpr uint32_t kDsiLaneCtrlKeepBit = 0x01000000u;

// DSI0 controller status (active-LOW bits [12:8])
inline uint32_t dsiLanesInUlps(uint32_t laneStatus) {
    return ((~laneStatus) >> 8) & kDsiLanesAll5;
}

// DSI PHY v7.2 status @ +0x148 (active-LOW bits [4:0], verified dsi_phy_hw_v7_2_is_lanes_in_ulps)
inline uint32_t dsiPhyLanesInUlps(uint32_t phyStat148) {
    return (~phyStat148) & kDsiLanesAll5;
}

// DSI PHY v7.2 idle @ +0x14c (active-HIGH bits [4:0], verified dsi_phy_hw_v7_2_wait_for_lane_idle)
inline bool dsiPhyLanesIdle(uint32_t phyStat14c, uint32_t lanes) {
    return (phyStat14c & lanes) == lanes;
}

inline uint32_t dsiUlpsReqWord(uint32_t curLaneCtrl, uint32_t lanes) {
    return curLaneCtrl | (lanes & kDsiLanesAll5);
}

inline uint32_t dsiUlpsExitWord(uint32_t curLaneCtrl, uint32_t lanes) {
    return (curLaneCtrl & kDsiLaneCtrlKeepBit) | ((lanes & kDsiLanesAll5) << 8);
}

inline uint32_t dsiUlpsClearWord(uint32_t curLaneCtrl, uint32_t lanes) {
    return (curLaneCtrl & kDsiLaneCtrlKeepBit) | ((lanes & kDsiLanesAll5) << 16);
}

inline uint32_t dsiUlpsIdleWord(uint32_t curLaneCtrl) {
    return (curLaneCtrl & kDsiLaneCtrlKeepBit);
}

// ============================================================================
// 5. DPU 13.0 SSPP / INTF1 / Backlight Constants
// ============================================================================
constexpr uint32_t kVigSsppBase[2]     = { 0x2c000u, 0x35000u };
constexpr uint32_t kSsppSrcFormatOff   = 0x30u;
constexpr uint32_t kSsppUnpackPatOff   = 0x34u;
constexpr uint32_t kIntf1TearSyncCfg   = 0x18f288u;
constexpr uint32_t kIntf1TearAutoref   = 0x18f2b4u;

constexpr uint32_t kDsiBlNormalMax     = 0x0dbbu; // 3515 (100% SDR)
constexpr uint32_t kDsiBlHbmMax        = 0x0ffeu; // 4094 (HBM peak)

// ============================================================================
// 6. DPU 13.0 (SM8845P / alor) INTF_1 CMD-Mode Hardware VBlank IRQ Protocol
// ============================================================================
// Hardware constants verified against alor-sde-common.dtsi & Boot #44 live MMIO:
//   - mdss_mdp@9800000: GIC_SPI 83 (INTID 115), level-high; HW_INTR_STATUS (+0x10) bit 0 = MDP
//   - INTF_1 (DSI0): +0x18f000; qcom,sde-intf-tear-irq-off[1] = +0x18f800 (EN=+0, STAT=+4, CLR=+8)
//   - INTF_TEAR_IRQ bits: BIT(0)=AUTOREFRESH_DONE, BIT(1)=WR_PTR, BIT(2)=RD_PTR, BIT(3)=TE_DETECTED
constexpr uint32_t kMdssGicSpi            = 83u;
constexpr uint32_t kMdssGicIntId          = 32u + kMdssGicSpi; // 115
constexpr uint32_t kMdssHwIntrStatusOff   = 0x00010u;
constexpr uint32_t kMdssIntrMdpBit        = 1u << 0;

constexpr uint32_t kIntf1TearIntrBase     = 0x18f800u;
constexpr uint32_t kIntf1TearIntrEnOff    = kIntf1TearIntrBase + 0x00u;
constexpr uint32_t kIntf1TearIntrStatOff  = kIntf1TearIntrBase + 0x04u;
constexpr uint32_t kIntf1TearIntrClrOff   = kIntf1TearIntrBase + 0x08u;

constexpr uint32_t kIntf1TearIrqAutoref   = 1u << 0;
constexpr uint32_t kIntf1TearIrqWrPtr     = 1u << 1;
constexpr uint32_t kIntf1TearIrqRdPtr     = 1u << 2;
constexpr uint32_t kIntf1TearIrqTe        = 1u << 3;

constexpr uint32_t kVblankMaxSpurious     = 4096u;
constexpr uint32_t kVblankMaxNonMdpStorm  = 16384u;
constexpr uint32_t kVblankDrainMaxSpins   = 200000u; // ~200 ms @ 1 us pause
constexpr uint64_t kVblankWatchdogNs      = 25000000ULL; // 25 ms software fallback while HW VBlank drives vsync

struct DpuVblankIo {
    void *cookie;
    uint32_t (*rdMdss)(void *cookie, uint32_t offset);
    void (*wrMdss)(void *cookie, uint32_t offset, uint32_t value);
    void (*maskGic)(void *cookie, bool masked);
    uint64_t (*nowAbs)(void *cookie);
    void (*barrier)(void *cookie);
    // L-09 IRQ-safe spinlock hooks: thread callers must disable local IRQs before taking the
    // spinlock (ml_set_interrupts_enabled(FALSE) + IOSimpleLockLock/lck_spin_lock, never _nopreempt);
    // hard-IRQ callers use lockIsr/unlockIsr on the same lock.
    uintptr_t (*lockIrqSave)(void *cookie);
    void (*unlockIrqRestore)(void *cookie, uintptr_t flags);
    void (*lockIsr)(void *cookie);
    void (*unlockIsr)(void *cookie);
    // Optional 1 us busy-wait pause for L-20 two-phase teardown drain barrier.
    void (*pause)(void *cookie);
};

typedef void (*DpuVblankCallback)(void *ctx);

struct DpuVblankState {
    DpuVblankIo io;
    uint32_t attached;
    uint32_t armed;
    uint32_t suspended;
    uint32_t softDisabled;
    uint32_t faulted;
    uint32_t inFlightIsr;
    uint32_t emptyIrqs;
    uint32_t spuriousTotal;
    uint32_t spuriousStreak;
    uint32_t nonMdpIrqs;
    uint32_t nonMdpStreak;
    uint32_t nonMdpLastMask;
    uint32_t nonMdpSeenMask;
    uint32_t nonMdpStorm;
    uint32_t disarmedIrqs;
    uint32_t drainLoops;
    uint64_t irqCount;
    uint64_t lastVblankAbs;
    DpuVblankCallback cb;
    void *cbCtx;
};

struct ScopedVblankIrqLock {
    DpuVblankState *st;
    uintptr_t flags;
    explicit ScopedVblankIrqLock(DpuVblankState *s) : st(s), flags(0u) {
        if (st && st->io.lockIrqSave) flags = st->io.lockIrqSave(st->io.cookie);
    }
    ~ScopedVblankIrqLock() {
        if (st && st->io.unlockIrqRestore) st->io.unlockIrqRestore(st->io.cookie, flags);
    }
    ScopedVblankIrqLock(const ScopedVblankIrqLock &) = delete;
    ScopedVblankIrqLock &operator=(const ScopedVblankIrqLock &) = delete;
};

struct ScopedVblankIsrLock {
    DpuVblankState *st;
    explicit ScopedVblankIsrLock(DpuVblankState *s) : st(s) {
        if (st && st->io.lockIsr) st->io.lockIsr(st->io.cookie);
    }
    ~ScopedVblankIsrLock() {
        if (st && st->io.unlockIsr) st->io.unlockIsr(st->io.cookie);
    }
    ScopedVblankIsrLock(const ScopedVblankIsrLock &) = delete;
    ScopedVblankIsrLock &operator=(const ScopedVblankIsrLock &) = delete;
};

struct ScopedVblankIsrFlight {
    DpuVblankState *st;
    explicit ScopedVblankIsrFlight(DpuVblankState *s) : st(s) {
        if (st) __atomic_fetch_add(&st->inFlightIsr, 1u, __ATOMIC_ACQ_REL);
    }
    ~ScopedVblankIsrFlight() {
        if (st) __atomic_fetch_sub(&st->inFlightIsr, 1u, __ATOMIC_RELEASE);
    }
    ScopedVblankIsrFlight(const ScopedVblankIsrFlight &) = delete;
    ScopedVblankIsrFlight &operator=(const ScopedVblankIsrFlight &) = delete;
};

inline void vblankInit(DpuVblankState *st, const DpuVblankIo &io) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
    st->io = io;
}

inline void vblankWriteRdPtrMaskLocked(DpuVblankState *st, bool enable, bool clearPending) {
    if (!st || !st->io.rdMdss || !st->io.wrMdss) return;
    const uint32_t cur = st->io.rdMdss(st->io.cookie, kIntf1TearIntrEnOff);
    if (enable) {
        if (clearPending) {
            st->io.wrMdss(st->io.cookie, kIntf1TearIntrClrOff, kIntf1TearIrqRdPtr);
            if (st->io.barrier) st->io.barrier(st->io.cookie);
        }
        st->io.wrMdss(st->io.cookie, kIntf1TearIntrEnOff, cur | kIntf1TearIrqRdPtr);
        if (st->io.barrier) st->io.barrier(st->io.cookie);
        if (st->io.maskGic) st->io.maskGic(st->io.cookie, false);
    } else {
        st->io.wrMdss(st->io.cookie, kIntf1TearIntrEnOff, cur & ~kIntf1TearIrqRdPtr);
        if (clearPending) {
            st->io.wrMdss(st->io.cookie, kIntf1TearIntrClrOff, kIntf1TearIrqRdPtr);
        }
        if (st->io.barrier) st->io.barrier(st->io.cookie);
        if (st->io.maskGic) st->io.maskGic(st->io.cookie, true);
    }
}

inline void vblankWriteRdPtrMask(DpuVblankState *st, bool enable, bool clearPending) {
    if (!st) return;
    ScopedVblankIrqLock guard(st);
    vblankWriteRdPtrMaskLocked(st, enable, clearPending);
}

inline bool vblankCanRunHw(const DpuVblankState *st) {
    if (!st) return false;
    return __atomic_load_n(&st->attached, __ATOMIC_ACQUIRE) != 0u &&
           __atomic_load_n(&st->suspended, __ATOMIC_ACQUIRE) == 0u &&
           __atomic_load_n(&st->softDisabled, __ATOMIC_ACQUIRE) == 0u &&
           __atomic_load_n(&st->faulted, __ATOMIC_ACQUIRE) == 0u;
}

inline int vblankRegister(DpuVblankState *st, DpuVblankCallback cb, void *ctx) {
    if (!st) return -1;
    ScopedVblankIrqLock guard(st);
    if (__atomic_load_n(&st->attached, __ATOMIC_ACQUIRE) == 0u) return -1;
    if (!cb) {
        __atomic_store_n(&st->cb, static_cast<DpuVblankCallback>(nullptr), __ATOMIC_RELEASE);
        __atomic_store_n(&st->cbCtx, static_cast<void *>(nullptr), __ATOMIC_RELEASE);
        return 0;
    }
    __atomic_store_n(&st->cbCtx, ctx, __ATOMIC_RELEASE);
    __atomic_store_n(&st->cb, cb, __ATOMIC_RELEASE);
    return 0;
}

inline void vblankArm(DpuVblankState *st, bool enable) {
    if (!st) return;
    ScopedVblankIrqLock guard(st);
    __atomic_store_n(&st->armed, enable ? 1u : 0u, __ATOMIC_RELEASE);
    if (__atomic_load_n(&st->attached, __ATOMIC_ACQUIRE) == 0u) return;
    if (enable) {
        if (vblankCanRunHw(st)) {
            vblankWriteRdPtrMaskLocked(st, true, true);
        }
    } else {
        vblankWriteRdPtrMaskLocked(st, false, true);
    }
}

inline void vblankSuspend(DpuVblankState *st) {
    if (!st) return;
    ScopedVblankIrqLock guard(st);
    __atomic_store_n(&st->suspended, 1u, __ATOMIC_RELEASE);
    if (__atomic_load_n(&st->attached, __ATOMIC_ACQUIRE) == 0u) return;
    vblankWriteRdPtrMaskLocked(st, false, true);
}

// Phase 2 of L-20 teardown/suspend barrier: wait outside spinlock (IRQs enabled) until any
// in-flight hard-IRQ handler (including callback dispatch) exits.
inline bool vblankDrainInFlight(DpuVblankState *st, uint32_t maxSpins = kVblankDrainMaxSpins) {
    if (!st) return true;
    for (uint32_t spin = 0u; spin < maxSpins; ++spin) {
        if (__atomic_load_n(&st->inFlightIsr, __ATOMIC_ACQUIRE) == 0u) return true;
        __atomic_fetch_add(&st->drainLoops, 1u, __ATOMIC_RELAXED);
        if (st->io.pause) st->io.pause(st->io.cookie);
    }
    return __atomic_load_n(&st->inFlightIsr, __ATOMIC_ACQUIRE) == 0u;
}

inline bool vblankSuspendAndDrain(DpuVblankState *st, uint32_t maxSpins = kVblankDrainMaxSpins) {
    if (!st) return true;
    vblankSuspend(st);
    return vblankDrainInFlight(st, maxSpins);
}

// L-20 two-phase teardown barrier:
//   Phase 1 (under IRQ-safe spinlock): disarm, clear callback/context, mask INTF_1 RD_PTR & GIC SPI 83.
//   Phase 2 (outside spinlock, IRQs enabled): drain inFlightIsr == 0 before caller releases wake source.
inline bool vblankUnregisterAndDrain(DpuVblankState *st, uint32_t maxSpins = kVblankDrainMaxSpins) {
    if (!st) return true;
    {
        ScopedVblankIrqLock guard(st);
        __atomic_store_n(&st->armed, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&st->cb, static_cast<DpuVblankCallback>(nullptr), __ATOMIC_RELEASE);
        __atomic_store_n(&st->cbCtx, static_cast<void *>(nullptr), __ATOMIC_RELEASE);
        if (__atomic_load_n(&st->attached, __ATOMIC_ACQUIRE) != 0u) {
            vblankWriteRdPtrMaskLocked(st, false, true);
        }
    }
    return vblankDrainInFlight(st, maxSpins);
}

inline void vblankResume(DpuVblankState *st) {
    if (!st) return;
    ScopedVblankIrqLock guard(st);
    __atomic_store_n(&st->suspended, 0u, __ATOMIC_RELEASE);
    if (__atomic_load_n(&st->attached, __ATOMIC_ACQUIRE) == 0u) return;
    if (__atomic_load_n(&st->armed, __ATOMIC_ACQUIRE) != 0u && vblankCanRunHw(st)) {
        vblankWriteRdPtrMaskLocked(st, true, true);
    }
}

inline void vblankSetSoftEnable(DpuVblankState *st, bool enable) {
    if (!st) return;
    ScopedVblankIrqLock guard(st);
    __atomic_store_n(&st->softDisabled, enable ? 0u : 1u, __ATOMIC_RELEASE);
    if (__atomic_load_n(&st->attached, __ATOMIC_ACQUIRE) == 0u) return;
    if (enable) {
        if (__atomic_load_n(&st->armed, __ATOMIC_ACQUIRE) != 0u && vblankCanRunHw(st)) {
            vblankWriteRdPtrMaskLocked(st, true, true);
        }
    } else {
        vblankWriteRdPtrMaskLocked(st, false, true);
    }
}

inline uint64_t vblankLastAbs(const DpuVblankState *st) {
    return st ? __atomic_load_n(&st->lastVblankAbs, __ATOMIC_ACQUIRE) : 0ULL;
}

inline void vblankTripSpuriousGuardLocked(DpuVblankState *st) {
    const uint32_t streak = __atomic_fetch_add(&st->spuriousStreak, 1u, __ATOMIC_RELAXED) + 1u;
    __atomic_fetch_add(&st->spuriousTotal, 1u, __ATOMIC_RELAXED);
    if (streak > kVblankMaxSpurious) {
        __atomic_store_n(&st->faulted, 1u, __ATOMIC_RELEASE);
        vblankWriteRdPtrMaskLocked(st, false, true);
    }
}

// Primary ISR for MDSS GIC SPI 83 (INTID 115). Never clears non-RD_PTR bits.
// Runs callback outside the spinlock (while still tracked by inFlightIsr) to avoid lock-order
// inversion with IOWorkLoop/IOInterruptEventSource and guarantee L-20 teardown drain safety.
inline void vblankHandleIrq(DpuVblankState *st) {
    if (!st || !st->io.rdMdss || !st->io.wrMdss) return;
    ScopedVblankIsrFlight flight(st);
    DpuVblankCallback invokeCb = nullptr;
    void *invokeCtx = nullptr;
    {
        ScopedVblankIsrLock guard(st);
        if (__atomic_load_n(&st->attached, __ATOMIC_ACQUIRE) == 0u) return;

        const uint32_t hwStat = st->io.rdMdss(st->io.cookie, kMdssHwIntrStatusOff);
        if (hwStat == 0u) {
            // Benign late GIC delivery raced with thread-side disarm/CLR: IRQ line is already low.
            __atomic_fetch_add(&st->emptyIrqs, 1u, __ATOMIC_RELAXED);
            if (__atomic_load_n(&st->armed, __ATOMIC_ACQUIRE) == 0u || !vblankCanRunHw(st)) {
                vblankWriteRdPtrMaskLocked(st, false, false);
            }
            return;
        }

        if ((hwStat & kMdssIntrMdpBit) == 0u) {
            // Peer MDSS block (e.g. DSI/DP) sharing level-high GIC SPI 83.
            // Decoupled from MDP spurious counter so peer IRQs never poison VBlank;
            // bounded by an independent high-water storm guard against unclaimed level-high storms.
            __atomic_fetch_add(&st->nonMdpIrqs, 1u, __ATOMIC_RELAXED);
            __atomic_store_n(&st->nonMdpLastMask, hwStat, __ATOMIC_RELAXED);
            __atomic_fetch_or(&st->nonMdpSeenMask, hwStat, __ATOMIC_RELAXED);
            const uint32_t streak = __atomic_fetch_add(&st->nonMdpStreak, 1u, __ATOMIC_RELAXED) + 1u;
            if (streak > kVblankMaxNonMdpStorm) {
                __atomic_store_n(&st->nonMdpStorm, 1u, __ATOMIC_RELEASE);
                __atomic_store_n(&st->faulted, 1u, __ATOMIC_RELEASE);
                vblankWriteRdPtrMaskLocked(st, false, true);
            }
            return;
        }

        const uint32_t tearStat = st->io.rdMdss(st->io.cookie, kIntf1TearIntrStatOff);
        if ((tearStat & kIntf1TearIrqRdPtr) != 0u) {
            st->io.wrMdss(st->io.cookie, kIntf1TearIntrClrOff, kIntf1TearIrqRdPtr);
            if (st->io.barrier) st->io.barrier(st->io.cookie);
            const uint64_t ts = st->io.nowAbs ? st->io.nowAbs(st->io.cookie) : 0ULL;
            __atomic_store_n(&st->lastVblankAbs, ts, __ATOMIC_RELEASE);
            __atomic_store_n(&st->spuriousStreak, 0u, __ATOMIC_RELAXED);
            __atomic_store_n(&st->nonMdpStreak, 0u, __ATOMIC_RELAXED);
            __atomic_fetch_add(&st->irqCount, 1u, __ATOMIC_RELAXED);

            if (__atomic_load_n(&st->armed, __ATOMIC_ACQUIRE) != 0u && vblankCanRunHw(st)) {
                invokeCb = __atomic_load_n(&st->cb, __ATOMIC_ACQUIRE);
                invokeCtx = __atomic_load_n(&st->cbCtx, __ATOMIC_ACQUIRE);
            } else {
                __atomic_fetch_add(&st->disarmedIrqs, 1u, __ATOMIC_RELAXED);
                vblankWriteRdPtrMaskLocked(st, false, false);
            }
        } else {
            vblankTripSpuriousGuardLocked(st);
        }
    }
    if (invokeCb) invokeCb(invokeCtx);
}

// Helper for NativeLegacyDisplay retireSwap() wedge recovery:
// clear transferred/timedKickDeferred whenever retirement is active even if retireSwap() returns false.
inline bool shouldReleaseWedgedSwap(bool retirementEnabled, bool retired) {
    return retirementEnabled && !retired;
}

// ============================================================================
// 7. Apple Internal Display ProductID Codec & HiDPI Scaling Override Constants
// ============================================================================
// Verified against SkyLight CAWSBackend::process_display_connect & QuartzCore IOMFBDisplay:
//   - Built-in panels use DisplayVendorID = 0x0610 (1552).
//   - ProductAttributes.ProductID must be a 64-bit little-endian ASCII string "A<decimal>"
//     (byte 0 = 'A', bytes 1..N = ASCII decimal digits); raw integers fall back to 'unkn'.
//   - Built-in RGBLayer_MaxScale = 2 unlocks SkyLight / Display::sanitize_dimension_scale
//     0.5..1.0 backing scale factors (1.25x -> 2.5x HiDPI 1344x2016, 1.3125x -> 2.625x HiDPI
//     1280x1920), while RGBLayer_MinScaleFraction = 1 blocks oversized backing surfaces
//     (e.g. 3360x5040) and dpout remains {1, 1}.
//   - Paired with board/opd2515/board.toml text_fixups (dyld_shared_cache_arm64e.03 +0x5de5d24
//     in QuartzCore IOMFBDisplay::use_assembly_surface() const, VA 0x18e1e5d24): guarded by
//     `this+0x428` bit 4 (render rect != physical output rect), forces `use_assembly_surface()`
//     to return 1 (`tbnz w9, #0, 0x18e1e5d84` -> `b 0x18e1e5d84`) whenever scaling is active
//     (since OPD2515-FB has no HW scaler and validateSwap enforces exact 1:1 1680x2520 rects),
//     routing scaled HiDPI modes through QuartzCore GPU assembly (`MetalContext::copy_surface`
//     -> `Context::copy_surface`) into a 1:1 1680x2520 surface for NativeLegacyDisplay direct
//     scanout. When the render rect equals the physical output rect (e.g. native 2.0x
//     1680x2520), `tbz w9, #4` skips this patch and does not force extra GPU assembly.
constexpr uint32_t kPanelVendorIdApple       = 0x0610u; // 1552
constexpr uint32_t kPanelProductIdOpd2515    = 0x2515u; // 9493
constexpr uint32_t kPanelProductIdUnknown    = 0x756e6b6eu; // 'unkn'

constexpr uint64_t encodeAppleInternalProductId(uint32_t productId) {
    if (productId > 9999999u) return 0ULL;
    uint8_t digits[7] = {};
    uint32_t count = 0u;
    if (productId == 0u) {
        digits[count++] = static_cast<uint8_t>('0');
    } else {
        uint32_t v = productId;
        while (v > 0u) {
            digits[count++] = static_cast<uint8_t>('0' + (v % 10u));
            v /= 10u;
        }
    }
    uint64_t encoded = static_cast<uint64_t>('A');
    for (uint32_t i = 0u; i < count; ++i) {
        const uint8_t ch = digits[count - 1u - i];
        encoded |= static_cast<uint64_t>(ch) << (8u * (i + 1u));
    }
    return encoded;
}

constexpr uint32_t decodeAppleInternalProductId(uint64_t encoded) {
    if ((encoded & 0xffULL) != static_cast<uint64_t>('A')) return kPanelProductIdUnknown;
    uint32_t value = 0u;
    uint32_t digits = 0u;
    bool sawZero = false;
    for (uint32_t i = 1u; i < 8u; ++i) {
        const uint8_t ch = static_cast<uint8_t>((encoded >> (8u * i)) & 0xffULL);
        if (ch == 0u) {
            sawZero = true;
            continue;
        }
        if (sawZero) return kPanelProductIdUnknown;
        if (ch < static_cast<uint8_t>('0') || ch > static_cast<uint8_t>('9')) {
            return kPanelProductIdUnknown;
        }
        value = value * 10u + static_cast<uint32_t>(ch - static_cast<uint8_t>('0'));
        ++digits;
    }
    return (digits > 0u) ? value : kPanelProductIdUnknown;
}

constexpr uint64_t kPanelProductIdEncoded = encodeAppleInternalProductId(kPanelProductIdOpd2515);
static_assert(kPanelProductIdEncoded == 0x3339343941ULL,
              "OPD2515 internal ProductID must encode to little-endian ASCII 'A9493'");
static_assert(decodeAppleInternalProductId(kPanelProductIdEncoded) == kPanelProductIdOpd2515,
              "OPD2515 internal ProductID must round-trip cleanly");

constexpr uint32_t kPanelRgbMinScaleFraction = 1u;
constexpr uint32_t kPanelRgbMaxScale         = 2u;
constexpr uint32_t kDpoutScaleLimit          = 1u;

constexpr uint32_t kDefaultHiDpiLogicalW     = 840u;
constexpr uint32_t kDefaultHiDpiLogicalH     = 1260u;
constexpr uint32_t kScaled25xBackingW        = 1344u;
constexpr uint32_t kScaled25xBackingH        = 2016u;
constexpr uint32_t kScaled2625xBackingW      = 1280u;
constexpr uint32_t kScaled2625xBackingH      = 1920u;

inline constexpr void encodeScaleResolutionBe(uint32_t w, uint32_t h, uint8_t out[8]) {
    if (!out) return;
    out[0] = static_cast<uint8_t>((w >> 24) & 0xffu);
    out[1] = static_cast<uint8_t>((w >> 16) & 0xffu);
    out[2] = static_cast<uint8_t>((w >>  8) & 0xffu);
    out[3] = static_cast<uint8_t>( w        & 0xffu);
    out[4] = static_cast<uint8_t>((h >> 24) & 0xffu);
    out[5] = static_cast<uint8_t>((h >> 16) & 0xffu);
    out[6] = static_cast<uint8_t>((h >>  8) & 0xffu);
    out[7] = static_cast<uint8_t>( h        & 0xffu);
}

inline constexpr void encodeDefaultResolutionBe(uint32_t w, uint32_t h, uint32_t flags, uint8_t out[12]) {
    if (!out) return;
    encodeScaleResolutionBe(w, h, out);
    out[8]  = static_cast<uint8_t>((flags >> 24) & 0xffu);
    out[9]  = static_cast<uint8_t>((flags >> 16) & 0xffu);
    out[10] = static_cast<uint8_t>((flags >>  8) & 0xffu);
    out[11] = static_cast<uint8_t>( flags        & 0xffu);
}

// ============================================================================
// 8. Content Protection / HDCP Scanout Capability Contract
// ============================================================================
// Verified against 26C5035r kernelcache.decompressed & SkyLight/QuartzCore:
//   - Base IOMobileFramebuffer::protection_bits() (vtable slot 367, diversity 0x3ede,
//     0xfffffe000ac337e8) returns 0x7ULL (`mov w0, #7; ret`), and
//     IOMobileFramebufferLegacy::get_protection_options(uint64_t *) (vtable slot 301,
//     diversity 0xd85a, 0xfffffe000ac2f2b8) forwards that 64-bit mask to userspace
//     IOMobileFramebufferGetProtectionOptions.
//   - OPD2515 / SM8845P has no Apple SEP / DCP protected scanout pipe or AdrenoMetal
//     protected command queue, and IOSurfaceClient::init (0xfffffe000aeec0e8) skips
//     userspace VA mapping (`IOSurfaceGetBaseAddress == NULL`) whenever
//     kIOSurfaceProtectionOptions != 0, causing AdrenoMetal texture import to return
//     nil (WindowServer display freeze + lock-screen Transition::PopulateCapture SIGABRT).
//   - Both primary BOE XN254 DSI0 and external USB-C DP-out report 0ULL protection bits.
constexpr uint64_t kLegacyIomfbDefaultProtectionBits = 0x7ULL;
constexpr uint64_t kOpd2515ProtectionBits            = 0x0ULL;

constexpr uint64_t displayProtectionBits(bool primary, bool dpout) {
    (void)primary;
    (void)dpout;
    return kOpd2515ProtectionBits;
}

inline bool fillDisplayProtectionOptions(bool primary, bool dpout, uint64_t *outOptions) {
    if (!outOptions) return false;
    *outOptions = displayProtectionBits(primary, dpout);
    return true;
}

// ---------------------------------------------------------------------------
// Internal & External 1:1 Sub-Rectangle (Letterbox / Pillarbox) Swap Helpers
// (Issue #338: non-2:3 modes such as 960x1280 submit 1680x1260 or 1680x1576
//  letterboxed BGRA swaps to the 1680x2520 internal panel)
// ---------------------------------------------------------------------------

inline bool isFullPanelRect(const uint32_t sr[4], const uint32_t dr[4],
                            uint32_t width, uint32_t height) {
    if (!sr || !dr) return false;
    return width > 0u && height > 0u &&
           sr[0] == 0u && sr[1] == 0u && sr[2] == width && sr[3] == height &&
           dr[0] == 0u && dr[1] == 0u && dr[2] == width && dr[3] == height;
}

// Validate a 1:1 non-empty sub-rectangle swap (`sr` -> `dr`) within `width x height`.
// Computes the required minimum source surface dimensions `(outNeedW, outNeedH)` with
// overflow-safe 64-bit arithmetic so callers can verify IOSurface width/height/bounds.
inline bool validateSubrectSwap(uint32_t width, uint32_t height,
                                const uint32_t sr[4], const uint32_t dr[4],
                                uint32_t *outNeedW, uint32_t *outNeedH) {
    if (!sr || !dr) return false;
    if (width == 0u || height == 0u) return false;
    if (sr[2] == 0u || sr[3] == 0u) return false;
    if (sr[2] != dr[2] || sr[3] != dr[3]) return false;
    const uint64_t srRight = uint64_t(sr[0]) + uint64_t(sr[2]);
    const uint64_t srBottom = uint64_t(sr[1]) + uint64_t(sr[3]);
    const uint64_t drRight = uint64_t(dr[0]) + uint64_t(dr[2]);
    const uint64_t drBottom = uint64_t(dr[1]) + uint64_t(dr[3]);
    if (srRight > 0xffffffffULL || srBottom > 0xffffffffULL) return false;
    if (drRight > uint64_t(width) || drBottom > uint64_t(height)) return false;
    if (outNeedW) *outNeedW = uint32_t(srRight);
    if (outNeedH) *outNeedH = uint32_t(srBottom);
    return true;
}

// Copy a validated 32-bit BGRA/BGRX 1:1 sub-rectangle (`sr` -> `dr`) into the
// scanout framebuffer (`dstW x dstH`), filling only the surrounding letterbox /
// pillarbox bars with opaque black (0xff000000U) to avoid double-writing active pixels.
inline bool copySubrectWithBlackBars(volatile void *dstBase, uint64_t dstBytes,
                                     uint64_t dstStride, uint32_t dstW, uint32_t dstH,
                                     const void *srcBase, uint64_t srcBytes,
                                     uint64_t srcStride, const uint32_t sr[4],
                                     const uint32_t dr[4]) {
    if (!dstBase || !srcBase) return false;
    if ((reinterpret_cast<uintptr_t>(dstBase) & 3u) != 0u ||
        (reinterpret_cast<uintptr_t>(srcBase) & 3u) != 0u) {
        return false;
    }
    uint32_t needW = 0u, needH = 0u;
    if (!validateSubrectSwap(dstW, dstH, sr, dr, &needW, &needH)) return false;

    const uint64_t dstRowBytes = uint64_t(dstW) * 4ULL;
    const uint64_t srcNeedRowBytes = uint64_t(needW) * 4ULL;
    if (dstStride < dstRowBytes || (dstStride & 3ULL) != 0ULL) return false;
    if (srcStride < srcNeedRowBytes || (srcStride & 3ULL) != 0ULL) return false;
    if (uint64_t(dstH - 1u) > (dstBytes >= dstRowBytes ? (dstBytes - dstRowBytes) / dstStride : 0ULL) ||
        dstBytes < dstRowBytes) {
        return false;
    }
    if (uint64_t(needH - 1u) > (srcBytes >= srcNeedRowBytes ? (srcBytes - srcNeedRowBytes) / srcStride : 0ULL) ||
        srcBytes < srcNeedRowBytes) {
        return false;
    }

    auto *dst = reinterpret_cast<volatile uint8_t *>(dstBase);
    const auto *src = static_cast<const uint8_t *>(srcBase);
    const uint32_t black = 0xff000000U;
    const uint32_t topRows = dr[1];
    const uint32_t copyW = dr[2];
    const uint32_t copyH = dr[3];
    const uint32_t leftCols = dr[0];
    const uint32_t rightStart = dr[0] + copyW;
    const uint32_t bottomStart = dr[1] + copyH;

    // Top letterbox bar
    for (uint32_t y = 0u; y < topRows; ++y) {
        auto *out = reinterpret_cast<volatile uint32_t *>(dst + uint64_t(y) * dstStride);
        for (uint32_t x = 0u; x < dstW; ++x) out[x] = black;
    }

    // Active band: left pillarbox bar + active pixels + right pillarbox bar
    for (uint32_t y = 0u; y < copyH; ++y) {
        auto *out = reinterpret_cast<volatile uint32_t *>(dst + uint64_t(topRows + y) * dstStride);
        const auto *in = reinterpret_cast<const uint32_t *>(src + uint64_t(sr[1] + y) * srcStride);
        for (uint32_t x = 0u; x < leftCols; ++x) out[x] = black;
        for (uint32_t x = 0u; x < copyW; ++x) out[leftCols + x] = in[sr[0] + x];
        for (uint32_t x = rightStart; x < dstW; ++x) out[x] = black;
    }

    // Bottom letterbox bar
    for (uint32_t y = bottomStart; y < dstH; ++y) {
        auto *out = reinterpret_cast<volatile uint32_t *>(dst + uint64_t(y) * dstStride);
        for (uint32_t x = 0u; x < dstW; ++x) out[x] = black;
    }
    return true;
}

// Validate surface stride & allocation bounds for 32-bit BGRA/BGRX (bpp=4) or 64-bit RGhA (bpp=8).
inline bool validateSurfacePixelBounds(uint32_t width, uint32_t height,
                                       uint32_t bytesPerPixel, uint64_t stride,
                                       uint64_t allocation, uint64_t descriptorBytes) {
    if (width == 0u || height == 0u || width > 16384u || height > 16384u) return false;
    if (bytesPerPixel != 4u && bytesPerPixel != 8u) return false;
    const uint64_t minRowBytes = uint64_t(width) * uint64_t(bytesPerPixel);
    if (stride < minRowBytes || (stride & (uint64_t(bytesPerPixel) - 1ULL)) != 0ULL) return false;
    if (stride > UINT64_MAX / uint64_t(height)) return false;
    const uint64_t needBytes = stride * uint64_t(height);
    return allocation >= needBytes && descriptorBytes >= allocation;
}

// Convert a validated 64-bit RGBA half-float ('RGhA') 1:1 sub-rectangle (`sr` -> `dr`)
// into a 32-bit BGRA scanout framebuffer (`dstW x dstH`) using the 32768-entry positive-half
// LUT `halfLut`, filling only the surrounding letterbox / pillarbox bars with opaque black.
inline bool convertHalfSubrectWithBlackBars(volatile void *dstBase, uint64_t dstBytes,
                                            uint64_t dstStride, uint32_t dstW, uint32_t dstH,
                                            const void *srcBase, uint64_t srcBytes,
                                            uint64_t srcStride, const uint32_t sr[4],
                                            const uint32_t dr[4], const uint8_t *halfLut) {
    if (!dstBase || !srcBase || !halfLut) return false;
    if ((reinterpret_cast<uintptr_t>(dstBase) & 3u) != 0u ||
        (reinterpret_cast<uintptr_t>(srcBase) & 7u) != 0u) {
        return false;
    }
    uint32_t needW = 0u, needH = 0u;
    if (!validateSubrectSwap(dstW, dstH, sr, dr, &needW, &needH)) return false;

    const uint64_t dstRowBytes = uint64_t(dstW) * 4ULL;
    const uint64_t srcNeedRowBytes = uint64_t(needW) * 8ULL;
    if (dstStride < dstRowBytes || (dstStride & 3ULL) != 0ULL) return false;
    if (srcStride < srcNeedRowBytes || (srcStride & 7ULL) != 0ULL) return false;
    if (dstBytes < dstRowBytes ||
        uint64_t(dstH - 1u) > (dstBytes - dstRowBytes) / dstStride) {
        return false;
    }
    if (srcBytes < srcNeedRowBytes ||
        uint64_t(needH - 1u) > (srcBytes - srcNeedRowBytes) / srcStride) {
        return false;
    }

    auto *dst = reinterpret_cast<volatile uint8_t *>(dstBase);
    const auto *src = static_cast<const uint8_t *>(srcBase);
    const uint32_t black = 0xff000000U;
    const uint32_t topRows = dr[1];
    const uint32_t copyW = dr[2];
    const uint32_t copyH = dr[3];
    const uint32_t leftCols = dr[0];
    const uint32_t rightStart = dr[0] + copyW;
    const uint32_t bottomStart = dr[1] + copyH;

    // Top letterbox bar
    for (uint32_t y = 0u; y < topRows; ++y) {
        auto *out = reinterpret_cast<volatile uint32_t *>(dst + uint64_t(y) * dstStride);
        for (uint32_t x = 0u; x < dstW; ++x) out[x] = black;
    }

    // Active band: left pillarbox bar + converted RGhA->BGRA pixels + right pillarbox bar
    for (uint32_t y = 0u; y < copyH; ++y) {
        auto *out = reinterpret_cast<volatile uint32_t *>(dst + uint64_t(topRows + y) * dstStride);
        const auto *in = reinterpret_cast<const uint64_t *>(src + uint64_t(sr[1] + y) * srcStride);
        for (uint32_t x = 0u; x < leftCols; ++x) out[x] = black;
        for (uint32_t x = 0u; x < copyW; ++x) {
            const uint64_t p = in[sr[0] + x];
            const uint32_t r = static_cast<uint32_t>(p) & 0xffffu;
            const uint32_t g = static_cast<uint32_t>(p >> 16) & 0xffffu;
            const uint32_t b = static_cast<uint32_t>(p >> 32) & 0xffffu;
            const uint32_t rv = (r & 0x8000u) ? 0u : halfLut[r];
            const uint32_t gv = (g & 0x8000u) ? 0u : halfLut[g];
            const uint32_t bv = (b & 0x8000u) ? 0u : halfLut[b];
            out[leftCols + x] = 0xff000000u | (rv << 16) | (gv << 8) | bv;
        }
        for (uint32_t x = rightStart; x < dstW; ++x) out[x] = black;
    }

    // Bottom letterbox bar
    for (uint32_t y = bottomStart; y < dstH; ++y) {
        auto *out = reinterpret_cast<volatile uint32_t *>(dst + uint64_t(y) * dstStride);
        for (uint32_t x = 0u; x < dstW; ++x) out[x] = black;
    }
    return true;
}

} // namespace opd2515_disp
