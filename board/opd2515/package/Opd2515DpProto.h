// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P / Project 0x6548): Zero-kernel-dependency DisplayPort
// Alt-Mode protocol, register contract, 3nm DP PLL tables, WAS4783 SBU arbiter math,
// QMP Combo PHY v8 coexistence planner, DP AUX / DPCD / EDID parser, and MSA/TU helpers.
//
// Compiled identically by both XNU drivers (Opd2515Dp.cpp, Opd2515FastChg.cpp) and the
// Mac Gate C host unit test (tests/dp_host_test.cpp, -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined).
//
// All hardware facts verified directly against:
//   - capture/live.dts (qcom,dp_display@9ad2000, qcom,dp_pll@88eb000, typec_switch@42)
//   - capture/groundtruth/ko/display/msm_drm.ko (dp_aux_configure_typec_switch is_project(0x6548),
//     dp_catalog_get_v420, dp_config_vco_rate_3nm .rodata+0xa8ea8, dp_catalog_panel_config_msa_v500)
//   - capture/groundtruth/ko/vendor_dlkm/lib/modules/oplus_typec_switch_i2c.ko
//   - capture/dp-groundtruth/post_plug/{ipc_altmode,ipc_drm_dp,ipc_drm_dp_aux,dmesg}.txt (DELL D2421H)
//   - Cross-checked with UniXNU-iceland SM8850 (BSD-2-Clause-Patent).
#ifndef OPD2515_DP_PROTO_H
#define OPD2515_DP_PROTO_H

#include <stddef.h>
#include <stdint.h>

namespace opd2515_dp {

// ---------------------------------------------------------------------------
// 1. Verified SM8845P (alor/canoe) physical addresses & register offsets
// ---------------------------------------------------------------------------
constexpr uint64_t kGccPhys            = 0x00100000ULL;
constexpr uint64_t kGccDispAhbCbcr     = 0x00127004ULL; // gcc_disp_ahb_clk
constexpr uint64_t kGccDispHfAxiCbcr   = 0x0012701cULL; // gcc_disp_hf_axi_clk
constexpr uint64_t kGccUsb3AuxCbcr     = 0x00139068ULL; // gcc_usb3_prim_phy_aux_clk
constexpr uint64_t kGccUsb3ComAuxCbcr  = 0x0013906cULL; // gcc_usb3_prim_phy_com_aux_clk
constexpr uint64_t kGccUsb3PipeCbcr    = 0x00139070ULL; // gcc_usb3_prim_phy_pipe_clk
constexpr uint64_t kGccUsb3AuxRcg      = 0x00139078ULL;
constexpr uint64_t kGccUsb3PhyBcr      = 0x00150000ULL;
constexpr uint64_t kGccUsb3GlobBcr     = 0x00150008ULL;
constexpr uint64_t kGccUsb3PhyGdsc     = 0x00150018ULL; // bit 31 = PWR_ON
constexpr uint64_t kTcsrUsb3Clkref     = 0x01fd504cULL; // tcsr_usb3_clkref_en

// DISPCC (`clock-controller@9ba2000`, `qcom,alor-dispcc`)
constexpr uint64_t kDispccPhys         = 0x09ba2000ULL;
constexpr uint32_t kDispccSize         = 0x00010000u;
constexpr uint32_t kCcPll0L            = 0x0010u; // disp_cc_pll0: integer and fraction
constexpr uint32_t kCcPll0Alpha        = 0x0014u;
constexpr uint32_t kCcMdpRcgCfg        = 0x8168u; // disp_cc_mdss_mdp_clk_src
constexpr uint32_t kCcMdpCbcr          = 0x8010u;
constexpr uint32_t kCcDptx0LinkCbcr    = 0x805cu;
constexpr uint32_t kCcDptx0LinkIntfCbcr= 0x8064u;
constexpr uint32_t kCcDptx0Pixel0Cbcr  = 0x806cu;
constexpr uint32_t kCcDptx0AuxCbcr     = 0x8074u;
constexpr uint32_t kCcAhbCbcr          = 0x80c4u;
constexpr uint32_t kCcDptx0LinkRcg     = 0x81fcu; // CMD=+0x00, CFG=+0x04
constexpr uint32_t kCcDptx0LinkDiv     = 0x8214u;
constexpr uint32_t kCcDptx0Pixel0Rcg   = 0x8218u; // CMD=+0x00, CFG=+0x04, M=+0x08, N=+0x0c, D=+0x10
constexpr uint32_t kCcDptx0AuxRcg      = 0x8248u; // CMD=+0x00, CFG=+0x04
constexpr uint32_t kCcMdssGdsc         = 0x9000u; // PA 0x09bab000, bit 31 = PWR_ON

constexpr uint32_t kCbcrEnableBit      = 1u << 0;
constexpr uint32_t kCbcrClkOffBit      = 1u << 31;
constexpr uint32_t kGdscPwrOnBit       = 1u << 31;
constexpr uint32_t kRcgCmdUpdate       = 1u << 0;

// QMP Combo PHY v8 (`0x088e8000`, size `0x4000` covers COM + USB3 + DP PLL/TX0/TX1/PHY)
constexpr uint64_t kQmpBasePhys        = 0x088e8000ULL;
constexpr uint32_t kQmpFullSize        = 0x00004000u;
constexpr uint32_t kQmpOffCom          = 0x0000u; // usb3_dp_com @ 0x088e8000
constexpr uint32_t kQmpOffDpPll        = 0x3000u; // dp_pll      @ 0x088eb000 (SERDES COM)
constexpr uint32_t kQmpOffDpTx0        = 0x3400u; // dp_ln_tx0   @ 0x088eb400
constexpr uint32_t kQmpOffDpTx1        = 0x3800u; // dp_ln_tx1   @ 0x088eb800
constexpr uint32_t kQmpOffDpPhy        = 0x3c00u; // dp_phy      @ 0x088ebc00

// usb3_dp_com offsets (from kQmpOffCom)
constexpr uint32_t kComPhyModeCtrl     = 0x00u; // 0x1=USB3, 0x2=DP, 0x3=USB3|DP
constexpr uint32_t kComSwReset         = 0x04u;
constexpr uint32_t kComPwrDownCtrl     = 0x08u; // 0x1 = power on
constexpr uint32_t kComSwiCtrl         = 0x0cu;
constexpr uint32_t kComTypecCtrl       = 0x10u; // 0x2 = Normal(CC1), 0x3 = Reverse(CC2)
constexpr uint32_t kComResetOvrdCtrl   = 0x1cu; // bit0=DP_OVRD, bit1=DP_RST, bit2=USB3_OVRD, bit3=USB3_RST

// DP_PHY offsets (from kQmpOffDpPhy = 0x3c00)
constexpr uint32_t kPhyCfg             = 0x10u;
constexpr uint32_t kPhyCfg1            = 0x14u;
constexpr uint32_t kPhyPdCtl           = 0x18u; // 0x67 AUX, 0x75 2L-N, 0x6d 2L-R, 0x7d 4L, 0x02 off
constexpr uint32_t kPhyMode            = 0x1cu; // 0x5c Normal, 0x4c Reverse
constexpr uint32_t kPhyAuxCfg0         = 0x20u; // ..0x44 (10 regs)
constexpr uint32_t kPhyAuxIntMask      = 0x54u; // v4/v8 (phy-version 0x800): mask=0x54, clear=0x58
constexpr uint32_t kPhyAuxIntClear     = 0x58u;
constexpr uint32_t kPhyVcoDiv          = 0x70u; // 0=div6(HBR3), 1=div2(RBR/HBR), 2=div4(HBR2)
constexpr uint32_t kPhyTx01LaneCtl     = 0x78u;
constexpr uint32_t kPhyTx23LaneCtl     = 0x9cu;
constexpr uint32_t kPhySpare0          = 0xc8u;
constexpr uint32_t kPhyAuxIntStatus    = 0xe0u; // v6/v8 AUX interrupt status
constexpr uint32_t kPhyStatus          = 0xe4u; // bit0=C_READY, bit1=PHY_READY

// DP SERDES COM offsets (from kQmpOffDpPll = 0x3000)
constexpr uint32_t kSerdesBiasEn       = 0xdcu; // 0x17 (0x1f w/ SSC)
constexpr uint32_t kSerdesResetsmCtrl  = 0x118u;
constexpr uint32_t kSerdesCmnStatus    = 0x2c8u; // bit0=CMN_READY, bit1=PLL_LOCKED
constexpr uint32_t kSerdesCReadyStatus = 0x2f0u; // bit0=C_READY

// DP Controller (`0x09ad2000`, size `0x4000` covers ahb/aux/link/p0/p1)
constexpr uint64_t kDpCtrlPhys         = 0x09ad2000ULL;
constexpr uint32_t kDpCtrlSize         = 0x00004000u;
constexpr uint32_t kDpOffAhb           = 0x0000u; // 0x09ad2000
constexpr uint32_t kDpOffAux           = 0x0200u; // 0x09ad2200
constexpr uint32_t kDpOffLink          = 0x1000u; // 0x09ad3000
constexpr uint32_t kDpOffP0            = 0x2000u; // 0x09ad4000
constexpr uint32_t kDpOffP1            = 0x3000u; // 0x09ad5000

// DP AHB register offsets (from kDpOffAhb)
constexpr uint32_t kDpHwVersion        = 0x0000u; // live: 0x20000000
constexpr uint32_t kDpSwReset          = 0x0010u; // bit0=DP_SW_RESET
constexpr uint32_t kDpPhyCtrl          = 0x0014u; // 0x5 = SW_RESET | PHY_RESET
constexpr uint32_t kDpClkCtrl          = 0x0018u;
constexpr uint32_t kDpClkActive        = 0x001cu;
constexpr uint32_t kDpIntrStatus       = 0x0020u;
constexpr uint32_t kDpIntrStatus2      = 0x0024u; // bit0=READY_FOR_VIDEO, bit3=IDLE_PATTERNS_SENT; ack=(b<<1), en=(b<<2)
constexpr uint32_t kDpIntr2ReadyVideo  = 1u << 0;
constexpr uint32_t kDpIntr2IdleSent    = 1u << 3;
constexpr uint32_t kDpIntr2EnablesMask = 0x249u << 2;

// DP Link register offsets (from kDpOffLink = 0x1000)
constexpr uint32_t kLinkMainlinkCtrl   = 0x000u; // bit0=EN, bit1=RESET, bit23:24=FLUSH_MODE(3), bit25=FB_BOUNDARY_SEL
constexpr uint32_t kLinkStateCtrl      = 0x004u; // 0x1=TPS1, 0x2=TPS2, 0x4=TPS3, 0x8=TPS4, 0x80=SEND_VIDEO, 0x100=PUSH_IDLE
constexpr uint32_t kLinkConfigCtrl     = 0x008u;
constexpr uint32_t kLinkMvid           = 0x010u;
constexpr uint32_t kLinkNvid           = 0x018u;
constexpr uint32_t kLinkTotalHorVer    = 0x01cu;
constexpr uint32_t kLinkStartHorVer    = 0x020u;
constexpr uint32_t kLinkSyncWidthPol   = 0x024u;
constexpr uint32_t kLinkActiveHorVer   = 0x028u;
constexpr uint32_t kLinkMisc0          = 0x02cu;
constexpr uint32_t kLinkValidBoundary  = 0x030u;
constexpr uint32_t kLinkValidBoundary2 = 0x034u;
constexpr uint32_t kLinkLaneMap        = 0x038u; // 0xe4 = <0 1 2 3>
constexpr uint32_t kLinkMainlinkReady  = 0x040u; // bit0=READY_FOR_VIDEO, bit3=TPS1, bit4=TPS2, bit5=TPS3, bit6=TPS4
constexpr uint32_t kLinkMainlinkLevels = 0x044u; // 0xa08 (safe_to_exit=8)
constexpr uint32_t kLinkTu             = 0x04cu;

// DP Link Audio & SDP register offsets (from kDpOffLink = 0x1000; verified in msm_drm.ko)
constexpr uint32_t kLinkAudioCfg       = 0x200u; // bit0=DP_AUDIO_ENGINE_EN
constexpr uint32_t kLinkAudioStatus    = 0x204u;
constexpr uint32_t kLinkAudioAcr       = 0x210u; // 0x80004100 | (sel << 4)
constexpr uint32_t kLinkAudioSdp       = 0x228u; // SDP_CFG
constexpr uint32_t kLinkAudioSdp2      = 0x22cu; // SDP_CFG2
constexpr uint32_t kLinkAudioTs0       = 0x230u; // AUDIO_TIMESTAMP_0 (+4 = _1)
constexpr uint32_t kLinkAudioSt0       = 0x240u; // AUDIO_STREAM_0 (+4 = _1)
constexpr uint32_t kLinkAudioCm0       = 0x278u; // AUDIO_COPYMANAGEMENT_0 (+4 = _1)
constexpr uint32_t kLinkAudioIsrc0     = 0x290u; // AUDIO_ISRC_0 (+4 = _1)
constexpr uint32_t kLinkAudioIf0       = 0x2a8u; // AUDIO_INFOFRAME_0 (+4 = _1)

// DP P0 (stream 0 / TPG) register offsets (from kDpOffP0 = 0x2000)
constexpr uint32_t kP0BistEn           = 0x000u;
constexpr uint32_t kP0TimingEngineEn   = 0x010u;
constexpr uint32_t kP0IntfConfig       = 0x014u; // bit4=DATABUS_WIDEN
constexpr uint32_t kP0HsyncCtl         = 0x018u;
constexpr uint32_t kP0VsyncPeriodF0    = 0x01cu;
constexpr uint32_t kP0VsyncPeriodF1    = 0x020u;
constexpr uint32_t kP0VsyncPulseF0     = 0x024u;
constexpr uint32_t kP0VsyncPulseF1     = 0x028u;
constexpr uint32_t kP0DisplayVStartF0  = 0x02cu;
constexpr uint32_t kP0DisplayVEndF0    = 0x034u;
constexpr uint32_t kP0DisplayHctl      = 0x04cu;
constexpr uint32_t kP0ActiveHctl       = 0x050u;
constexpr uint32_t kP0HsyncSkew        = 0x058u;
constexpr uint32_t kP0TpgMainCtrl      = 0x060u; // 0x100 = CHECKERED_RECT_PATTERN
constexpr uint32_t kP0TpgCfgCtrl       = 0x064u; // 0x5 = 8bpc RGB
constexpr uint32_t kP0CompressionDto   = 0x07cu;

// QMP TX0 / TX1 register offsets (from kQmpOffDpTx0 = 0x3400 / kQmpOffDpTx1 = 0x3800)
constexpr uint32_t kTxEmpPost1Lvl      = 0x00cu;
constexpr uint32_t kTxDrvLvl           = 0x014u;
constexpr uint32_t kTxTransceiverBias  = 0x054u;
constexpr uint32_t kTxHighzDrvrEn      = 0x058u;
constexpr uint32_t kTxLanePol          = 0x05cu;
// Exact msm dp_reg.h bit positions for DP_INTR_STATUS (0x0020):
//   [3]=AUX_I2C_DONE [6]=WRONG_ADDR [9]=TIMEOUT [12]=NACK_DEFER
//   [15]=WRONG_DATA_CNT [18]=I2C_NACK [21]=I2C_DEFER [24]=PLL_UNLOCK [27]=AUX_ERROR
//   For each status bit b, ACK is (b << 1), MASK is (b << 2).
constexpr uint32_t kDpIntrAuxDone      = 1u << 3;
constexpr uint32_t kDpIntrWrongAddr    = 1u << 6;
constexpr uint32_t kDpIntrTimeout      = 1u << 9;
constexpr uint32_t kDpIntrNackDefer    = 1u << 12;
constexpr uint32_t kDpIntrWrongCnt     = 1u << 15;
constexpr uint32_t kDpIntrI2cNack      = 1u << 18;
constexpr uint32_t kDpIntrI2cDefer     = 1u << 21;
constexpr uint32_t kDpIntrPllUnlock    = 1u << 24;
constexpr uint32_t kDpIntrAuxError     = 1u << 27;
constexpr uint32_t kDpIntrStatus1Mask  = kDpIntrAuxDone | kDpIntrWrongAddr | kDpIntrTimeout |
                                         kDpIntrNackDefer | kDpIntrWrongCnt | kDpIntrI2cNack |
                                         kDpIntrI2cDefer | kDpIntrPllUnlock | kDpIntrAuxError;
constexpr uint32_t kDpIntrEnables1Mask = kDpIntrStatus1Mask << 2;
constexpr uint32_t kDpIntrRetryMask    = kDpIntrTimeout | kDpIntrNackDefer | kDpIntrI2cDefer | kDpIntrAuxError;

// DP AUX register offsets (from kDpOffAux = 0x0200)
constexpr uint32_t kAuxCtrl            = 0x030u; // bit0=ENABLE, bit1=RESET
constexpr uint32_t kAuxData            = 0x034u; // bit0=READ, [15:8]=DATA, [23:16]=INDEX, bit31=INDEX_WRITE
constexpr uint32_t kAuxTransCtrl       = 0x038u; // bit8=I2C, bit9=GO, bit10=NO_SEND_STOP(MOT), bit11=NO_SEND_ADDR
constexpr uint32_t kAuxTimeoutCount    = 0x03cu; // 0xffff
constexpr uint32_t kAuxLimits          = 0x040u; // 0xffff
constexpr uint32_t kAuxStatus          = 0x044u;
constexpr uint32_t kAuxPhyIntClear     = 0x04cu; // 0x1f -> 0x9f -> 0x00
constexpr uint32_t kAuxPhyIntStatus    = 0x0bcu;

constexpr uint32_t kAuxCtrlEnable      = 1u << 0;
constexpr uint32_t kAuxCtrlReset       = 1u << 1;
constexpr uint32_t kAuxTransI2c        = 1u << 8;
constexpr uint32_t kAuxTransGo         = 1u << 9;
constexpr uint32_t kAuxTransNoStop     = 1u << 10;
constexpr uint32_t kAuxTransNoAddr     = 1u << 11;

static inline uint32_t buildDpAuxTransCtrl(bool native, bool read, bool noStop) {
    uint32_t v = kAuxTransGo;
    if (!native) {
        v |= kAuxTransI2c;
        if (noStop) v |= kAuxTransNoStop;
        if (!read) v |= kAuxTransNoAddr; // matches Qualcomm DP controller I2C-over-AUX write
    }
    return v;
}

// OPD2515 DT `qcom,aux-cfg0..9-settings` (`capture/live.dts` L37625-37634, verified in `ipc_drm_dp.txt`)
constexpr uint8_t kAuxCfgSettings[10] = {
    0x00u, 0x13u, 0xa4u, 0x00u, 0x0au,
    0x26u, 0x0au, 0x03u, 0xb7u, 0x03u,
};

// ---------------------------------------------------------------------------
// 2. WAS4783@0x42 Bit-Masked Arbitration (OPD2515 Project 0x6548 Polarity Flip)
// ---------------------------------------------------------------------------
// Register 0x04 (SW_ENABLE):
//   bit7      (0x80): DEV_EN (always 1)
//   bits[6:5] (0x60): DP AUX SBU1/SBU2 enable (DP-owned)
//   bits[4:3] (0x18): USB/FastChg D+/D- enable (USB/FastChg-owned)
// Register 0x05 (SW_SELECT):
//   bits[6:5] (0x60): DP AUX SBU polarity (DP-owned; OPD2515 0x6548 flips: Normal=0x60, Reverse=0x00)
//   bit7|4:3  (0x98): D+/D- route (FastChg-owned: USB=0x18, FastChg=0x80)
constexpr uint8_t kWasMaskDpSbu   = 0x60u;
constexpr uint8_t kWasMaskUsbChg  = 0x98u;
constexpr uint8_t kWasDevEn       = 0x80u;
constexpr uint8_t kWasSt1AuxA     = 0x1cu;
constexpr uint8_t kWasSt1AuxB     = 0x23u;

struct Was4783Plan {
    uint8_t breakEn;   // written first to 0x04 (ONLY clears SBU bits, never drops USB 0x18!)
    uint8_t targetSel; // written to 0x05
    uint8_t targetEn;  // written to 0x04
    bool    changed;
};

static inline Was4783Plan planWas4783DpAux(uint8_t cur04, uint8_t cur05,
                                           bool enable, bool reverseOrient) {
    Was4783Plan p = {};
    // OPD2515 (project 0x6548): msm_drm.ko `dp_aux_configure_typec_switch` flips event 1 <-> 2:
    //   Normal (CC1)  -> event=2 -> 0x05 bits[6:5] = 0x60, 0x04 bits[6:5] = 0x60
    //   Reverse (CC2) -> event=1 -> 0x05 bits[6:5] = 0x00, 0x04 bits[6:5] = 0x60
    //   Disable       -> event=3 -> 0x05 bits[6:5] = 0x00, 0x04 bits[6:5] = 0x00
    const uint8_t sbuSel = (enable && !reverseOrient) ? 0x60u : 0x00u;
    const uint8_t sbuEn  = enable ? 0x60u : 0x00u;
    p.breakEn   = static_cast<uint8_t>((cur04 & ~kWasMaskDpSbu) | kWasDevEn);
    p.targetSel = static_cast<uint8_t>((cur05 & ~kWasMaskDpSbu) | sbuSel);
    p.targetEn  = static_cast<uint8_t>((cur04 & ~kWasMaskDpSbu) | kWasDevEn | sbuEn);
    p.changed   = (p.targetEn != cur04) || (p.targetSel != cur05);
    return p;
}

static inline void planWas4783FastChg(uint8_t cur04, uint8_t cur05, bool toFastChg,
                                      uint8_t *out04, uint8_t *out05) {
    const uint8_t usbSel = toFastChg ? 0x80u : 0x18u;
    if (out05) *out05 = static_cast<uint8_t>((cur05 & ~kWasMaskUsbChg) | usbSel);
    if (out04) *out04 = static_cast<uint8_t>((cur04 & ~kWasMaskUsbChg) | 0x98u);
}

static inline bool isWas4783AuxStatusValid(uint8_t reg07) {
    return (reg07 == kWasSt1AuxA) || (reg07 == kWasSt1AuxB);
}

// ---------------------------------------------------------------------------
// 3. QMP Combo PHY `usb3_dp_com` Coexistence Planner
// ---------------------------------------------------------------------------
struct QmpComPlan {
    bool    needComReset; // ONLY true when DP-only 4-lane and USB3 Host is NOT active
    uint32_t modeCtrl;    // +0x00: 0x02 (DP-only 4L) or 0x03 (USB3+DP 2L combo)
    uint32_t typecCtrl;   // +0x10: 0x02 (Normal) or 0x03 (Reverse)
    uint32_t resetOvrdMaskClear; // bits to clear in +0x1c (never touch USB3 bits [3:2] in combo!)
};

static inline QmpComPlan planQmpComForDp(uint32_t curModeCtrl, bool comboTwoLane,
                                         bool reverseOrient, bool usb3HostActive) {
    QmpComPlan p = {};
    p.typecCtrl = reverseOrient ? 0x03u : 0x02u;
    if (comboTwoLane || usb3HostActive) {
        p.needComReset       = false;
        p.modeCtrl           = (curModeCtrl & 0x03u) | 0x02u; // preserves USB3 bit0 -> 0x03
        if ((p.modeCtrl & 0x01u) == 0u && comboTwoLane) p.modeCtrl = 0x03u;
        p.resetOvrdMaskClear = 0x03u; // clear DP_OVRD|DP_RST only; preserve USB3 bits [3:2]
    } else {
        p.needComReset       = true;
        p.modeCtrl           = 0x02u;
        p.resetOvrdMaskClear = 0x03u;
    }
    return p;
}

// ---------------------------------------------------------------------------
// 4. 3nm DP PLL 4-Rate Table & OPD2515 Voltage Swing / Pre-Emphasis Tables
// ---------------------------------------------------------------------------
enum DpLinkRate : uint8_t {
    kRateRbr  = 0x06u, // 1.62 Gbps (162000 kHz symbol)
    kRateHbr  = 0x0au, // 2.70 Gbps (270000 kHz)
    kRateHbr2 = 0x14u, // 5.40 Gbps (540000 kHz)
    kRateHbr3 = 0x1eu, // 8.10 Gbps (810000 kHz)
};

struct DpPllRateCfg {
    uint8_t  bwCode;
    uint32_t linkKhz;
    uint32_t vcoDivKhz;
    uint8_t  hsclkSel1;   // SERDES +0x3c
    uint8_t  decStart;    // SERDES +0x88
    uint8_t  frac1;       // SERDES +0x90
    uint8_t  frac2;       // SERDES +0x94
    uint8_t  frac3;       // SERDES +0x98
    uint8_t  lockCmp1;    // SERDES +0x80
    uint8_t  lockCmp2;    // SERDES +0x84
    uint8_t  lockCmpEn;   // SERDES +0x120
    uint8_t  vcocal1;     // SERDES +0x58
    uint8_t  vcocal2;     // SERDES +0x5c
    uint8_t  phyVcoDiv;   // DP_PHY +0x70
    uint8_t  nvidMult;    // 1 (RBR/HBR), 2 (HBR2), 3 (HBR3)
};

// Verified from msm_drm.ko `.rodata+0xa8ea8` + live HBR3 `ipc_drm_dp.txt`
constexpr DpPllRateCfg kDpPllRates[4] = {
    { kRateRbr,  162000u,  810000u, 0x05u, 0x34u, 0x00u, 0xc0u, 0x0bu, 0x37u, 0x04u, 0x04u, 0x71u, 0x0cu, 0x01u, 1u },
    { kRateHbr,  270000u, 1350000u, 0x03u, 0x34u, 0x00u, 0xc0u, 0x0bu, 0x07u, 0x07u, 0x08u, 0x71u, 0x0cu, 0x01u, 1u },
    { kRateHbr2, 540000u, 1350000u, 0x01u, 0x46u, 0x00u, 0x00u, 0x05u, 0x0fu, 0x0eu, 0x08u, 0x97u, 0x10u, 0x02u, 2u },
    { kRateHbr3, 810000u, 1350000u, 0x00u, 0x34u, 0x00u, 0xc0u, 0x0bu, 0x17u, 0x15u, 0x08u, 0x71u, 0x0cu, 0x00u, 3u },
};

struct RegVal8 {
    uint16_t off;
    uint8_t  val;
};

// Builds the exact `usb3_dp_com` (+0x0000) MMIO write sequence (`dp_catalog_ctrl_usb_reset` in
// `msm/dp/dp_catalog.c` for 4-lane DP-only; `phy-qcom-qmp-combo.c` coexistence for 2-lane combo).
// CRITICAL: asserting `USB3_DP_COM_SW_RESET` (+0x04 = 0x01) resets `USB3_DP_COM_POWER_DOWN_CTRL`
// (+0x08) and `USB3_DP_COM_PHY_MODE_CTRL` (+0x00) inside the COM block, so `POWER_DOWN_CTRL = 0x01`
// and `PHY_MODE_CTRL = 0x02` MUST be written AFTER `SW_RESET = 0x00` (before clearing `RESET_OVRD`),
// otherwise the QMP SuperSpeed Type-C crossbar stays powered down on 4-lane DP monitors.
static inline uint32_t buildQmpComInitSeq(const QmpComPlan &cplan, uint32_t curOvrd,
                                          RegVal8 outSeq[10]) {
    if (!outSeq) return 0u;
    uint32_t n = 0u;
    if (cplan.needComReset) {
        outSeq[n++] = { static_cast<uint16_t>(kComResetOvrdCtrl), 0x0au };
        outSeq[n++] = { static_cast<uint16_t>(kComPhyModeCtrl),   static_cast<uint8_t>(cplan.modeCtrl & 0xffu) };
        outSeq[n++] = { static_cast<uint16_t>(kComSwReset),       0x01u };
        outSeq[n++] = { static_cast<uint16_t>(kComTypecCtrl),     static_cast<uint8_t>(cplan.typecCtrl & 0xffu) };
        outSeq[n++] = { static_cast<uint16_t>(kComSwiCtrl),       0x00u };
        outSeq[n++] = { static_cast<uint16_t>(kComSwReset),       0x00u };
        outSeq[n++] = { static_cast<uint16_t>(kComPwrDownCtrl),   0x01u };
        outSeq[n++] = { static_cast<uint16_t>(kComPhyModeCtrl),   static_cast<uint8_t>(cplan.modeCtrl & 0xffu) };
        outSeq[n++] = { static_cast<uint16_t>(kComResetOvrdCtrl), 0x00u };
    } else {
        outSeq[n++] = { static_cast<uint16_t>(kComPwrDownCtrl),   0x01u };
        outSeq[n++] = { static_cast<uint16_t>(kComTypecCtrl),     static_cast<uint8_t>(cplan.typecCtrl & 0xffu) };
        outSeq[n++] = { static_cast<uint16_t>(kComPhyModeCtrl),   static_cast<uint8_t>(cplan.modeCtrl & 0xffu) };
        outSeq[n++] = { static_cast<uint16_t>(kComResetOvrdCtrl),
                        static_cast<uint8_t>((curOvrd & ~cplan.resetOvrdMaskClear) & 0xffu) };
    }
    return n;
}

// QMP 3nm/v6 DP SERDES COM common table (`qmp_v6_n4_dp_serdes_tbl`, verified on SM8845P / SM8850)
constexpr RegVal8 kSerdesComCommon[22] = {
    { 0x17cu, 0x15u }, { 0x110u, 0x3bu }, { 0x0e4u, 0x02u }, { 0x0e0u, 0x0cu },
    { 0x0e8u, 0x06u }, { 0x164u, 0x30u }, { 0x0f4u, 0x07u }, { 0x078u, 0x36u },
    { 0x074u, 0x16u }, { 0x070u, 0x06u }, { 0x088u, 0x34u }, { 0x090u, 0x00u },
    { 0x094u, 0xc0u }, { 0x174u, 0x12u }, { 0x0a0u, 0x3fu }, { 0x0a4u, 0x00u },
    { 0x140u, 0x00u }, { 0x0bcu, 0x0au }, { 0x07cu, 0x14u }, { 0x13cu, 0x00u },
    { 0x0dcu, 0x17u }, { 0x170u, 0x0fu },
};

// QMP DP TX0/TX1 init table (`qmp_v6_dp_tx_tbl`)
constexpr RegVal8 kDpTxInitTbl[11] = {
    { 0x0c8u, 0x40u }, { 0x020u, 0x30u }, { 0x02cu, 0x3bu }, { 0x008u, 0x0fu },
    { 0x01cu, 0x03u }, { 0x0c0u, 0x0fu }, { 0x060u, 0x00u }, { 0x0c4u, 0x00u },
    { 0x03cu, 0x0cu }, { 0x040u, 0x0cu }, { 0x024u, 0x04u },
};

static inline int findDpPllRateIndex(uint8_t bwCode) {
    for (int i = 0; i < 4; ++i) {
        if (kDpPllRates[i].bwCode == bwCode) return i;
    }
    return -1;
}

static inline const DpPllRateCfg *findDpPllRate(uint8_t bwCode) {
    const int idx = findDpPllRateIndex(bwCode);
    return (idx >= 0) ? &kDpPllRates[idx] : nullptr;
}

static inline void dpTxLaneBiasAndDrvr(uint8_t lanes, bool reverseOrient,
                                       uint8_t *b0, uint8_t *b1,
                                       uint8_t *d0, uint8_t *d1) {
    if (b0) *b0 = (lanes >= 4u) ? 0x3fu : (reverseOrient ? ((lanes == 2u) ? 0x3fu : 0x3eu) : 0x15u);
    if (b1) *b1 = (lanes >= 4u) ? 0x3fu : (reverseOrient ? 0x15u : ((lanes == 2u) ? 0x3fu : 0x3eu));
    if (d0) *d0 = (lanes == 1u) ? (reverseOrient ? 0x13u : 0x10u) : 0x10u;
    if (d1) *d1 = (lanes == 1u) ? (reverseOrient ? 0x10u : 0x13u) : 0x10u;
}

// OPD2515 DT swing & pre-emphasis tables (`capture/live.dts` L37610-37613, index = (swing<<2)|pre)
constexpr uint8_t kSwingLow[16]  = { 0x27u,0x2fu,0x36u,0x3fu, 0x31u,0x3eu,0x3fu,0xffu, 0x38u,0x3fu,0xffu,0xffu, 0x3fu,0xffu,0xffu,0xffu };
constexpr uint8_t kPreLow[16]    = { 0x20u,0x2du,0x34u,0x3au, 0x20u,0x2eu,0x35u,0xffu, 0x22u,0x2eu,0xffu,0xffu, 0x22u,0xffu,0xffu,0xffu };
constexpr uint8_t kSwingHigh[16] = { 0x22u,0x32u,0x36u,0x3au, 0x29u,0x39u,0x3fu,0xffu, 0x30u,0x3fu,0xffu,0xffu, 0x3fu,0xffu,0xffu,0xffu };
constexpr uint8_t kPreHigh[16]   = { 0x20u,0x2cu,0x35u,0x3bu, 0x22u,0x2eu,0x36u,0xffu, 0x22u,0x31u,0xffu,0xffu, 0x24u,0xffu,0xffu,0xffu };

static inline bool lookupTxSwingPre(uint8_t bwCode, uint8_t swing, uint8_t pre,
                                    uint8_t *outVx, uint8_t *outPx) {
    if (swing > 3u || pre > 3u) return false;
    const bool high = (bwCode >= kRateHbr2);
    const uint8_t idx = static_cast<uint8_t>((swing << 2) | pre);
    const uint8_t v = high ? kSwingHigh[idx] : kSwingLow[idx];
    const uint8_t p = high ? kPreHigh[idx]   : kPreLow[idx];
    if (v == 0xffu || p == 0xffu) return false;
    if (outVx) *outVx = static_cast<uint8_t>(v | 0x20u);
    if (outPx) *outPx = static_cast<uint8_t>(p | 0x20u);
    return true;
}

// DP_PHY_PD_CTL (+0x18) & DP_PHY_MODE (+0x1c) verified in `ipc_drm_dp.txt` + `msm_drm.ko`
static inline uint8_t dpPhyPdCtl(uint8_t lanes, bool reverseOrient) {
    if (lanes >= 4u) return 0x7du;
    return reverseOrient ? 0x6du : 0x75u;
}

static inline uint8_t dpPhyModeReg(bool reverseOrient) {
    return reverseOrient ? 0x4cu : 0x5cu;
}

static inline uint8_t dpPhySpare0(uint8_t lanes, bool reverseOrient) {
    return static_cast<uint8_t>((reverseOrient ? 0x20u : 0x10u) | (lanes & 0x0fu));
}

// ---------------------------------------------------------------------------
// 5. DP AUX Packet Framing (Native DPCD & I2C-over-AUX)
// ---------------------------------------------------------------------------
constexpr uint8_t kAuxNativeWrite = 0x08u;
constexpr uint8_t kAuxNativeRead  = 0x09u;
constexpr uint8_t kAuxI2cWrite    = 0x00u;
constexpr uint8_t kAuxI2cRead     = 0x01u;
constexpr uint8_t kAuxI2cMot      = 0x04u;

constexpr uint8_t kAuxReplyAck    = 0x00u;
constexpr uint8_t kAuxReplyNack   = 0x01u;
constexpr uint8_t kAuxReplyDefer  = 0x02u;

// Builds a 3..20 byte AUX wire request packet:
//   hdr[0] = (cmd << 4) | ((addr >> 16) & 0x0f)
//   hdr[1] = (addr >> 8) & 0xff
//   hdr[2] = addr & 0xff
//   hdr[3] = (len - 1)   [only when len > 0; address-only MOT=0 stop has 3 bytes]
//   hdr[4..] = payload   [for write when len > 0]
static inline uint32_t buildAuxRequest(uint8_t cmd, uint32_t addr,
                                       const uint8_t *txData, uint32_t len,
                                       uint8_t out[20]) {
    if (!out || len > 16u) return 0u;
    out[0] = static_cast<uint8_t>(((cmd & 0x0fu) << 4) | ((addr >> 16) & 0x0fu));
    out[1] = static_cast<uint8_t>((addr >> 8) & 0xffu);
    out[2] = static_cast<uint8_t>(addr & 0xffu);
    if (len == 0u) return 3u;
    out[3] = static_cast<uint8_t>(len - 1u);
    const bool isWrite = (cmd == kAuxNativeWrite) || ((cmd & 0x03u) == kAuxI2cWrite);
    if (isWrite) {
        if (!txData) return 0u;
        for (uint32_t i = 0; i < len; ++i) out[4u + i] = txData[i];
        return 4u + len;
    }
    return 4u;
}

static inline uint8_t decodeAuxReplyCmd(uint8_t replyByte, bool isI2c) {
    // Reply header byte: bits[7:4] = reply status:
    //   Native: [5:4] = 0=ACK, 1=NACK, 2=DEFER
    //   I2C:    [7:6] = 0=I2C_ACK, 1=I2C_NACK, 2=I2C_DEFER; if native [5:4] != 0 that takes precedence
    const uint8_t nat = (replyByte >> 4) & 0x03u;
    if (nat != 0u) return nat;
    if (isI2c) return (replyByte >> 6) & 0x03u;
    return kAuxReplyAck;
}

// ---------------------------------------------------------------------------
// 6. DPCD & EDID 1.4 / CTA-861 Parser
// ---------------------------------------------------------------------------
struct DpcdCaps {
    bool     valid;
    uint8_t  rev;            // 0x11=1.1, 0x12=1.2, 0x14=1.4
    uint8_t  maxBwCode;      // 0x06/0x0a/0x14/0x1e
    uint8_t  maxLanes;       // 1, 2, 4
    bool     enhancedFrame;
    bool     tps3Supported;
    bool     tps4Supported;
    bool     downspread;
    bool     extCapsPresent;
    uint8_t  raw[16];
};

static inline DpcdCaps parseDpcdCaps(const uint8_t raw[16]) {
    DpcdCaps c = {};
    if (!raw) return c;
    for (int i = 0; i < 16; ++i) c.raw[i] = raw[i];
    const uint8_t rev   = raw[0];
    const uint8_t bw    = raw[1];
    const uint8_t lanes = raw[2] & 0x1fu;
    if (rev < 0x10u || rev > 0x20u || bw == 0u || (lanes != 1u && lanes != 2u && lanes != 4u)) {
        return c;
    }
    c.valid          = true;
    c.rev            = rev;
    c.maxBwCode      = bw;
    c.maxLanes       = lanes;
    c.enhancedFrame  = (raw[2] & 0x80u) != 0u;
    c.tps3Supported  = (raw[2] & 0x40u) != 0u;
    c.tps4Supported  = (raw[3] & 0x80u) != 0u;
    c.downspread     = (raw[3] & 0x01u) != 0u;
    c.extCapsPresent = (raw[14] & 0x80u) != 0u;
    return c;
}

// Merge Extended Receiver Capability Field (`0x02200..0x0220F`) into base DPCD (`0x00000..0x0000F`)
// per VESA DP v1.4a §2.9.3.2 & Linux `drm_dp_read_dpcd_caps()`:
//   - Only adopt `ext` when `ext.valid` and `ext.rev >= base.rev`.
//   - Byte 14 at `0x0220E` is `EXTENDED_DPRX_SLEEP_WAKE_TIMEOUT_REQUEST` (or reserved 0 in DP 1.3),
//     NOT `TRAINING_AUX_RD_INTERVAL` (`0x0000E`), so base `raw[14]` and `extCapsPresent` MUST be preserved.
static inline DpcdCaps mergeDpcdExtCaps(const DpcdCaps &base, const DpcdCaps &ext) {
    if (!ext.valid || (base.valid && ext.rev < base.rev)) return base;
    DpcdCaps out = ext;
    out.raw[14] = base.raw[14];
    out.extCapsPresent = base.extCapsPresent;
    return out;
}

constexpr uint32_t kMaxParsedModes = 32u;
constexpr uint32_t kMaxEdidBlocks  = 4u;
constexpr uint32_t kMaxEdidBytes   = kMaxEdidBlocks * 128u;

struct DpTimingMode {
    uint32_t pclkKhz;
    uint32_t vrefreshMhz;
    uint16_t hdisplay, hfp, hsync, hbp;
    uint16_t vdisplay, vfp, vsync, vbp;
    uint8_t  hsyncNeg, vsyncNeg, preferred, interlaced;
};

struct EdidSummary {
    bool     valid;
    uint8_t  extCount;
    bool     extValid;
    bool     placeholder;
    char     mfg[4];       // 3-letter PNP ID + NUL
    uint16_t productCode;
    uint16_t widthMm;
    uint16_t heightMm;
    char     name[16];     // Monitor name descriptor (0xfc)
    bool     basicAudio;   // CTA-861 byte 3 bit 6
    uint16_t rangeVmin, rangeVmax, rangeHminKhz, rangeHmaxKhz;
    uint32_t rangePclkKhz;
    uint32_t modeCount;
    DpTimingMode modes[kMaxParsedModes];
};

// Built-in VESA DMT & CTA-861 VIC timings for standard/established timings and CTA SVDs
struct BuiltinTiming {
    uint16_t w, h, htot, vtot, hfp;
    uint8_t  hsw, vfp, vsw, flags, vic; // flags: bit0=hneg, bit1=vneg
    uint32_t pclkKhz;
};

constexpr BuiltinTiming kBuiltinTimings[] = {
    {  640,  480,  800,  525,  16,  96, 10,  2, 3,  1,  25175u },
    {  640,  480,  840,  500,  16,  64,  1,  3, 3,  0,  31500u }, // 75 Hz DMT
    {  720,  400,  900,  449,  18, 108, 12,  2, 1,  0,  28322u },
    {  720,  480,  858,  525,  16,  62,  9,  6, 3,  2,  27000u },
    {  720,  576,  864,  625,  12,  64,  5,  5, 3, 17,  27000u },
    {  800,  600, 1056,  628,  40, 128,  1,  4, 0,  0,  40000u },
    {  800,  600, 1056,  625,  16,  80,  1,  3, 0,  0,  49500u }, // 75 Hz DMT
    { 1024,  768, 1344,  806,  24, 136,  3,  6, 3,  0,  65000u },
    { 1024,  768, 1312,  800,  16,  96,  1,  3, 0,  0,  78750u }, // 75 Hz DMT
    { 1152,  864, 1600,  900,  64, 128,  1,  3, 0,  0, 108000u }, // 75 Hz DMT
    { 1280,  720, 1650,  750, 110,  40,  5,  5, 0,  4,  74250u },
    { 1280,  720, 1980,  750, 440,  40,  5,  5, 0, 19,  74250u },
    { 1280,  800, 1680,  831,  72, 128,  3,  6, 1,  0,  83500u },
    { 1280, 1024, 1688, 1066,  48, 112,  1,  3, 0,  0, 108000u },
    { 1280, 1024, 1688, 1066,  16, 144,  1,  3, 0,  0, 135000u }, // 75 Hz DMT
    { 1360,  768, 1792,  795,  64, 112,  3,  6, 0,  0,  85500u },
    { 1366,  768, 1792,  798,  70, 143,  3,  3, 0,  0,  85500u },
    { 1440,  900, 1904,  934,  80, 152,  3,  6, 1,  0, 106500u },
    { 1600,  900, 1800, 1000,  24,  80,  1,  3, 0,  0, 108000u },
    { 1680, 1050, 2240, 1089, 104, 176,  3,  6, 1,  0, 146250u },
    { 1920, 1080, 2200, 1125,  88,  44,  4,  5, 0, 16, 148500u },
    { 1920, 1080, 2640, 1125, 528,  44,  4,  5, 0, 31, 148500u },
    { 1920, 1080, 2200, 1125,  88,  44,  4,  5, 0, 34,  74250u },
    { 1920, 1080, 2080, 1119,  48,  32,  3,  5, 2,  0, 174500u }, // 75 Hz CVT-RB
    { 1920, 1080, 2200, 1125,  88,  44,  4,  5, 0, 63, 297000u }, // 120 Hz VIC 63
    { 1920, 1080, 2080, 1144,  48,  32,  3,  5, 2,  0, 342500u }, // 144 Hz CVT-RB
    { 1920, 1200, 2080, 1235,  48,  32,  3,  6, 2,  0, 154000u },
    { 2560, 1080, 3000, 1100, 248,  44,  4,  5, 0, 90, 198000u }, // 2560x1080@60 VIC 90
    { 2560, 1080, 2970, 1250, 218,  44,  4,  5, 0, 91, 371250u }, // 2560x1080@100 VIC 91
    { 2560, 1080, 3300, 1250, 548,  44,  4,  5, 0, 92, 495000u }, // 2560x1080@120 VIC 92
    { 2560, 1440, 2720, 1481,  48,  32,  3,  5, 2,  0, 241500u },
    { 2560, 1440, 2720, 1491,  48,  32,  3,  5, 2,  0, 304250u }, // 75 Hz CVT-RB
    { 2560, 1440, 2720, 1525,  48,  32,  3,  5, 2,  0, 497750u }, // 120 Hz CVT-RB
    { 2560, 1440, 2640, 1539,   8,  32, 25,  8, 2,  0, 585000u }, // 144 Hz CVT-RBv2
    { 3840, 2160, 5500, 2250,1276,  88,  8, 10, 0, 93, 297000u }, // 4K24 VIC 93
    { 3840, 2160, 5280, 2250,1056,  88,  8, 10, 0, 94, 297000u }, // 4K25 VIC 94
    { 3840, 2160, 4400, 2250, 176,  88,  8, 10, 0, 95, 297000u },
    { 3840, 2160, 5280, 2250,1056,  88,  8, 10, 0, 96, 594000u }, // 4K50 VIC 96
    { 3840, 2160, 4400, 2250, 176,  88,  8, 10, 0, 97, 594000u }, // 4K60 VIC 97
};

static inline void appendEdidModeUnique(EdidSummary *s, const DpTimingMode &m);

static inline void appendBuiltinTiming(EdidSummary *s, const BuiltinTiming &b) {
    DpTimingMode m = {};
    const uint64_t denom = static_cast<uint64_t>(b.htot) * static_cast<uint64_t>(b.vtot);
    m.pclkKhz     = b.pclkKhz;
    m.vrefreshMhz = denom ? static_cast<uint32_t>((static_cast<uint64_t>(b.pclkKhz) * 1000000ULL + denom / 2ULL) / denom) : 0u;
    m.hdisplay    = b.w;
    m.hfp         = b.hfp;
    m.hsync       = b.hsw;
    m.hbp         = static_cast<uint16_t>(b.htot - b.w - b.hfp - b.hsw);
    m.vdisplay    = b.h;
    m.vfp         = b.vfp;
    m.vsync       = b.vsw;
    m.vbp         = static_cast<uint16_t>(b.vtot - b.h - b.vfp - b.vsw);
    m.hsyncNeg    = (b.flags & 1u) ? 1u : 0u;
    m.vsyncNeg    = (b.flags & 2u) ? 1u : 0u;
    appendEdidModeUnique(s, m);
}

static inline void findAndAppendBuiltin(EdidSummary *s, uint32_t w, uint32_t h, uint32_t hz, uint32_t vic) {
    const uint32_t tv = (vic == 3u) ? 2u : (vic == 18u) ? 17u :
                        (vic >= 103u && vic <= 107u) ? (vic - 10u) : vic;
    for (size_t i = 0; i < sizeof(kBuiltinTimings) / sizeof(kBuiltinTimings[0]); ++i) {
        const BuiltinTiming &b = kBuiltinTimings[i];
        const uint32_t r = static_cast<uint32_t>((static_cast<uint64_t>(b.pclkKhz) * 1000ULL +
                            static_cast<uint64_t>(b.htot) * b.vtot / 2ULL) /
                           (static_cast<uint64_t>(b.htot) * b.vtot));
        if (vic ? (b.vic == tv) : (b.w == w && b.h == h && r + 1u >= hz && r <= hz + 1u)) {
            appendBuiltinTiming(s, b);
            return;
        }
    }
}

static inline void parseStdTimingPair(EdidSummary *s, uint8_t a, uint8_t b) {
    if (a <= 1u) return;
    const uint32_t w = (static_cast<uint32_t>(a) + 31u) * 8u;
    const uint32_t ar = (b >> 6) & 3u;
    const uint32_t h = (ar == 0u) ? (w * 10u / 16u) : (ar == 1u) ? (w * 3u / 4u) :
                       (ar == 2u) ? (w * 4u / 5u)   : (w * 9u / 16u);
    findAndAppendBuiltin(s, w, h, (b & 0x3fu) + 60u, 0u);
}

static inline bool edidBlockChecksumOk(const uint8_t blk[128]) {
    uint8_t sum = 0u;
    for (int i = 0; i < 128; ++i) sum = static_cast<uint8_t>(sum + blk[i]);
    return sum == 0u;
}

// Robust AUX I2C-over-AUX EDID block reader contract (shared by Opd2515Dp.cpp and host tests).
// Fast path: legacy MOT chained read (zero extra latency/AUX traffic for normal DP sinks).
// Fallback: DP->HDMI bridge chips (e.g. AG9311) may still be loading the sink EDID when S1
// starts and/or may not implement MOT chained reads. Issue an explicit offset write plus a
// STOP-terminated 16-byte read per segment, validate content, and retry with a bounded delay.
constexpr uint32_t kEdidBlockAttempts = 6u;
constexpr uint32_t kEdidBlockRetryMs  = 50u;

struct EdidBlockIo {
    void *ctx;
    bool (*writeOffset)(void *ctx, uint8_t off, bool noStop, uint32_t tries);
    bool (*read16)(void *ctx, uint8_t *dst, bool noStop, uint32_t tries);
    // Called between segmented retry attempts. Returns false to abort (e.g. HPD lost).
    bool (*delayMs)(void *ctx, uint32_t ms);
};

struct EdidBlockStats {
    uint32_t motAttempts;
    uint32_t segAttempts;
    uint32_t segRetries;
};

static inline bool edidBlockContentOk(const uint8_t *blk, bool checkHeader) {
    static constexpr uint8_t kHdr[8] = { 0x00u, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0x00u };
    if (checkHeader) {
        for (int i = 0; i < 8; ++i) {
            if (blk[i] != kHdr[i]) return false;
        }
        return edidBlockChecksumOk(blk);
    }
    // Extension block (block 1+): reject an all-0x00 readback (common "bridge not ready"
    // response with checksum 0) and a repeated Base Block (STOP on repeated-start DP sinks
    // resets the I2C offset to 0x00; its checksum is also 0). Valid extension blocks carry
    // a non-zero tag byte (CTA-861 0x02, VTB-EXT 0x10, DisplayID 0x70, Block Map 0xF0, ...).
    bool allZero = true;
    for (int i = 0; i < 128; ++i) {
        if (blk[i] != 0x00u) { allZero = false; break; }
    }
    if (allZero) return false;
    if (blk[0] == 0x00u) return false;
    bool baseHeader = true;
    for (int i = 0; i < 8; ++i) {
        if (blk[i] != kHdr[i]) { baseHeader = false; break; }
    }
    if (baseHeader) return false;
    return edidBlockChecksumOk(blk);
}

static inline bool readEdidBlockLegacyMot(const EdidBlockIo &io, uint8_t offBase,
                                          uint8_t *dst, bool checkHeader) {
    if (!io.writeOffset || !io.read16 || !dst) return false;
    if (!io.writeOffset(io.ctx, offBase, true, 8u)) return false;
    bool ok = true;
    for (uint32_t seg = 0u; ok && seg < 8u; ++seg) {
        if (!io.read16(io.ctx, dst + seg * 16u, seg < 7u, 8u)) ok = false;
    }
    return ok && edidBlockContentOk(dst, checkHeader);
}

static inline bool readEdidBlockSegmented(const EdidBlockIo &io, uint8_t offBase,
                                          uint8_t *dst, bool checkHeader,
                                          EdidBlockStats *stats = nullptr,
                                          uint32_t maxAttempts = kEdidBlockAttempts,
                                          uint32_t retryDelayMs = kEdidBlockRetryMs,
                                          bool *outAborted = nullptr) {
    if (outAborted) *outAborted = false;
    if (!io.writeOffset || !io.read16 || !dst) return false;
    for (uint32_t attempt = 0u; attempt < maxAttempts; ++attempt) {
        if (stats) stats->segAttempts++;
        bool ok = true;
        for (uint32_t seg = 0u; seg < 8u && ok; ++seg) {
            const uint8_t off = static_cast<uint8_t>(offBase + seg * 16u);
            if (!io.writeOffset(io.ctx, off, false, 8u)) ok = false;
            else if (!io.read16(io.ctx, dst + seg * 16u, false, 8u)) ok = false;
        }
        if (ok && edidBlockContentOk(dst, checkHeader)) return true;
        if (io.delayMs && retryDelayMs != 0u && attempt + 1u < maxAttempts) {
            if (stats) stats->segRetries++;
            if (!io.delayMs(io.ctx, retryDelayMs)) {
                if (outAborted) *outAborted = true;
                return false; // aborted (e.g. HPD lost)
            }
        }
    }
    return false;
}

static inline bool readEdidBlockRobust(const EdidBlockIo &io, uint8_t offBase,
                                       uint8_t *dst, bool checkHeader,
                                       EdidBlockStats *stats = nullptr,
                                       bool *outAborted = nullptr) {
    if (outAborted) *outAborted = false;
    if (stats) stats->motAttempts++;
    if (readEdidBlockLegacyMot(io, offBase, dst, checkHeader)) return true;
    return readEdidBlockSegmented(io, offBase, dst, checkHeader, stats,
                                  kEdidBlockAttempts, kEdidBlockRetryMs, outAborted);
}

static inline bool edidBlocksEqual(const uint8_t a[128], const uint8_t b[128]) {
    for (uint32_t i = 0u; i < 128u; ++i) {
        if (a[i] != b[i]) return false;
    }
    return true;
}

// VESA E-DDC §4.1 Segment Pointer (`0x30`) reader for EDID blocks 2..3 (`seg = 1`):
//   - I2C STOP resets the sink's Segment Pointer back to `0x00`, so `writeSegment(seg)` MUST
//     keep `MOT=1` (`noStop = true`) across `0x30(seg) -> 0x50(offset) -> 0x50(read)`.
//   - Also rejects duplicate wraparound (`blkDst == segment-0 block`) when a non-E-DDC adapter
//     ignores I2C `0x30` and returns Block 0 or Block 1 again.
static inline bool readEdidSegmentBlockRobust(
    const EdidBlockIo &io,
    bool (*writeSegment)(void *ctx, uint8_t seg, bool noStop, uint32_t tries),
    uint8_t seg, uint8_t offBase, const uint8_t *seg0PairBlk,
    uint8_t *dst, bool *outAborted = nullptr, EdidBlockStats *stats = nullptr) {
    if (outAborted) *outAborted = false;
    if (!writeSegment || !io.writeOffset || !io.read16 || !dst || seg == 0u) return false;

    if (stats) stats->motAttempts++;
    if (writeSegment(io.ctx, seg, true, 4u) && io.writeOffset(io.ctx, offBase, true, 8u)) {
        bool ok = true;
        for (uint32_t s = 0u; ok && s < 8u; ++s) {
            if (!io.read16(io.ctx, dst + s * 16u, s < 7u, 8u)) ok = false;
        }
        if (ok && edidBlockContentOk(dst, false) &&
            (!seg0PairBlk || !edidBlocksEqual(dst, seg0PairBlk))) {
            return true;
        }
    }

    constexpr uint32_t kExtSegAttempts = 2u;
    for (uint32_t attempt = 0u; attempt < kExtSegAttempts; ++attempt) {
        if (stats) stats->segAttempts++;
        bool ok = true;
        for (uint32_t s = 0u; s < 8u && ok; ++s) {
            const uint8_t off = static_cast<uint8_t>(offBase + s * 16u);
            if (!writeSegment(io.ctx, seg, true, 4u)) ok = false;
            else if (!io.writeOffset(io.ctx, off, true, 8u)) ok = false;
            else if (!io.read16(io.ctx, dst + s * 16u, false, 8u)) ok = false;
        }
        if (ok && edidBlockContentOk(dst, false) &&
            (!seg0PairBlk || !edidBlocksEqual(dst, seg0PairBlk))) {
            return true;
        }
        if (io.delayMs && attempt + 1u < kExtSegAttempts) {
            if (stats) stats->segRetries++;
            if (!io.delayMs(io.ctx, kEdidBlockRetryMs)) {
                if (outAborted) *outAborted = true;
                return false;
            }
        }
    }
    return false;
}

// Reads Base Block 0 + up to 3 contiguous extension blocks (up to 512 B).
// Partial extension failure on blocks 1..3 preserves already-validated leading blocks unless
// `delayMs` reported an HPD/sleep abort (`aborted == true`), in which case `0` is returned.
static inline uint32_t readEdidAllBlocksRobust(
    const EdidBlockIo &io,
    bool (*writeSegment)(void *ctx, uint8_t seg, bool noStop, uint32_t tries),
    uint8_t dst[kMaxEdidBytes], EdidBlockStats *stats = nullptr,
    uint32_t *outSegmentFails = nullptr) {
    if (!dst) return 0u;
    if (!readEdidBlockRobust(io, 0x00u, dst, true, stats)) return 0u;
    uint32_t totalLen = 128u;
    uint32_t wantExt  = dst[126];
    if (wantExt > kMaxEdidBlocks - 1u) wantExt = kMaxEdidBlocks - 1u;
    if (wantExt >= 1u) {
        bool aborted1 = false;
        if (!readEdidBlockRobust(io, 0x80u, dst + 128u, false, stats, &aborted1)) {
            return aborted1 ? 0u : totalLen;
        }
        totalLen = 256u;
    }
    for (uint32_t blk = 2u; blk <= wantExt && writeSegment != nullptr; ++blk) {
        const uint8_t seg     = static_cast<uint8_t>(blk >> 1);
        const uint8_t offBase = (blk & 1u) ? 0x80u : 0x00u;
        const uint8_t *seg0Pair = dst + ((blk & 1u) * 128u);
        bool aborted = false;
        if (!readEdidSegmentBlockRobust(io, writeSegment, seg, offBase, seg0Pair,
                                        dst + blk * 128u, &aborted, stats)) {
            if (!aborted && outSegmentFails) (*outSegmentFails)++;
            return aborted ? 0u : totalLen;
        }
        totalLen += 128u;
    }
    return totalLen;
}

// Sanitizes a 128..512 byte EDID buffer for publication to macOS IOKit (`NativeDisplayEDID`):
// ensures `dst[126]` (`extCount`) and `dst[127]` (Block 0 checksum) strictly match the exact
// number of contiguous valid extension blocks present in `dst`, so `CoreDisplay` never rejects
// a partial multi-extension EDID (e.g. `edid[126]==2` when only 256 B were readable).
static inline uint32_t sanitizePublishedEdid(const uint8_t *src, uint32_t srcLen,
                                             uint8_t dst[kMaxEdidBytes]) {
    if (!src || !dst || srcLen < 128u || !edidBlockContentOk(src, true)) return 0u;
    for (uint32_t i = 0u; i < 128u; ++i) dst[i] = src[i];
    uint32_t availExt = (srcLen / 128u) - 1u;
    if (availExt > kMaxEdidBlocks - 1u) availExt = kMaxEdidBlocks - 1u;
    const uint32_t declExt  = src[126];
    const uint32_t checkExt = (declExt < availExt) ? declExt : availExt;
    uint32_t validExt = 0u;
    for (uint32_t e = 1u; e <= checkExt; ++e) {
        const uint8_t *eb = src + e * 128u;
        if (!edidBlockContentOk(eb, false)) break;
        for (uint32_t i = 0u; i < 128u; ++i) dst[e * 128u + i] = eb[i];
        validExt++;
    }
    if (dst[126] != static_cast<uint8_t>(validExt)) {
        dst[126] = static_cast<uint8_t>(validExt);
        uint8_t sum = 0u;
        for (uint32_t i = 0u; i < 127u; ++i) sum = static_cast<uint8_t>(sum + dst[i]);
        dst[127] = static_cast<uint8_t>(0u - sum);
    }
    return (1u + validExt) * 128u;
}

struct EdidProductIdentity {
    bool     valid;
    char     mfg[4];       // 3-letter PNP ID ("GSM", "DEL", ...) + NUL
    uint32_t vendorId;     // Big-endian 16-bit EISA/PNP ID (edid[8]<<8 | edid[9]), e.g. 0x1e6d for "GSM"
    uint32_t productId;    // Little-endian 16-bit Product Code (edid[10] | edid[11]<<8), e.g. 0x5b7b
    uint32_t serialNumber; // Little-endian 32-bit Serial Number (edid[12..15])
    uint32_t week;         // Manufacture week (1..54; 0 when unspecified or 0xff model-year flag)
    uint32_t year;         // Manufacture/model year (edid[17] + 1990 when edid[17] > 0, else 0)
    char     name[14];     // Monitor name descriptor (0xfc), ASCII trimmed + NUL
};

static inline EdidProductIdentity decodeEdidProductIdentity(const uint8_t *edid, uint32_t edidLen) {
    EdidProductIdentity id = {};
    if (!edid || edidLen < 128u || !edidBlockContentOk(edid, true)) return id;
    id.valid = true;
    const uint16_t rawVendor = static_cast<uint16_t>((static_cast<uint16_t>(edid[8]) << 8) | edid[9]);
    const uint8_t c0 = (rawVendor >> 10) & 0x1fu;
    const uint8_t c1 = (rawVendor >> 5)  & 0x1fu;
    const uint8_t c2 = rawVendor & 0x1fu;
    if ((rawVendor & 0x8000u) == 0u &&
        c0 >= 1u && c0 <= 26u && c1 >= 1u && c1 <= 26u && c2 >= 1u && c2 <= 26u) {
        id.mfg[0]   = static_cast<char>('@' + c0);
        id.mfg[1]   = static_cast<char>('@' + c1);
        id.mfg[2]   = static_cast<char>('@' + c2);
        id.mfg[3]   = '\0';
        id.vendorId = rawVendor;
    }
    id.productId    = static_cast<uint32_t>(edid[10]) | (static_cast<uint32_t>(edid[11]) << 8);
    id.serialNumber = static_cast<uint32_t>(edid[12]) |
                      (static_cast<uint32_t>(edid[13]) << 8) |
                      (static_cast<uint32_t>(edid[14]) << 16) |
                      (static_cast<uint32_t>(edid[15]) << 24);
    id.week = (edid[16] >= 1u && edid[16] <= 54u) ? static_cast<uint32_t>(edid[16]) : 0u;
    id.year = (edid[17] > 0u) ? (static_cast<uint32_t>(edid[17]) + 1990u) : 0u;
    for (uint32_t k = 0u; k < 4u; ++k) {
        const uint8_t *x = edid + 54u + 18u * k;
        if (x[0] != 0u || x[1] != 0u || x[2] != 0u || x[3] != 0xfcu) continue;
        uint32_t n = 0u;
        for (; n < 13u; ++n) {
            const uint8_t ch = x[5u + n];
            if (ch == '\n' || ch == '\r' || ch == 0u) break;
            id.name[n] = (ch >= 0x20u && ch < 0x7fu) ? static_cast<char>(ch) : ' ';
        }
        while (n > 0u && id.name[n - 1u] == ' ') --n;
        id.name[n] = '\0';
        if (n > 0u) break;
    }
    return id;
}

static inline bool parseEdidDtd(const uint8_t d[18], bool preferred, DpTimingMode *out) {
    const uint32_t pclk10k = static_cast<uint32_t>(d[0]) | (static_cast<uint32_t>(d[1]) << 8);
    if (pclk10k == 0u) return false;
    const uint16_t ha  = static_cast<uint16_t>(d[2] | ((d[4] & 0xf0u) << 4));
    const uint16_t hbl = static_cast<uint16_t>(d[3] | ((d[4] & 0x0fu) << 8));
    const uint16_t va  = static_cast<uint16_t>(d[5] | ((d[7] & 0xf0u) << 4));
    const uint16_t vbl = static_cast<uint16_t>(d[6] | ((d[7] & 0x0fu) << 8));
    const uint16_t hfp = static_cast<uint16_t>(d[8] | ((d[11] & 0xc0u) << 2));
    const uint16_t hsw = static_cast<uint16_t>(d[9] | ((d[11] & 0x30u) << 4));
    const uint16_t vfp = static_cast<uint16_t>(((d[10] >> 4) & 0x0fu) | ((d[11] & 0x0cu) << 2));
    const uint16_t vsw = static_cast<uint16_t>((d[10] & 0x0fu) | ((d[11] & 0x03u) << 4));
    if (ha < 320u || va < 240u || hbl <= hfp + hsw || vbl <= vfp + vsw) return false;
    const uint32_t htot = static_cast<uint32_t>(ha) + hbl;
    const uint32_t vtot = static_cast<uint32_t>(va) + vbl;
    const uint64_t pclkHz = static_cast<uint64_t>(pclk10k) * 10000ULL;
    const uint64_t denom  = static_cast<uint64_t>(htot) * static_cast<uint64_t>(vtot);
    if (denom == 0ULL) return false;

    out->pclkKhz     = pclk10k * 10u;
    out->vrefreshMhz = static_cast<uint32_t>((pclkHz * 1000ULL + denom / 2ULL) / denom);
    out->hdisplay    = ha;
    out->hfp         = hfp;
    out->hsync       = hsw;
    out->hbp         = static_cast<uint16_t>(hbl - hfp - hsw);
    out->vdisplay    = va;
    out->vfp         = vfp;
    out->vsync       = vsw;
    out->vbp         = static_cast<uint16_t>(vbl - vfp - vsw);
    out->interlaced  = (d[17] & 0x80u) ? 1u : 0u;
    // Digital separate sync (bits [4:3] == 0b11): bit2 = vsync pos, bit1 = hsync pos
    const bool digSep = ((d[17] & 0x18u) == 0x18u);
    out->hsyncNeg    = digSep ? ((d[17] & 0x02u) ? 0u : 1u) : 0u;
    out->vsyncNeg    = digSep ? ((d[17] & 0x04u) ? 0u : 1u) : 0u;
    out->preferred   = preferred ? 1u : 0u;
    return true;
}

static inline void appendEdidModeUnique(EdidSummary *s, const DpTimingMode &m) {
    if (!s || m.interlaced || s->modeCount >= kMaxParsedModes) return;
    for (uint32_t i = 0; i < s->modeCount; ++i) {
        DpTimingMode &e = s->modes[i];
        const uint32_t dr = (e.vrefreshMhz > m.vrefreshMhz)
            ? (e.vrefreshMhz - m.vrefreshMhz)
            : (m.vrefreshMhz - e.vrefreshMhz);
        if (e.hdisplay == m.hdisplay && e.vdisplay == m.vdisplay && dr < 500u) {
            if (m.preferred) e.preferred = 1u;
            return;
        }
    }
    s->modes[s->modeCount++] = m;
}

static inline void parseCtaShortDescriptors(EdidSummary *out, const uint8_t *db, uint32_t dbLen,
                                            bool addModes = true) {
    if (!out || !db) return;
    for (uint32_t i = 0u; i < dbLen; ) {
        const uint8_t hdr  = db[i];
        const uint32_t tag = hdr >> 5;
        const uint32_t cnt = hdr & 0x1fu;
        if (i + 1u + cnt > dbLen) break;
        if (tag == 1u && cnt >= 3u) {
            out->basicAudio = true;
        } else if (tag == 2u && addModes) {
            for (uint32_t k = 1u; k <= cnt; ++k) {
                const uint8_t v = db[i + k];
                const uint32_t vic = (v >= 129u && v <= 192u) ? (v & 0x7fu) : v;
                if (vic) findAndAppendBuiltin(out, 0u, 0u, 0u, vic);
            }
        }
        i += cnt + 1u;
    }
}

static inline void parseCtaExtensionBlock(EdidSummary *out, const uint8_t ext[128],
                                          bool addModes = true) {
    if (!out || !ext || ext[0] != 0x02u) return;
    out->extValid = true;
    if ((ext[3] & 0x40u) != 0u) out->basicAudio = true;
    const uint8_t dtdOff = ext[2];
    if (dtdOff > 4u && dtdOff <= 127u) {
        parseCtaShortDescriptors(out, ext + 4u, static_cast<uint32_t>(dtdOff - 4u), addModes);
    }
    if (addModes && dtdOff >= 4u && dtdOff <= 110u) {
        for (uint32_t off = dtdOff; off + 18u <= 127u; off += 18u) {
            const uint8_t *d = ext + off;
            if (d[0] == 0u && d[1] == 0u) break;
            DpTimingMode m = {};
            if (parseEdidDtd(d, false, &m)) {
                appendEdidModeUnique(out, m);
            }
        }
    }
}

// VESA DisplayID v1.x Type I (`0x03`, 10 kHz pixel-clock units) and DisplayID v2.x Type VII
// (`0x22`, 1 kHz pixel-clock units) 20-byte Detailed Timing Descriptor parser (`drm_edid.c`
// `drm_mode_displayid_detailed`).
static inline bool parseDisplayIdDetailedTiming(const uint8_t d[20], bool type7, DpTimingMode *out) {
    if (!d || !out) return false;
    const uint32_t rawClk = static_cast<uint32_t>(d[0]) |
                            (static_cast<uint32_t>(d[1]) << 8) |
                            (static_cast<uint32_t>(d[2]) << 16);
    const uint64_t pclkKhz = (static_cast<uint64_t>(rawClk) + 1ULL) * (type7 ? 1ULL : 10ULL);
    if (pclkKhz == 0ULL || pclkKhz > 0xffffffffULL) return false;

    const uint8_t  flags = d[3];
    const uint32_t ha  = (static_cast<uint32_t>(d[4])  | (static_cast<uint32_t>(d[5])  << 8)) + 1u;
    const uint32_t hbl = (static_cast<uint32_t>(d[6])  | (static_cast<uint32_t>(d[7])  << 8)) + 1u;
    const uint32_t hfp = ((static_cast<uint32_t>(d[8]) | (static_cast<uint32_t>(d[9])  << 8)) & 0x7fffu) + 1u;
    const uint32_t hsw = (static_cast<uint32_t>(d[10]) | (static_cast<uint32_t>(d[11]) << 8)) + 1u;
    const uint32_t va  = (static_cast<uint32_t>(d[12]) | (static_cast<uint32_t>(d[13]) << 8)) + 1u;
    const uint32_t vbl = (static_cast<uint32_t>(d[14]) | (static_cast<uint32_t>(d[15]) << 8)) + 1u;
    const uint32_t vfp = ((static_cast<uint32_t>(d[16]) | (static_cast<uint32_t>(d[17]) << 8)) & 0x7fffu) + 1u;
    const uint32_t vsw = (static_cast<uint32_t>(d[18]) | (static_cast<uint32_t>(d[19]) << 8)) + 1u;

    if (ha < 320u || ha > 0x3fffu || va < 240u || va > 0x3fffu ||
        hbl > 0x3fffu || vbl > 0x3fffu || hbl <= hfp + hsw || vbl <= vfp + vsw) {
        return false;
    }
    const uint64_t htot   = static_cast<uint64_t>(ha) + hbl;
    const uint64_t vtot   = static_cast<uint64_t>(va) + vbl;
    const uint64_t denom  = htot * vtot;
    const uint64_t pclkHz = pclkKhz * 1000ULL;
    if (denom == 0ULL) return false;

    out->pclkKhz     = static_cast<uint32_t>(pclkKhz);
    out->vrefreshMhz = static_cast<uint32_t>((pclkHz * 1000ULL + denom / 2ULL) / denom);
    out->hdisplay    = static_cast<uint16_t>(ha);
    out->hfp         = static_cast<uint16_t>(hfp);
    out->hsync       = static_cast<uint16_t>(hsw);
    out->hbp         = static_cast<uint16_t>(hbl - hfp - hsw);
    out->vdisplay    = static_cast<uint16_t>(va);
    out->vfp         = static_cast<uint16_t>(vfp);
    out->vsync       = static_cast<uint16_t>(vsw);
    out->vbp         = static_cast<uint16_t>(vbl - vfp - vsw);
    out->hsyncNeg    = (d[9]  & 0x80u) ? 0u : 1u; // bit 15: 1=positive, 0=negative
    out->vsyncNeg    = (d[17] & 0x80u) ? 0u : 1u;
    out->preferred   = (flags & 0x80u) ? 1u : 0u;
    out->interlaced  = (flags & 0x10u) ? 1u : 0u;
    return true;
}

static inline void parseDisplayIdExtensionBlock(EdidSummary *out, const uint8_t ext[128],
                                                bool addModes = true) {
    if (!out || !ext || ext[0] != 0x70u) return;
    const uint8_t  dispVer  = ext[1];
    const uint8_t  verMajor = dispVer >> 4;
    const uint32_t dispLen  = ext[2];
    // EDID DisplayID extension layout: ext[0]=0x70, ext[1..4]=4B DisplayID header,
    // ext[5 .. 5+dispLen-1]=data blocks, ext[5+dispLen]=DisplayID checksum, ext[127]=EDID checksum.
    if ((verMajor != 1u && verMajor != 2u) || dispLen == 0u || dispLen > 121u) return;
    uint8_t csum = 0u;
    for (uint32_t i = 1u; i <= 5u + dispLen; ++i) {
        csum = static_cast<uint8_t>(csum + ext[i]);
    }
    if (csum != 0u) return;

    out->extValid = true;
    const uint32_t end = 5u + dispLen;
    for (uint32_t off = 5u; off + 3u <= end; ) {
        const uint8_t  dbTag = ext[off];
        const uint8_t  dbRev = ext[off + 1u];
        const uint32_t dbLen = ext[off + 2u];
        if (dbTag == 0u && dbRev == 0u && dbLen == 0u) break;
        if (off + 3u + dbLen > end) break;
        const uint8_t *payload = ext + off + 3u;
        if (addModes && (dbTag == 0x03u || dbTag == 0x22u)) {
            const bool type7 = (dbTag == 0x22u);
            const uint32_t stride = (type7 && ((dbRev & 0x07u) >= 2u))
                ? (20u + ((dbRev & 0x70u) >> 4))
                : 20u;
            for (uint32_t k = 0u; k + stride <= dbLen; k += stride) {
                DpTimingMode m = {};
                if (parseDisplayIdDetailedTiming(payload + k, type7, &m)) {
                    appendEdidModeUnique(out, m);
                }
            }
        } else if ((verMajor == 1u || verMajor == 2u) && dbTag == 0x81u && dbLen > 0u) {
            parseCtaShortDescriptors(out, payload, dbLen, addModes);
        }
        off += 3u + dbLen;
    }
}

// Completes extension blocks 1..3 (DisplayID 0x70 Type I/VII + CTA-861 0x02 SVDs/DTDs/basicAudio).
// When `addModes == false` (i.e. `Opd2515DpWide::completeModes` will add timing modes with link-aware
// clock swapping), only `extValid` and `basicAudio` are updated so wide-mode counters stay exact.
static inline void parseEdidExtensions(const uint8_t *buf, uint32_t len,
                                       EdidSummary *out, bool addModes = true) {
    if (!buf || !out || !out->valid || len < 256u) return;
    const uint32_t availBlocks = len / 128u;
    const uint32_t declBlocks  = 1u + static_cast<uint32_t>(out->extCount);
    uint32_t maxBlocks = (declBlocks < availBlocks) ? declBlocks : availBlocks;
    if (maxBlocks > kMaxEdidBlocks) maxBlocks = kMaxEdidBlocks;
    for (uint32_t blk = 1u; blk < maxBlocks; ++blk) {
        const uint8_t *ext = buf + blk * 128u;
        if (!edidBlockContentOk(ext, false)) continue;
        if (ext[0] == 0x02u) {
            parseCtaExtensionBlock(out, ext, addModes);
        } else if (ext[0] == 0x70u) {
            parseDisplayIdExtensionBlock(out, ext, addModes);
        }
    }
}

static inline void parseEdidInto(const uint8_t *buf, uint32_t len, EdidSummary *out) {
    if (!out) return;
    *out = {};
    if (!buf || len < 128u) return;
    static constexpr uint8_t kHdr[8] = { 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00 };
    for (int i = 0; i < 8; ++i) {
        if (buf[i] != kHdr[i]) return;
    }
    if (!edidBlockChecksumOk(buf)) return;

    out->valid = true;
    const uint16_t mfgRaw = static_cast<uint16_t>((static_cast<uint16_t>(buf[8]) << 8) | buf[9]);
    out->mfg[0] = static_cast<char>(((mfgRaw >> 10) & 0x1fu) + '@');
    out->mfg[1] = static_cast<char>(((mfgRaw >> 5) & 0x1fu) + '@');
    out->mfg[2] = static_cast<char>((mfgRaw & 0x1fu) + '@');
    out->mfg[3] = '\0';
    out->productCode = static_cast<uint16_t>(buf[10] | (static_cast<uint16_t>(buf[11]) << 8));
    out->widthMm     = static_cast<uint16_t>(buf[21]) * 10u;
    out->heightMm    = static_cast<uint16_t>(buf[22]) * 10u;
    out->extCount    = buf[126];

    // 4 descriptor blocks at 54, 72, 90, 108
    for (int i = 0; i < 4; ++i) {
        const uint8_t *d = buf + 54 + i * 18;
        if (d[0] == 0u && d[1] == 0u && d[2] == 0u) {
            if (d[3] == 0xfcu) {
                int n = 0;
                for (int j = 5; j < 18 && n < 15; ++j) {
                    const uint8_t ch = d[j];
                    if (ch == '\n' || ch == '\r' || ch == 0u) break;
                    out->name[n++] = (ch >= 0x20u && ch <= 0x7eu) ? static_cast<char>(ch) : ' ';
                }
                while (n > 0 && out->name[n - 1] == ' ') --n;
                out->name[n] = '\0';
            } else if (d[3] == 0xfdu) {
                out->rangeVmin    = d[5];
                out->rangeVmax    = d[6];
                out->rangeHminKhz = d[7];
                out->rangeHmaxKhz = d[8];
                out->rangePclkKhz = static_cast<uint32_t>(d[9]) * 10000u;
            } else if (d[3] == 0xfau) {
                for (int k = 5; k < 17; k += 2) parseStdTimingPair(out, d[k], d[k + 1]);
            }
        } else {
            DpTimingMode m = {};
            if (parseEdidDtd(d, i == 0, &m)) {
                appendEdidModeUnique(out, m);
            }
        }
    }

    // Standard timings (bytes 38..53) & established timings (bytes 35..36)
    for (int k = 38; k < 54; k += 2) parseStdTimingPair(out, buf[k], buf[k + 1]);
    if (buf[35] & 0x80u) findAndAppendBuiltin(out,  720u,  400u, 70u, 0u);
    if (buf[35] & 0x20u) findAndAppendBuiltin(out,  640u,  480u, 60u, 0u);
    if (buf[35] & 0x04u) findAndAppendBuiltin(out,  640u,  480u, 75u, 0u);
    if (buf[35] & 0x01u) findAndAppendBuiltin(out,  800u,  600u, 60u, 0u);
    if (buf[36] & 0x40u) findAndAppendBuiltin(out,  800u,  600u, 75u, 0u);
    if (buf[36] & 0x08u) findAndAppendBuiltin(out, 1024u,  768u, 60u, 0u);
    if (buf[36] & 0x02u) findAndAppendBuiltin(out, 1024u,  768u, 75u, 0u);
    if (buf[36] & 0x01u) findAndAppendBuiltin(out, 1280u, 1024u, 75u, 0u);

    // Optional CTA-861 extension block 1 (SVDs + DTDs)
    if (len >= 256u && out->extCount >= 1u && buf[128] == 0x02u && edidBlockChecksumOk(buf + 128)) {
        out->extValid   = true;
        out->basicAudio = (buf[131] & 0x40u) != 0u;
        const uint8_t dtdOff = buf[130];
        const uint32_t end = (dtdOff >= 4u && dtdOff <= 127u) ? dtdOff : 4u;
        for (uint32_t i = 4u; i < end; ) {
            const uint8_t hdr = buf[128u + i];
            const uint32_t tag = hdr >> 5;
            const uint32_t cnt = hdr & 0x1fu;
            if (tag == 2u) {
                for (uint32_t k = 1u; k <= cnt && i + k < end; ++k) {
                    const uint8_t v = buf[128u + i + k];
                    const uint32_t vic = (v >= 129u && v <= 192u) ? (v & 0x7fu) : v;
                    if (vic) findAndAppendBuiltin(out, 0u, 0u, 0u, vic);
                }
            }
            i += cnt + 1u;
        }
        if (dtdOff >= 4u && dtdOff <= 110u) {
            for (uint32_t off = dtdOff; off + 18u <= 127u; off += 18u) {
                const uint8_t *d = buf + 128u + off;
                if (d[0] == 0u && d[1] == 0u) break;
                DpTimingMode m = {};
                if (parseEdidDtd(d, false, &m)) {
                    appendEdidModeUnique(out, m);
                }
            }
        }
    }
    out->placeholder = (buf[8] == 0x63u && buf[9] == 0x18u) ||
                       ((buf[10] | buf[11]) == 0u && (buf[21] | buf[22]) == 0u);
}

static inline EdidSummary parseEdid(const uint8_t *buf, uint32_t len) {
    EdidSummary s = {};
    parseEdidInto(buf, len, &s);
    return s;
}

static inline EdidSummary parseEdidWithExtensions(const uint8_t *buf, uint32_t len) {
    EdidSummary s = {};
    parseEdidInto(buf, len, &s);
    parseEdidExtensions(buf, len, &s, true);
    return s;
}

// ---------------------------------------------------------------------------
// 7. MSA MVID/NVID Formula (msm_drm.ko `dp_catalog_panel_config_msa_v500`)
// ---------------------------------------------------------------------------
static inline void computeDpMvidNvid(uint32_t pixelM, uint32_t pixelN,
                                     uint8_t bwCode, bool widebus,
                                     uint32_t *outMvid, uint32_t *outNvid) {
    if (pixelN == 0u) {
        if (outMvid) *outMvid = 0u;
        if (outNvid) *outNvid = 0x8000u;
        return;
    }
    uint64_t mvid = static_cast<uint64_t>(pixelM) * 5ULL;
    uint64_t nvid = static_cast<uint64_t>(pixelN);
    if (nvid < 0x8000ULL) {
        const uint64_t factor = 0x8000ULL / nvid;
        mvid *= factor;
        nvid *= factor;
    }
    if (widebus) mvid *= 2ULL;
    const DpPllRateCfg *rc = findDpPllRate(bwCode);
    const uint64_t mult = rc ? static_cast<uint64_t>(rc->nvidMult) : 1ULL;
    nvid *= mult;
    if (outMvid) *outMvid = static_cast<uint32_t>(mvid);
    if (outNvid) *outNvid = static_cast<uint32_t>(nvid);
}

static inline bool dpModeFitsLink(uint32_t pclkKhz, uint8_t bwCode, uint8_t lanes, uint8_t bpp) {
    const DpPllRateCfg *rc = findDpPllRate(bwCode);
    if (!rc || lanes == 0u || lanes > 4u || bpp == 0u) return false;
    // Pixel bandwidth (kbps) = pclkKhz * bpp; available link payload = linkKhz * lanes * 8 * 0.994
    const uint64_t req   = static_cast<uint64_t>(pclkKhz) * static_cast<uint64_t>(bpp) * 1000ULL;
    const uint64_t avail = static_cast<uint64_t>(rc->linkKhz) * static_cast<uint64_t>(lanes) * 8ULL * 994ULL;
    return req <= avail;
}

// ---------------------------------------------------------------------------
// 8. DISPCC `dptx0_pixel0_clk` M/N/D Rational Solver (`clk_rcg2_dp_set_rate`)
// ---------------------------------------------------------------------------
struct Pixel0Mnd {
    uint32_t m;
    uint32_t n;
    uint32_t d;
    uint32_t mReg;
    uint32_t nReg;
    uint32_t dReg;
    bool     useMnd;
};

static inline Pixel0Mnd solvePixel0Mnd(uint32_t targetKhz, uint32_t parentKhz) {
    Pixel0Mnd r = {};
    if (targetKhz == 0u || parentKhz == 0u) {
        r.m = 1u; r.n = 1u; r.d = 1u;
        return r;
    }
    if (targetKhz >= parentKhz) {
        r.m = 1u; r.n = 1u; r.d = 1u;
        return r;
    }
    uint32_t a = targetKhz, b = parentKhz;
    while (b != 0u) {
        const uint32_t g = a % b;
        a = b;
        b = g;
    }
    if (targetKhz / a <= 0xffffu && parentKhz / a <= 0xffffu) {
        r.m = targetKhz / a;
        r.n = parentKhz / a;
    } else {
        bool haveBest = false;
        uint64_t bestErr = 0ULL;
        uint64_t bestQ = 1ULL;
        r.m = 1u;
        r.n = 2u;
        for (uint64_t q = 1ULL; q <= 0xffffULL; ++q) {
            const uint64_t p = (q * targetKhz + parentKhz / 2ULL) / parentKhz;
            if (p == 0ULL || p > 0xffffULL) continue;
            const uint64_t lhs = p * parentKhz;
            const uint64_t rhs = q * targetKhz;
            const uint64_t err = (lhs > rhs) ? (lhs - rhs) : (rhs - lhs);
            if (!haveBest ||
                (static_cast<__uint128_t>(err) * static_cast<__uint128_t>(bestQ) <
                 static_cast<__uint128_t>(bestErr) * static_cast<__uint128_t>(q))) {
                haveBest = true;
                bestErr = err;
                bestQ = q;
                r.m = static_cast<uint32_t>(p);
                r.n = static_cast<uint32_t>(q);
            }
        }
    }
    r.useMnd = (r.m != r.n);
    if (r.useMnd) {
        const uint32_t twoDiff = 2u * (r.n - r.m);
        r.d    = (r.n < r.m) ? r.m : ((r.n > twoDiff) ? twoDiff : r.n);
        r.mReg = r.m & 0xffffu;
        r.nReg = (~(r.n - r.m)) & 0xffffu;
        r.dReg = (~r.d) & 0xffffu;
    }
    return r;
}

// ---------------------------------------------------------------------------
// 9. DP Transfer Unit (TU) Calculator (Linux Moderated Rows + Stock HBR3 + Q32.32)
// ---------------------------------------------------------------------------
struct DpTuResult {
    uint32_t tuReg;
    uint32_t validBoundary;
    uint32_t validBoundary2;
    bool     fromTable;
};

struct DpTuRow {
    uint32_t pclkKhz;
    uint16_t w, htot, delay;
    uint8_t  bwCode, lanes, tu, vb, lo, up, dn;
};

// Verified rows: stock Android OPD2515 HBR3 2L (`ipc_drm_dp.txt` TU: 11 43 0 0 0 0 31)
// + Linux `_dp_ctrl_calc_tu` boundary-moderated rows for common DMT/CTA modes.
constexpr DpTuRow kDpTuRows[] = {
    { 148500u, 1920u, 2200u,  43u, kRateHbr3, 2u, 31u, 11u,  0u,  0u,  0u },
    { 148500u, 1920u, 2200u,  31u, kRateHbr,  4u, 31u, 14u, 13u,  1u,  4u },
    { 148500u, 1920u, 2200u,  38u, kRateHbr2, 2u, 31u, 14u, 13u,  1u,  4u },
    { 148500u, 1920u, 2200u,  55u, kRateHbr2, 4u, 39u,  9u,  8u,  1u,  3u },
    { 148500u, 1920u, 2640u,  31u, kRateHbr,  4u, 31u, 14u, 13u,  1u,  4u },
    { 148500u, 1920u, 2640u,  38u, kRateHbr2, 2u, 31u, 14u, 13u,  1u,  4u },
    { 148500u, 1920u, 2640u,  55u, kRateHbr2, 4u, 39u,  9u,  8u,  1u,  3u },
    {  74250u, 1920u, 2200u,  38u, kRateHbr,  2u, 31u, 14u, 13u,  1u,  4u },
    {  74250u, 1920u, 2200u,  55u, kRateHbr,  4u, 39u,  9u,  8u,  1u,  3u },
    {  74250u, 1920u, 2200u,  70u, kRateHbr2, 2u, 39u,  9u,  8u,  1u,  3u },
    {  74250u, 1280u, 1650u,  76u, kRateHbr2, 1u, 51u, 22u, 21u,  9u, 11u },
    {  74250u, 1280u, 1650u, 108u, kRateHbr2, 4u, 61u,  7u,  6u,  2u,  3u },
    { 154000u, 1920u, 2080u,  19u, kRateHbr,  2u, 32u, 29u, 28u,  4u, 13u },
    { 154000u, 1920u, 2080u,  42u, kRateHbr2, 2u, 32u, 15u, 14u,  2u, 15u },
    { 106500u, 1440u, 1904u,  40u, kRateHbr,  2u, 49u, 30u, 29u,  7u,  5u },
    { 106500u, 1440u, 1904u,  61u, kRateHbr2, 2u, 40u, 13u, 12u,  2u, 13u },
    {  85500u, 1360u, 1792u,  74u, kRateHbr2, 2u, 36u,  9u,  8u, 15u,  4u },
    {  83500u, 1280u, 1680u,  49u, kRateHbr,  2u, 46u, 22u, 21u,  9u,  2u },
    {  83500u, 1280u, 1680u,  84u, kRateHbr2, 2u, 31u,  8u,  7u, 11u, 15u },
    {  65000u, 1024u, 1344u,  43u, kRateRbr,  2u, 43u, 27u, 26u, 14u, 15u },
    {  65000u, 1024u, 1344u,  80u, kRateHbr2, 2u, 44u,  9u,  8u,  1u,  7u },
    {  25175u,  640u,  800u,  77u, kRateRbr,  2u, 48u, 12u, 11u,  3u,  4u },
    {  25175u,  640u,  800u, 108u, kRateHbr,  2u, 48u,  7u,  6u,  6u,  1u },
    {  25175u,  640u,  800u, 208u, kRateHbr2, 2u, 60u,  5u,  4u,  4u, 11u },
    { 297000u, 3840u, 4400u,  31u, kRateHbr2, 4u, 31u, 14u, 13u,  1u,  4u },
};

static inline uint64_t dpQ32Div(uint64_t n, uint64_t d) {
    if (d == 0ULL) return 0ULL;
    const uint64_t q = n / d;
    uint64_t r = n % d;
    while (r >> 32) {
        r >>= 1;
        d >>= 1;
    }
    return (q << 32) | ((r << 32) / d);
}

static inline uint32_t dpQ32Ceil(uint64_t x) {
    return static_cast<uint32_t>((x + 0xffffffffULL) >> 32);
}

static inline DpTuResult calcDpTu(const DpTimingMode &m, uint8_t bwCode, uint8_t lanes) {
    DpTuResult res = {};
    const DpPllRateCfg *rc = findDpPllRate(bwCode);
    if (!rc || lanes == 0u || m.pclkKhz == 0u || m.hdisplay == 0u) return res;
    const uint32_t htot = static_cast<uint32_t>(m.hdisplay) + m.hfp + m.hsync + m.hbp;

    for (size_t i = 0; i < sizeof(kDpTuRows) / sizeof(kDpTuRows[0]); ++i) {
        const DpTuRow &f = kDpTuRows[i];
        if (f.pclkKhz == m.pclkKhz && f.w == m.hdisplay && f.htot == htot &&
            f.bwCode == bwCode && f.lanes == lanes) {
            res.tuReg          = f.tu;
            res.validBoundary  = static_cast<uint32_t>(f.vb) | (static_cast<uint32_t>(f.delay) << 16);
            res.validBoundary2 = (f.lo || f.up || f.dn)
                ? (1u | (static_cast<uint32_t>(f.lo) << 1) |
                   (static_cast<uint32_t>(f.up) << 16) |
                   (static_cast<uint32_t>(f.dn) << 20))
                : 0u;
            res.fromTable = true;
            return res;
        }
    }

    const uint32_t rate = rc->linkKhz;
    const uint32_t pk   = m.pclkKhz;
    const uint64_t r0   = dpQ32Div(static_cast<uint64_t>(pk) * 24ULL,
                                   static_cast<uint64_t>(rate) * static_cast<uint64_t>(lanes) * 8ULL);
    uint64_t r = r0;
    if ((m.hdisplay % lanes) != 0u && r < (1ULL << 32)) {
        r = (r / 1000ULL) * 1001ULL;
        if (r > (1ULL << 32)) r = (1ULL << 32);
    }
    uint32_t best = 64u;
    uint64_t bestErr = ~0ULL;
    for (uint32_t t = 32u; t <= 64u; ++t) {
        const uint64_t s = r * t;
        const uint64_t e = (static_cast<uint64_t>(dpQ32Ceil(s)) << 32) - s;
        if (e < bestErr) {
            bestErr = e;
            best = t;
        }
    }
    uint32_t v = dpQ32Ceil(r * best);
    if (v == 0u) v = 1u;
    if (v > best) v = best;
    const uint32_t ntus = static_cast<uint32_t>(m.hdisplay) * 3u / v;
    const uint64_t s0   = r0 * best;
    uint64_t d = ((static_cast<uint64_t>(v) << 32) > s0) ? ((static_cast<uint64_t>(v) << 32) - s0) : 0ULL;
    d *= static_cast<uint64_t>(ntus) + 1ULL;
    const uint32_t xb = (d >= (1ULL << 32)) ? dpQ32Ceil(d) : 0u;
    const uint32_t xp = (xb * 8u + 23u) / 24u;
    const uint32_t xl = xp ? static_cast<uint32_t>((static_cast<uint64_t>(xp) * rate + pk - 1u) / pk) : 0u;
    uint32_t dl = xl + best - v + static_cast<uint32_t>((4ULL * rate + pk - 1u) / pk);
    if (dl > 0xffffu) dl = 0xffffu;

    res.tuReg          = best - 1u;
    res.validBoundary  = v | (dl << 16);
    res.validBoundary2 = 0u;
    res.fromTable      = false;
    return res;
}

// ---------------------------------------------------------------------------
// 10. Link Training State Helpers & Mode Picker
// ---------------------------------------------------------------------------
static inline bool dpCrOk(const uint8_t s[6], uint8_t lanes) {
    for (uint8_t i = 0; i < lanes; ++i) {
        if (((s[i >> 1] >> (4u * (i & 1u))) & 0x01u) == 0u) return false;
    }
    return true;
}

static inline bool dpEqOk(const uint8_t s[6], uint8_t lanes) {
    for (uint8_t i = 0; i < lanes; ++i) {
        if (((s[i >> 1] >> (4u * (i & 1u))) & 0x07u) != 0x07u) return false;
    }
    return (s[2] & 0x01u) != 0u; // DPCD 0x204 INTERLANE_ALIGN_DONE
}

static inline void dpAdjustLevels(const uint8_t s[6], uint8_t lanes,
                                  uint8_t *outSwing, uint8_t *outPre) {
    uint8_t v = 0u, p = 0u;
    for (uint8_t i = 0; i < lanes; ++i) {
        const uint8_t a = (s[4u + (i >> 1)] >> (4u * (i & 1u))) & 0x0fu;
        if ((a & 3u) > v) v = a & 3u;
        if ((a >> 2) > p) p = a >> 2;
    }
    if (p > static_cast<uint8_t>(3u - v)) p = static_cast<uint8_t>(3u - v);
    if (outSwing) *outSwing = v;
    if (outPre)   *outPre   = p;
}

static inline uint8_t dpEncodeTrainLaneByte(uint8_t swing, uint8_t pre) {
    return static_cast<uint8_t>((swing & 3u) | ((pre & 3u) << 3) |
                                ((swing >= 3u) ? 0x04u : 0u) |
                                ((pre >= 3u) ? 0x20u : 0u));
}

// VESA DP 1.2 / 1.4 link-training AUX read intervals (`drm_dp_helper.c`):
//   - Clock Recovery: 100 us ONLY when DPCD_REV >= 0x14; for DP 1.1..1.3 (`rev < 0x14`),
//     400 us when TRAINING_AUX_RD_INTERVAL (0x0000E bits[6:0]) == 0, else min(rd, 4) * 4000 us.
//     (e.g. LG UltraFine 4K 24MD4KL Intel Titan Ridge DP 1.2 sink fails CR if polled at 100 us.)
//   - Channel EQ: 400 us when rd == 0, else min(rd, 4) * 4000 us.
constexpr uint32_t kDpCrMaxSameSwing   = 5u;  // VESA DP Link CTS 4.3.1.4 & msm `dp_ctrl.c` maximum_retries=5
constexpr uint8_t  kDpTrainMaxAttempts = 12u; // Covers full {4L, 2L, 1L} x 4 rates fallback lattice

static inline uint32_t dpClockRecoveryDelayUs(uint8_t dpcdRev, uint8_t rawByte14) {
    if (dpcdRev >= 0x14u) return 100u;
    const uint32_t rd = static_cast<uint32_t>(rawByte14 & 0x7fu);
    if (rd == 0u) return 400u;
    return ((rd > 4u) ? 4u : rd) * 4000u;
}

static inline uint32_t dpChannelEqDelayUs(uint8_t rawByte14) {
    const uint32_t rd = static_cast<uint32_t>(rawByte14 & 0x7fu);
    if (rd == 0u) return 400u;
    return ((rd > 4u) ? 4u : rd) * 4000u;
}

// Updates VESA CR state after reading link status `s` at `curSwing` when `dpCrOk` was false.
// Returns false if CR must abort (max swing 3 already tried, or 5 reads at the same swing with no swing increase).
static inline bool dpCrAdvanceOrAbort(const uint8_t s[6], uint8_t lanes,
                                      uint8_t *ioSwing, uint8_t *ioPre,
                                      uint8_t *prevSwing, uint32_t *sameSwingReads) {
    if (!s || !ioSwing || !ioPre || !prevSwing || !sameSwingReads ||
        lanes == 0u || lanes > 4u) {
        return false;
    }
    const uint8_t curSwing = *ioSwing;
    if (curSwing >= 3u) return false;
    if (curSwing != *prevSwing) {
        *prevSwing = curSwing;
        *sameSwingReads = 1u;
    } else {
        (*sameSwingReads)++;
    }
    uint8_t nextSwing = 0u, nextPre = 0u;
    dpAdjustLevels(s, lanes, &nextSwing, &nextPre);
    if (*sameSwingReads >= kDpCrMaxSameSwing && nextSwing <= curSwing) {
        return false;
    }
    *ioSwing = nextSwing;
    *ioPre   = nextPre;
    return true;
}

// Returns true if another fallback attempt is possible, updating *rateIdx and *lanes.
static inline bool dpTrainFallback(bool eqStage, const uint8_t s[6],
                                   int *rateIdx, int maxRateIdx, uint8_t *lanes) {
    if (!s || !rateIdx || !lanes) return false;
    if (!eqStage || !dpCrOk(s, *lanes)) {
        if (*rateIdx > 0) {
            (*rateIdx)--;
            return true;
        }
        // At RBR: drop lane count if the lower half already achieved CR, OR step 4L -> 2L once
        // so a 4-lane Pin C sink over a 2-lane cable / adapter can retry in 2-lane PHY mode
        // (covers both TPS1 CR failure and CR_DONE loss during TPS2/3/4 Channel EQ).
        if (*lanes > 1u && (dpCrOk(s, static_cast<uint8_t>(*lanes / 2u)) || *lanes == 4u)) {
            *lanes = static_cast<uint8_t>(*lanes / 2u);
            *rateIdx = maxRateIdx;
            return true;
        }
        return false;
    }
    if (*lanes > 1u) {
        *lanes = static_cast<uint8_t>(*lanes / 2u);
        *rateIdx = maxRateIdx;
        return true;
    }
    return false;
}

constexpr uint32_t kDpMinRefreshMhz = 23000u;  // matches NativeLegacyDisplay::dpoFits
constexpr uint32_t kDpMaxRefreshMhz = 241000u; // matches NativeLegacyDisplay::dpoFits

// Effective 2-lane USB3+DP combo requirement: either Type-C negotiated 2-lane Pin D (`panMode != 1u`),
// or USB3 SuperSpeed Host actively owns 2 QMP lanes (`usb3HostActive`), in which case `planQmpComForDp`
// keeps `usb3_dp_com` in `0x03` (2L USB3 + 2L DP combo).
static inline bool dpEffectiveWantCombo(uint8_t panMode, bool usb3HostActive) {
    return (panMode != 1u) || usb3HostActive;
}

static inline uint8_t dpEffectiveMaxLanes(uint8_t panMode, bool s1Combo, uint8_t dpcdMaxLanes) {
    uint8_t ln = dpcdMaxLanes;
    if ((panMode != 1u || s1Combo) && ln > 2u) ln = 2u;
    return ln ? ln : 2u;
}

static inline uint8_t dpEffectivePublishLaneCap(uint8_t panMode, uint8_t dpcdMaxLanes,
                                                uint8_t trainedLanes, bool s1Combo = false) {
    const bool twoLaneOnly = (panMode != 1u) || s1Combo;
    uint8_t cap = (!twoLaneOnly) ? dpcdMaxLanes
                                 : ((dpcdMaxLanes > 2u) ? 2u : dpcdMaxLanes);
    if (trainedLanes != 0u && cap > trainedLanes) cap = trainedLanes;
    return cap;
}

// Updates the per-attach maximum trainable rate ceiling after a successful link training run:
//   - If `trainedRateIdx == startRateIdx && trainedLanes == startLanes` (normal 1st-try train at
//     the minimum rate required for the initial mode), higher DPCD rates have NOT failed and remain
//     available for on-demand mode switches (e.g. 1080p@60 @ HBR -> user selects 4K@60 @ HBR2).
//   - If training only succeeded after falling back (`trainedRateIdx < startRateIdx` or
//     `trainedLanes < startLanes`), higher rates failed on this physical cable/sink and MUST be
//     clamped out of published modes so WindowServer cannot loop re-requesting an untrainable mode.
static inline int dpUpdateMaxTrainableRateIdx(int prevMaxRateIdx, int dpcdMaxRateIdx,
                                              int startRateIdx, uint8_t startLanes,
                                              int trainedRateIdx, uint8_t trainedLanes) {
    int cap = (dpcdMaxRateIdx >= 0 && dpcdMaxRateIdx <= 3) ? dpcdMaxRateIdx : 1;
    if (prevMaxRateIdx >= 0 && prevMaxRateIdx < cap) cap = prevMaxRateIdx;
    if (trainedRateIdx >= 0 && trainedRateIdx <= 3 &&
        (trainedRateIdx < startRateIdx || trainedLanes < startLanes) &&
        trainedRateIdx < cap) {
        cap = trainedRateIdx;
    }
    return cap;
}

static inline uint8_t dpEffectivePublishBwCode(uint8_t dpcdMaxBwCode,
                                               int maxTrainableRateIdx,
                                               uint8_t trainedBwCode) {
    const int maxRi = findDpPllRateIndex(dpcdMaxBwCode);
    int capRi = (maxRi >= 0 && maxRi <= 3) ? maxRi : findDpPllRateIndex(trainedBwCode);
    if (maxTrainableRateIdx >= 0 && maxTrainableRateIdx <= 3 &&
        (capRi < 0 || maxTrainableRateIdx < capRi)) {
        capRi = maxTrainableRateIdx;
    }
    return (capRi >= 0 && capRi <= 3) ? kDpPllRates[capRi].bwCode : trainedBwCode;
}

static inline bool dpModeFitsAll(const DpTimingMode &m, const EdidSummary &edid,
                                 uint8_t bwCode, uint8_t lanes,
                                 uint32_t maxWidthPx, uint32_t maxTmdsKhz) {
    (void)edid;
    // Per VESA EDID 1.4, Monitor Range Limits (0xFD) constrain inferred GTF/CVT timings,
    // NOT explicit DTD / CTA-861 SVD / Established modes (e.g. DELL D2421H advertises
    // rangeVmin=56 Hz alongside explicit 1080p50 / 720p50 CTA-861 SVDs). Filter strictly
    // against real hardware & NativeLegacyDisplay::dpoFits bounds (MDP mixer/widebus planning
    // is handled in Opd2515DpWide.h).
    if (m.interlaced || m.hdisplay < 640u || m.vdisplay < 480u || m.pclkKhz == 0u) return false;
    if (m.vrefreshMhz < kDpMinRefreshMhz || m.vrefreshMhz > kDpMaxRefreshMhz) return false;
    if (maxWidthPx && m.hdisplay > maxWidthPx) return false;
    if (static_cast<uint64_t>(m.hdisplay) * static_cast<uint64_t>(m.vdisplay) * 4ULL > (32ULL << 20)) return false;
    if (!dpModeFitsLink(m.pclkKhz, bwCode, lanes, 24u)) return false;
    if (maxTmdsKhz && m.pclkKhz > maxTmdsKhz) return false;
    return true;
}

// Returns true when an initialized or partially-initialized S1 session (`usb3_dp_com` / WAS4783 SBU)
// no longer matches the latest Alt-Mode Type-C orientation (`wantReverse`) or Pin C/D lane mode
// (`wantCombo = (pan.mode != 1u)`), requiring a clean S1+S2 teardown & rebuild regardless of
// whether S2 is currently active (`s2Active == 0` after `pan-abort` or `enableMode == 1`) or how
// many lanes were previously trained (`2L -> 4L` upgrade or `4L -> 2L` downgrade on a 2-lane sink).
static inline bool dpNeedsS1Rebuild(bool s1HasComOrActive, bool sbuReverse, bool s1Combo,
                                    bool wantReverse, bool wantCombo) {
    return s1HasComOrActive && (sbuReverse != wantReverse || s1Combo != wantCombo);
}

static inline bool dpNeedsS1RebuildForPan(bool s1HasComOrActive, bool sbuReverse, bool s1Combo,
                                          uint8_t panOrient, uint8_t panMode, bool usb3HostActive) {
    return dpNeedsS1Rebuild(s1HasComOrActive, sbuReverse, s1Combo,
                            panOrient == 2u, dpEffectiveWantCombo(panMode, usb3HostActive));
}

static inline bool dpShouldAbortTrain(bool panLive, bool panReverse, bool panCombo,
                                      bool s1Up, bool sbuReverse, bool s1Combo,
                                      bool trainReverse, bool screenOff, int32_t enableMode) {
    return !panLive ||
           !s1Up ||
           (trainReverse != sbuReverse) ||
           dpNeedsS1Rebuild(true, sbuReverse, s1Combo, panReverse, panCombo) ||
           screenOff ||
           (enableMode < 2);
}

// Returns true when an in-place mode switch failed after unpublishing the active link and must
// schedule a single bounded `kDpCmdReconcile` pass (as long as the sleep/wake epoch `rests` did
// not advance, in which case `screenOn` owns recovery). Applies uniformly to both `dp-wide=0` and
// `dp-wide=1..4` so the external display never wedges dark with `wantMode == 0 && s2Active == 0`.
static inline bool dpShouldReconcileAfterModeSwitchFail(uint32_t startRests, uint32_t curRests) {
    return startRests == curRests;
}

// Returns true when an S1 probe failed while leaving S1 hardware state active (`dpcd-fail` / `edid-fail`),
// and a concurrent `enableMode <= 0`, `screenOff != 0`, or unplug (`!panLive`) occurred while the probe
// was running (e.g. before `s1Active` became 1, when `opd2515_dp_set_screen_off(1)` skipped queueing
// `kDpCmdReconcile`). Queueing one bounded `kDpCmdReconcile` ensures top-of-reconcile immediately tears
// down S1 (on `!panLive || curMode <= 0`) or records `"sleep"` (on `screenOff`) without looping.
static inline bool dpNeedsPostS1FailReconcile(int32_t curMode, bool screenOff,
                                              bool panLive, bool s1HasState) {
    return s1HasState && (curMode <= 0 || screenOff || !panLive);
}

// Lock-free single-flight work-queue drain protocol for XNU `thread_call_allocate`
// (which does not set `THREAD_CALL_OPTIONS_ONCE`):
//   - `queueDpWorkBits` sets `pendingCmd |= bits` (`SEQ_CST`) before `thread_call_enter`.
//   - `tryEnterDpWork` claims `workRunning` (`0 -> 1`, `SEQ_CST`); a second pool thread
//     woken while the active worker drops `gDp.lock` across `IOSleep` returns immediately
//     without touching `gDp` or blocking a kernel `thread_call` thread.
//   - `nextDpWorkMaskOrExit` drains `pendingCmd` and double-checks `pendingCmd` after
//     releasing `workRunning = 0` (`SEQ_CST`) so zero queued command bits can ever be stranded.
static inline bool queueDpWorkBits(volatile uint32_t *pendingCmd, uint32_t bits) {
    if (!pendingCmd || bits == 0u) return false;
    __atomic_fetch_or(pendingCmd, bits, __ATOMIC_SEQ_CST);
    return true;
}

static inline bool tryEnterDpWork(volatile uint32_t *workRunning) {
    if (!workRunning) return false;
    return __atomic_exchange_n(workRunning, 1u, __ATOMIC_SEQ_CST) == 0u;
}

static inline uint32_t nextDpWorkMaskOrExit(volatile uint32_t *pendingCmd,
                                            volatile uint32_t *workRunning) {
    if (!pendingCmd || !workRunning) return 0u;
    for (;;) {
        const uint32_t mask = __atomic_exchange_n(pendingCmd, 0u, __ATOMIC_SEQ_CST);
        if (mask != 0u) return mask;
        __atomic_store_n(workRunning, 0u, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(pendingCmd, __ATOMIC_SEQ_CST) == 0u) return 0u;
        if (__atomic_exchange_n(workRunning, 1u, __ATOMIC_SEQ_CST) != 0u) return 0u;
    }
}

// Packs `(linkSeq, edidIdx)` into a single 64-bit atomic mode-switch request (`0ULL` = none)
// so a request validated against link session `S` (`gDp.lk.seq`) is automatically rejected if
// a teardown, `4L <-> 2L` PAN rebuild, `dp retrain`, or KVM/monitor swap advances `gDp.linkSeq`.
static inline uint64_t encodeDpPendingModeReq(uint32_t linkSeq, uint8_t edidIdx) {
    if (linkSeq == 0u || edidIdx == 0xffu) return 0ULL;
    return (static_cast<uint64_t>(linkSeq) << 32) | static_cast<uint64_t>(edidIdx);
}

static inline bool decodeDpPendingModeReq(uint64_t packed, uint32_t curLinkSeq,
                                          bool linkUp, uint32_t modeCount,
                                          int *outEdidIdx) {
    if (outEdidIdx) *outEdidIdx = -1;
    if (!outEdidIdx || packed == 0ULL || !linkUp || curLinkSeq == 0u) return false;
    const uint32_t reqSeq = static_cast<uint32_t>(packed >> 32);
    const uint32_t idx    = static_cast<uint32_t>(packed & 0xffffffffULL);
    if (reqSeq != curLinkSeq || idx >= modeCount) return false;
    *outEdidIdx = static_cast<int>(idx);
    return true;
}

// Validates one seqcount read attempt for `opd2515_dp_set_mode(index)` after the caller has
// loaded `g0`, `{up, linkSeq, nModes, candEdidIdx}`, executed an acquire barrier, and loaded `g1`.
// Always resets `*outEdidIdx = 0xffu` and `*outPackedReq = 0ULL` on every attempt so a torn read
// (`g0 != g1`) followed by a shrunk `nModes` list or new `linkSeq` can never leak a stale request.
static inline bool finalizeDpModeEdidIdxAttempt(uint32_t g0, uint32_t up, uint32_t nModes,
                                                uint8_t candEdidIdx, uint32_t maxModes,
                                                uint32_t index, uint32_t g1,
                                                bool *outRetry, uint8_t *outEdidIdx,
                                                uint32_t linkSeq = 1u,
                                                uint64_t *outPackedReq = nullptr) {
    if (outRetry) *outRetry = false;
    if (outEdidIdx) *outEdidIdx = 0xffu;
    if (outPackedReq) *outPackedReq = 0ULL;
    if (!outRetry || !outEdidIdx) return false;
    if ((g0 & 1u) != 0u || g0 != g1) {
        *outRetry = true;
        return false;
    }
    if (up == 0u || linkSeq == 0u || index >= nModes || index >= maxModes || candEdidIdx == 0xffu) {
        return false;
    }
    *outEdidIdx = candEdidIdx;
    if (outPackedReq) *outPackedReq = encodeDpPendingModeReq(linkSeq, candEdidIdx);
    return true;
}

// Pure zero-kernel-dependency state tracker for `NativeLegacyDisplay` external `IODisplay`
// child attachment and warm monitor-swap EDID/VendorID/ProductID synchronization:
//   - Publishes `"IOMFBUUID"` once on first external plug, even if the first plug's EDID is empty/corrupt.
//   - Defers spawning `attachDisplayObject` until the first valid (`>= 128 B`) sanitized EDID arrives,
//     preventing an initial bad-EDID plug from permanently latching `childAttached` without an `IODisplay`.
//   - Refreshes (or clears) `"IODisplayEDID"`, `"DisplayVendorID"`, and `"DisplayProductID"` on the
//     attached child `IODisplay` across every subsequent monitor hot-swap (`Monitor A -> Monitor B`),
//     and reconciles any mid-flight swap when `attachDisplayObject` finishes (`finishDpOutDisplayAttach`).
struct DpOutIoDisplayProps {
    bool     hasValidEdid;
    uint32_t edidLen;
    uint32_t vendorId;  // 16-bit big-endian EISA vendor ID (bytes[8]<<8 | bytes[9]), fallback 0x55d8 ("UNX")
    uint32_t productId; // 16-bit little-endian product ID (bytes[10] | bytes[11]<<8), fallback 0xd6
};

static inline DpOutIoDisplayProps computeDpOutIoDisplayProps(const uint8_t *rawEdid,
                                                             uint32_t rawLen,
                                                             uint8_t outClean[512]) {
    DpOutIoDisplayProps p = { false, 0u, 0x55d8u, 0xd6u };
    if (!outClean) return p;
    const uint32_t cleanLen = sanitizePublishedEdid(rawEdid, rawLen, outClean);
    if (cleanLen < 128u) return p;
    const EdidProductIdentity id = decodeEdidProductIdentity(outClean, cleanLen);
    if (!id.valid) return p;
    p.hasValidEdid = true;
    p.edidLen      = cleanLen;
    if (id.vendorId != 0u) {
        p.vendorId  = id.vendorId;
        p.productId = id.productId;
    }
    return p;
}

enum DpOutDisplayAction : uint8_t {
    kDpOutDispNoAttach     = 0u, // Wait (no valid EDID yet, or attach worker already in flight)
    kDpOutDispSpawnAttach  = 1u, // Spawn attachDisplayObject worker for first valid EDID
    kDpOutDispRefreshChild = 2u, // Child IODisplay already attached -> refresh/clear its EDID & IDs
};

struct DpOutDisplaySyncState {
    bool     uuidPublished;
    bool     attachInFlight;
    bool     childAttached;
    bool     latestHasValidEdid;
    uint32_t latestVendorId;
    uint32_t latestProductId;
};

static inline DpOutDisplayAction planDpOutDisplaySync(DpOutDisplaySyncState *s,
                                                      bool hasValidEdid,
                                                      uint32_t vendorId,
                                                      uint32_t productId,
                                                      bool *outPublishUuid) {
    if (outPublishUuid) *outPublishUuid = false;
    if (!s) return kDpOutDispNoAttach;
    s->latestHasValidEdid = hasValidEdid;
    s->latestVendorId     = hasValidEdid ? vendorId : 0x55d8u;
    s->latestProductId    = hasValidEdid ? productId : 0xd6u;
    if (!s->uuidPublished) {
        s->uuidPublished = true;
        if (outPublishUuid) *outPublishUuid = true;
    }
    if (s->childAttached) {
        return kDpOutDispRefreshChild;
    }
    if (hasValidEdid && !s->attachInFlight) {
        s->attachInFlight = true;
        return kDpOutDispSpawnAttach;
    }
    return kDpOutDispNoAttach;
}

static inline bool finishDpOutDisplayAttach(DpOutDisplaySyncState *s, bool attached,
                                            bool *outHasValidEdid,
                                            uint32_t *outVendorId,
                                            uint32_t *outProductId) {
    if (outHasValidEdid) *outHasValidEdid = false;
    if (outVendorId) *outVendorId = 0x55d8u;
    if (outProductId) *outProductId = 0xd6u;
    if (!s) return false;
    s->attachInFlight = false;
    if (!attached) return false;
    s->childAttached = true;
    if (outHasValidEdid) *outHasValidEdid = s->latestHasValidEdid;
    if (outVendorId) *outVendorId = s->latestVendorId;
    if (outProductId) *outProductId = s->latestProductId;
    return true;
}

// Selects fitting EDID modes for link contract publication (`gDp.lk`):
//   - Refuses to publish an active link (`return false`) if `!wantUp`, `!panLive` (concurrent
//     unplug / HPD drop arrived under `panLock`), `!panMatchesS1` (concurrent `pan.orient` or
//     `pan.mode` change invalidated S1's `sbuReverse`/`s1Combo`), `!s2Active`, `chosenEdidIdx`
//     out of bounds, `trainedLanes > capLn`, or `chosenEdidIdx` fails to fit EITHER the actively
//     trained link `(trainedBwCode, trainedLanes)` OR the publish cap `(capBw, capLn)` — preventing
//     `gDp.lk` from ever publishing `up=1` with `hpd=0`, `nModes=0`, or a `chosen` mode / lane count
//     that mismatches the active hardware DP MSA / `pixel0_clk` / `wideBus` / `usb3_dp_com` registers.
template <class FitTrainedFn, class FitCapFn>
static inline bool selectDpPublishedModesChecked(bool wantUp, bool panLive, bool panMatchesS1,
                                                 bool s2Active, uint32_t edidModeCount,
                                                 int chosenEdidIdx,
                                                 uint8_t trainedLanes, uint8_t capLn,
                                                 uint32_t maxOutModes,
                                                 uint8_t *outMap, uint32_t *outCount,
                                                 uint32_t *outChosen,
                                                 FitTrainedFn &&fitTrained,
                                                 FitCapFn &&fitCap) {
    if (outCount) *outCount = 0u;
    if (outChosen) *outChosen = 0u;
    if (!wantUp || !panLive || !panMatchesS1 || !s2Active ||
        !outMap || !outCount || !outChosen || maxOutModes == 0u ||
        trainedLanes == 0u || trainedLanes > capLn) {
        return false;
    }
    if (chosenEdidIdx < 0 || static_cast<uint32_t>(chosenEdidIdx) >= edidModeCount) {
        return false;
    }
    if (!fitTrained(static_cast<uint32_t>(chosenEdidIdx))) {
        return false;
    }
    uint32_t n = 0u;
    uint32_t chosenOut = 0u;
    bool foundChosen = false;
    bool chosenFitsCap = false;
    for (uint32_t i = 0u; i < edidModeCount; ++i) {
        const bool ok = fitCap(i);
        if (static_cast<int>(i) == chosenEdidIdx) chosenFitsCap = ok;
        if (!ok || n >= maxOutModes) continue;
        outMap[n] = static_cast<uint8_t>(i);
        if (static_cast<int>(i) == chosenEdidIdx) {
            chosenOut = n;
            foundChosen = true;
        }
        n++;
    }
    if (!foundChosen && n == maxOutModes && chosenFitsCap) {
        outMap[maxOutModes - 1u] = static_cast<uint8_t>(chosenEdidIdx);
        chosenOut = maxOutModes - 1u;
        foundChosen = true;
    }
    if (!foundChosen || n == 0u) {
        *outCount = 0u;
        *outChosen = 0u;
        return false;
    }
    *outCount = n;
    *outChosen = chosenOut;
    return true;
}

static inline bool selectDpPublishedModes(bool wantUp, bool panLive, bool panMatchesS1,
                                          bool s2Active, const EdidSummary &edid,
                                          int chosenEdidIdx,
                                          uint8_t trainedBwCode, uint8_t trainedLanes,
                                          uint8_t capBw, uint8_t capLn,
                                          uint32_t maxWidthPx, uint32_t maxTmdsKhz,
                                          uint32_t maxOutModes,
                                          uint8_t *outMap, uint32_t *outCount,
                                          uint32_t *outChosen) {
    return selectDpPublishedModesChecked(
        wantUp, panLive, panMatchesS1, s2Active, edid.modeCount, chosenEdidIdx,
        trainedLanes, capLn, maxOutModes, outMap, outCount, outChosen,
        [&](uint32_t idx) {
            return dpModeFitsAll(edid.modes[idx], edid, trainedBwCode, trainedLanes,
                                 maxWidthPx, maxTmdsKhz);
        },
        [&](uint32_t idx) {
            return dpModeFitsAll(edid.modes[idx], edid, capBw, capLn,
                                 maxWidthPx, maxTmdsKhz);
        });
}

static inline uint64_t dpModeScore(const DpTimingMode &m, bool placeholderEdid) {
    const bool hz60 = (m.vrefreshMhz >= 59000u && m.vrefreshMhz <= 61000u);
    const bool pref = placeholderEdid ? (m.hdisplay == 1920u && m.vdisplay == 1080u && hz60)
                                      : (m.preferred != 0u);
    return (pref ? (1ULL << 63) : 0ULL) |
           (hz60 ? (1ULL << 62) : 0ULL) |
           (static_cast<uint64_t>(m.hdisplay) * static_cast<uint64_t>(m.vdisplay) << 24) |
           (m.vrefreshMhz >> 8);
}

static inline int pickBestDpMode(const EdidSummary &edid, uint8_t bwCode, uint8_t lanes,
                                 uint32_t maxWidthPx, uint32_t maxTmdsKhz) {
    int best = -1;
    uint64_t bestKey = 0ULL;
    for (uint32_t i = 0; i < edid.modeCount; ++i) {
        if (!dpModeFitsAll(edid.modes[i], edid, bwCode, lanes, maxWidthPx, maxTmdsKhz)) continue;
        const uint64_t k = dpModeScore(edid.modes[i], edid.placeholder);
        if (k > bestKey) {
            bestKey = k;
            best = static_cast<int>(i);
        }
    }
    return best;
}

static inline int pickMinRateIdxForMode(uint32_t pclkKhz, int maxRateIdx, uint8_t lanes) {
    if (maxRateIdx < 0) return -1;
    if (maxRateIdx > 3) maxRateIdx = 3;
    for (int ri = 0; ri <= maxRateIdx; ++ri) {
        if (dpModeFitsLink(pclkKhz, kDpPllRates[ri].bwCode, lanes, 24u)) return ri;
    }
    return maxRateIdx;
}

// ---------------------------------------------------------------------------
// 11. DPU 13.0 INTF_0 Video Timing Builder (`dpu_hw_intf.c` + DP widebus)
// ---------------------------------------------------------------------------
struct DpoIntfTiming {
    uint32_t hsync;
    uint32_t vper;
    uint32_t vpw;
    uint32_t dhctl;
    uint32_t dvs;
    uint32_t dve;
    uint32_t avs;
    uint32_t ave;
    uint32_t pol;
    uint32_t cfg2;
    uint32_t ddhctl;
    uint32_t fetch;
};

static inline DpoIntfTiming computeDpoIntfTiming(uint16_t hdisplay, uint16_t hfpIn, uint16_t hsyncIn, uint16_t hbpIn,
                                                 uint16_t vdisplay, uint16_t vfpIn, uint16_t vsyncIn, uint16_t vbpIn,
                                                 uint8_t hsyncNeg, uint8_t vsyncNeg, bool wideBus) {
    DpoIntfTiming t = {};
    uint32_t w = hdisplay, hfp = hfpIn, hsw = hsyncIn, hbp = hbpIn;
    uint32_t h = vdisplay, vfp = vfpIn, vsw = vsyncIn, vbp = vbpIn;
    if (wideBus) {
        hbp += hfp;
        hfp = 0u;
        vbp += vfp;
        vfp = 0u;
        w   >>= 1;
        hbp >>= 1;
        hsw >>= 1;
    }
    const uint32_t hper = hsw + hbp + w + hfp;
    const uint32_t vper = vsw + vbp + h + vfp;
    const uint32_t hs   = hbp + hsw;
    const uint32_t dvs  = (vsw + vbp) * hper + hsw + hbp;
    const uint32_t dve  = (vper - vfp) * hper - 1u - hfp;

    t.hsync  = (hper << 16) | hsw;
    t.vper   = vper * hper;
    t.vpw    = vsw * hper;
    t.dhctl  = ((hs + w - 1u) << 16) | hs;
    t.dvs    = dvs;
    t.avs    = dvs;
    t.dve    = dve;
    t.ave    = dvs + h * hper - 1u;
    t.pol    = (static_cast<uint32_t>(vsyncNeg ? 1u : 0u) << 1) | static_cast<uint32_t>(hsyncNeg ? 1u : 0u);
    t.cfg2   = (1u << 4) | (wideBus ? 1u : 0u); // DATA_HCTL_EN | DATABUS_WIDEN
    t.ddhctl = t.dhctl;
    t.fetch  = 0u;
    if (vbp + vsw < 24u) {
        const uint32_t need  = 24u - (vbp + vsw);
        const uint32_t lines = (vfp < need) ? vfp : need;
        t.fetch = lines ? ((vper - lines) * hper + 1u) : 0u;
    }
    return t;
}

// ---------------------------------------------------------------------------
// 12. DP Audio SDP / InfoFrame / ACR / Safe-to-Exit Helpers (A6.2)
//     Verified against stock msm_drm.ko `dp_catalog_audio_config_acr` /
//     `dp_catalog_audio_enable` & UniXNU-iceland DPA1-3 (2ch 48kHz LPCM).
// ---------------------------------------------------------------------------
constexpr uint32_t kDpAudioHdrSt0    = 0xce020000u; // HB 00 02 00 01 (2ch audio stream) + parity
constexpr uint32_t kDpAudioHdrSt1    = 0x67010000u;
constexpr uint32_t kDpAudioHdrTs0    = 0x67010000u; // HB 00 01 17 44 (audio timestamp) + parity
constexpr uint32_t kDpAudioHdrTs1    = 0x33443517u;
constexpr uint32_t kDpAudioHdrIf0    = 0x84840000u; // HB 00 84 1b 44 (audio infoframe) + parity
constexpr uint32_t kDpAudioHdrIf1    = 0x3344d71bu;
constexpr uint32_t kDpAudioHdrCm0    = 0xd8050000u; // HB 00 05 0f 00 (copy management) + parity
constexpr uint32_t kDpAudioHdrCm1    = 0x00004b0fu;
constexpr uint32_t kDpAudioHdrIsrc0  = 0x71060000u; // HB 00 06 0f 00 (ISRC_1, HB3=0) + parity
constexpr uint32_t kDpAudioHdrIsrc1  = 0x00004b0fu;

static inline uint32_t dpAudioAcrReg(int rateIdx) {
    const uint32_t sel = (rateIdx <= 0) ? 0u : (rateIdx >= 3) ? 3u : static_cast<uint32_t>(rateIdx);
    return 0x80004100u | (sel << 4);
}

static inline uint32_t dpAudioSafeToExitLevel(uint8_t lanes) {
    if (lanes >= 4u) return 5u;
    if (lanes == 2u) return 8u;
    return 14u;
}

static inline uint32_t dpAudioSdpCfgVal(uint32_t curSdp, bool includeIsrc) {
    return curSdp | (1u << 1) | (1u << 2) | (1u << 5) | (includeIsrc ? (1u << 6) : 0u) | (1u << 20);
}

static inline void dpAudioSanitizeName(const char *edidName, char *out, size_t cap) {
    if (!out || cap == 0u) return;
    size_t n = 0u;
    bool hasLetter = false;
    bool allSame = true;
    if (edidName) {
        while (n + 1u < cap && edidName[n] != '\0') {
            const char c = edidName[n];
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) hasLetter = true;
            if (c != edidName[0]) allSame = false;
            n++;
        }
        while (n > 0u && edidName[n - 1u] == ' ') n--;
    }
    if (n >= 2u && hasLetter && !allSame) {
        for (size_t i = 0u; i < n; ++i) out[i] = edidName[i];
        out[n] = '\0';
        return;
    }
    static const char kDef[] = "DisplayPort";
    size_t j = 0u;
    while (j + 1u < cap && kDef[j] != '\0') { out[j] = kDef[j]; j++; }
    out[j] = '\0';
}

} // namespace opd2515_dp

#endif // OPD2515_DP_PROTO_H
