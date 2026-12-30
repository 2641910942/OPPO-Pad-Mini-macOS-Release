// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): DisplayPort Alt-Mode Driver
//   - S1 (enable=1): Read-only census + HPD + WAS4783 SBU arbitration + QMP Combo PHY v8 AUX + DPCD + EDID
//   - S2a (enable=2): 3nm DP PLL + DISPCC link/pixel0 + Mainlink Link Training (RBR/HBR/HBR2/HBR3) + DP TPG
//   - S2b (enable=3): S2a + DPU 13.0 CTL_1/DMA_0/LM_4/INTF_0 RAM 8-color-bar scanout
//   - S3  (enable=4): S2a + DPU 13.0 + Native macOS 27.3 dual display (`NativeLegacyDisplay`)
//
// Safety invariants (AGENTS.md):
//   - Default OFF at boot (enableMode=0); strictly ZERO boot-time MMIO or I2C writes.
//   - NEVER writes any DP interrupt enable mask (MDSS hwirq 12 is shared with built-in OLED).
//   - NEVER touches built-in BOE OLED (INTF_1 / CTL_0 / VIG_0..1) or resets USB3 SS when active.
//   - Uses shared mutex-protected bit-masked WAS4783 arbiter (mask 0x60) so USB 2.0 never drops.
//   - Gunyah EL2 ISV=1 safe MMIO + Gate A <= 512 B single-function stack budget (all large structs static).
#include "Opd2515Dp.h"
#include "Opd2515IdleDisplayProto.h"
#include "Opd2515DpProto.h"
#include "Opd2515DpWide.h"
#include "Opd2515FastChg.h"
#include "Opd2515Rproc.h"
#include "Opd2515Usb.h"

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
void sm8845_usbcon_register_cmd(int (*fn)(const char *line));
void sm8845_usbcon_register_reset_hook(void (*fn)(void));
void opd2515_audio_dp_set_present(int present, const char *name);
}

using namespace opd2515_dp;

namespace {

// ---- Gunyah EL2 ISV=1 Safe MMIO ----
__attribute__((noinline))
uint32_t mmioRd32(volatile uint8_t *base, uint32_t off) {
    uint32_t v = 0u;
    uintptr_t a = reinterpret_cast<uintptr_t>(base) + static_cast<uintptr_t>(off);
    __asm__ volatile("ldr %w0, [%1]\n\tdsb ld" : "=r"(v) : "r"(a) : "memory");
    return v;
}

__attribute__((noinline))
void mmioWr32(volatile uint8_t *base, uint32_t off, uint32_t v) {
    uintptr_t a = reinterpret_cast<uintptr_t>(base) + static_cast<uintptr_t>(off);
    __asm__ volatile("dsb st\n\tstr %w0, [%1]\n\tdsb sy" : : "r"(v), "r"(a) : "memory");
}

struct MmioWin {
    IOMemoryMap *map;
    volatile uint8_t *va;
    bool open(uint64_t phys, uint32_t size) {
        if (va) return true;
        IODeviceMemory *mem = IODeviceMemory::withRange(phys, size);
        if (!mem) return false;
        map = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
        mem->release();
        va = map ? reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress()) : nullptr;
        return va != nullptr;
    }
    void close() {
        if (map) { map->release(); map = nullptr; }
        va = nullptr;
    }
};

enum DpCmdMask : uint32_t {
    kDpCmdStatus    = 1u << 0,
    kDpCmdRegs      = 1u << 1,
    kDpCmdSbuRead   = 1u << 2,
    kDpCmdSbuNorm   = 1u << 3,
    kDpCmdSbuRev    = 1u << 4,
    kDpCmdSbuOff    = 1u << 5,
    kDpCmdReconcile = 1u << 6,
    kDpCmdSetMode   = 1u << 7,
    kDpCmdRetrain   = 1u << 8,
    kDpCmdAudioUp   = 1u << 9,
    kDpCmdWide      = 1u << 10,
    kDpCmdErrors    = 1u << 11,
};

struct PanSnap {
    uint8_t  port;
    uint8_t  orient;
    uint8_t  mux;
    uint8_t  pin;
    uint8_t  mode;
    bool     hpd;
    bool     irq;
    uint32_t rxCnt;
};

struct DpState {
    volatile uint32_t inited;
    IOLock           *lock;
    IOLock           *panLock;      // Leaf lock for `pan*` ONLY (never blocks PMIC-GLINK on `gDp.lock`)
    IOLock           *streamLock;
    thread_call_t     workCall;
    volatile uint32_t workRunning;
    volatile uint32_t pendingCmd;
    volatile int32_t  enableMode;   // 0=OFF, 1=S1, 2=S2a(TPG), 3=S2b(DPU bars), 4=S3(macOS)
    volatile uint32_t screenOff;    // 1 while display sleep active (Opd2515Buttons)
    volatile uint32_t s1Active;
    volatile uint32_t s2Active;
    volatile uint32_t dpuStreamOn;
    volatile uint32_t audioActive;
    uint32_t          rests;        // how often opd2515_dp_rest() ended everything (under lock)
    uint32_t          prevAudioCfg;
    uint32_t          prevAudioSdp;
    uint32_t          prevAudioSdp2;
    uint32_t          prevAudioAcr;
    uint32_t          prevAudioLevels;

    // Latest AltMode PAN (SVID 0xff01) state
    uint8_t           panPort;
    uint8_t           panOrient;    // 0=NONE, 1=NORMAL, 2=REVERSE
    uint8_t           panMux;       // 0=NONE, 1=USB, 2=DP4L, 3=USB+DP2L
    uint8_t           panPin;
    uint8_t           panMode;      // 0=USB, 1=DP4L, 2=USB+DP2L
    bool              panHpd;
    bool              panIrq;
    uint32_t          panRxCnt;
    volatile uint64_t lastLinkChangeMs;

    // Saved hardware values for clean S1 undo
    bool              savedDispAuxClk;
    uint32_t          prevDispAuxCbcr;
    uint32_t          prevDispAuxRcgCfg;
    bool              savedGccAux;
    uint32_t          prevGccAuxCbcr;
    uint32_t          prevGccComAuxCbcr;
    uint32_t          prevTcsrClkref;
    bool              savedQmpCom;
    uint32_t          prevComMode;
    uint32_t          prevComPd;
    uint32_t          prevComTypec;
    uint32_t          prevComOvrd;
    bool              savedAuxCtrl;
    uint32_t          prevAuxCtrl;
    uint32_t          prevAuxTimeout;
    uint32_t          prevAuxLimits;
    bool              sbuEnabled;
    bool              sbuReverse;
    bool              s1Combo;

    // Saved S2 clock/PHY/stream state
    volatile uint32_t linkClkOn;
    volatile uint32_t pixelClkOn;
    uint32_t          prevLinkCbcr;
    uint32_t          prevLinkIntfCbcr;
    uint32_t          prevLinkRcgCfg;
    uint32_t          prevPixelCbcr;
    uint32_t          prevPixelRcgCfg;

    // Active S2 link & mode state
    int               trainedRateIdx; // 0=RBR, 1=HBR, 2=HBR2, 3=HBR3
    int               maxTrainableRateIdx; // -1 = unclamped; clamped on rate/lane fallback
    uint8_t           trainedLanes;
    uint8_t           trainSwing;
    uint8_t           trainPre;
    uint8_t           trainTps;
    uint8_t           trainTries;
    bool              pllLocked;
    bool              tpgOn;
    uint32_t          tmdsMaxKhz;
    int               chosenEdidIdx;
    volatile uint64_t pendingModeReq; // (uint64_t(linkSeq) << 32) | edidIdx; 0 = none
    uint32_t          linkSeq;

    // Published link contract (seqcount-protected by lkGen; odd = write in progress)
    volatile uint32_t lkGen;
    uint8_t           linkMap[OPD2515_DP_LINK_MODES];
    Opd2515DpLink     lk;

    // MMIO windows (opened lazily on first command / bringup)
    MmioWin           wDispcc;
    MmioWin           wQmp;
    MmioWin           wDp;
    MmioWin           wGccDisp;
    MmioWin           wGccUsb3;
    MmioWin           wGccPhy;
    MmioWin           wTcsr;

    // Live S1 results (static buffers to keep stack < 512 B)
    uint32_t          auxXfers;
    uint32_t          auxLastErr;
    uint32_t          auxLastIntr;
    uint32_t          auxLastPhyInt;
    uint8_t           wasSt1;
    uint8_t           dpcdRaw[16];
    uint8_t           dpcdExt[16];
    uint8_t           dpcdLinkSt[8];
    uint8_t           dpcdBranch[16];
    bool              haveExtCaps;
    bool              haveLinkSt;
    DpcdCaps          dpcd;
    uint8_t           edidBuf[OPD2515_DP_EDID_MAX];
    uint32_t          edidLen;
    EdidSummary       edid;
    char              lastStage[32];
    char              statusTmp[320];

    // Wide modes (Opd2515DpWide.h). With the setting off the plan is "one mixer, old bus" and the rest stays zero.
    volatile uint32_t      wideLevel;
    opd2515_dpwide::Limits limits;          // that mode's, for the list macOS gets: the mode on the link must be in it
    opd2515_dpwide::Plan   plan;            // of the mode on the link
    opd2515_dpwide::Extras extras;
    uint32_t               segmentFails;
    uint32_t               refused[opd2515_dpwide::kWhyCount];   // the screen's modes by verdict, from the last publication
    uint32_t               switchBack;      // a mode switch ended in the old mode because the link was not good enough
    uint8_t                sinkDsc, sinkFec, sinkVscSdp;

    // Link errors, counted by the screen, collected by `dp errors`
    uint32_t               symErr[4];
    uint32_t               errReads, errAuxFails, errLaneLost;
};

DpState gDp;

PanSnap snapPan() {
    PanSnap s = {};
    IOLock *lk = gDp.panLock;
    if (lk) IOLockLock(lk);
    s.port   = gDp.panPort;
    s.orient = gDp.panOrient;
    s.mux    = gDp.panMux;
    s.pin    = gDp.panPin;
    s.mode   = gDp.panMode;
    s.hpd    = gDp.panHpd;
    s.irq    = gDp.panIrq;
    s.rxCnt  = gDp.panRxCnt;
    if (lk) IOLockUnlock(lk);
    return s;
}

inline bool isPanLive(const PanSnap &p) {
    return p.orient != 0u && p.pin != 0u && p.hpd;
}

inline bool wantComboNow(const PanSnap &p) {
    return dpEffectiveWantCombo(p.mode, opd2515_usb_is_ss_host_active() != 0);
}

inline bool s1HasStateNow() {
    return (__atomic_load_n(&gDp.s1Active, __ATOMIC_ACQUIRE) != 0u) || gDp.savedQmpCom || gDp.sbuEnabled;
}

inline bool s1NeedsRebuildNow(const PanSnap &p) {
    return dpNeedsS1RebuildForPan(s1HasStateNow(), gDp.sbuReverse, gDp.s1Combo,
                                  p.orient, p.mode, opd2515_usb_is_ss_host_active() != 0);
}

bool shouldAbortDpTrain(bool reverseOrient) {
    const PanSnap p = snapPan();
    return dpShouldAbortTrain(isPanLive(p), p.orient == 2u, wantComboNow(p),
                              s1HasStateNow(), gDp.sbuReverse, gDp.s1Combo, reverseOrient,
                              __atomic_load_n(&gDp.screenOff, __ATOMIC_ACQUIRE) != 0u,
                              __atomic_load_n(&gDp.enableMode, __ATOMIC_ACQUIRE));
}

__attribute__((noinline))
uint64_t dpNowMs() {
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

__attribute__((noinline))
bool ensureWindows() {
    bool ok = gDp.wDispcc.open(kDispccPhys, kDispccSize);
    ok = ok && gDp.wQmp.open(kQmpBasePhys, kQmpFullSize);
    ok = ok && gDp.wDp.open(kDpCtrlPhys, kDpCtrlSize);
    ok = ok && gDp.wGccDisp.open(kGccDispAhbCbcr & ~0xfffULL, 0x1000u);
    ok = ok && gDp.wGccUsb3.open(kGccUsb3AuxCbcr & ~0xfffULL, 0x1000u);
    ok = ok && gDp.wGccPhy.open(kGccUsb3PhyBcr & ~0xfffULL, 0x1000u);
    ok = ok && gDp.wTcsr.open(kTcsrUsb3Clkref & ~0xfffULL, 0x1000u);
    return ok;
}

__attribute__((noinline))
bool waitBits(volatile uint8_t *base, uint32_t off, uint32_t mask, uint32_t want,
              uint32_t limitUs, uint32_t stepUs) {
    for (uint32_t t = 0u; ; t += stepUs) {
        if ((mmioRd32(base, off) & mask) == want) return true;
        if (t >= limitUs) return false;
        IODelay(stepUs);
    }
}

__attribute__((noinline))
bool waitCbcrOn(volatile uint8_t *base, uint32_t off) {
    return waitBits(base, off, kCbcrClkOffBit, 0u, 4000u, 20u);
}

__attribute__((noinline))
void setStage(const char *s) {
    if (!s) s = "-";
    size_t i = 0u;
    for (; i + 1u < sizeof(gDp.lastStage) && s[i]; ++i) gDp.lastStage[i] = s[i];
    gDp.lastStage[i] = '\0';
}

// The setting, and with it on the display clock as the hardware has it now. Off, or with the screen off, nothing is read: the display's
// clock block may be without power then. The caller holds the lock, and the power goes only after opd2515_dp_rest() had it.
__attribute__((noinline))
opd2515_dpwide::Limits wideLimits() {
    opd2515_dpwide::Limits l = { __atomic_load_n(&gDp.wideLevel, __ATOMIC_ACQUIRE), 0u };
    if (l.level != opd2515_dpwide::kOff && gDp.wDispcc.va && __atomic_load_n(&gDp.screenOff, __ATOMIC_ACQUIRE) == 0u) {
        l.mdpKhz = opd2515_dpwide::mdpClockKhz(mmioRd32(gDp.wDispcc.va, kCcPll0L), mmioRd32(gDp.wDispcc.va, kCcPll0Alpha), mmioRd32(gDp.wDispcc.va, kCcMdpRcgCfg));
    }
    return l;
}

// The most the link can do with this screen and cable: rate index and lanes.
__attribute__((noinline))
void linkCapability(int *rateIdx, uint8_t *lanes) {
    const PanSnap pan = snapPan();
    int ri = findDpPllRateIndex(gDp.dpcd.maxBwCode);
    if (ri < 0) ri = 1;
    if (gDp.maxTrainableRateIdx >= 0 && gDp.maxTrainableRateIdx < ri) {
        ri = gDp.maxTrainableRateIdx;
    }
    *rateIdx = ri;
    *lanes   = dpEffectiveMaxLanes(pan.mode, gDp.s1Combo, gDp.dpcd.maxLanes);
}

// ---- Pure Read-Only Gated Census (`dp regs`) ----
__attribute__((noinline))
void dumpRegsRo() {
    if (!ensureWindows()) {
        sm8845_usbcon_printf("[dp] regs: MMIO map failed\r\n");
        return;
    }
    const uint32_t gccDispAhb = mmioRd32(gDp.wGccDisp.va, static_cast<uint32_t>(kGccDispAhbCbcr & 0xfffu));
    const uint32_t gccAux     = mmioRd32(gDp.wGccUsb3.va, static_cast<uint32_t>(kGccUsb3AuxCbcr & 0xfffu));
    const uint32_t gccComAux  = mmioRd32(gDp.wGccUsb3.va, static_cast<uint32_t>(kGccUsb3ComAuxCbcr & 0xfffu));
    const uint32_t gccPipe    = mmioRd32(gDp.wGccUsb3.va, static_cast<uint32_t>(kGccUsb3PipeCbcr & 0xfffu));
    const uint32_t phyGdsc    = mmioRd32(gDp.wGccPhy.va,  static_cast<uint32_t>(kGccUsb3PhyGdsc & 0xfffu));
    const uint32_t tcsrRef    = mmioRd32(gDp.wTcsr.va,    static_cast<uint32_t>(kTcsrUsb3Clkref & 0xfffu));
    sm8845_usbcon_printf("[dp] gcc:    disp_ahb=0x%08x phy_gdsc=0x%08x(on=%u) aux=0x%08x com_aux=0x%08x pipe=0x%08x tcsr=0x%08x\r\n",
                         gccDispAhb, phyGdsc, (phyGdsc & kGdscPwrOnBit) ? 1u : 0u,
                         gccAux, gccComAux, gccPipe, tcsrRef);

    const uint32_t mdssGdsc = mmioRd32(gDp.wDispcc.va, kCcMdssGdsc);
    const uint32_t ccAhb    = mmioRd32(gDp.wDispcc.va, kCcAhbCbcr);
    const uint32_t ccMdp    = mmioRd32(gDp.wDispcc.va, kCcMdpCbcr);
    const uint32_t ccAux    = mmioRd32(gDp.wDispcc.va, kCcDptx0AuxCbcr);
    const uint32_t ccLink   = mmioRd32(gDp.wDispcc.va, kCcDptx0LinkCbcr);
    const uint32_t ccLIntf  = mmioRd32(gDp.wDispcc.va, kCcDptx0LinkIntfCbcr);
    const uint32_t ccPix0   = mmioRd32(gDp.wDispcc.va, kCcDptx0Pixel0Cbcr);
    sm8845_usbcon_printf("[dp] dispcc: mdss_gdsc=0x%08x(on=%u) ahb=0x%08x mdp=0x%08x aux=0x%08x link=0x%08x lintf=0x%08x pix0=0x%08x\r\n",
                         mdssGdsc, (mdssGdsc & kGdscPwrOnBit) ? 1u : 0u,
                         ccAhb, ccMdp, ccAux, ccLink, ccLIntf, ccPix0);

    if (phyGdsc & kGdscPwrOnBit) {
        const uint32_t mode  = mmioRd32(gDp.wQmp.va, kQmpOffCom + kComPhyModeCtrl);
        const uint32_t pd    = mmioRd32(gDp.wQmp.va, kQmpOffCom + kComPwrDownCtrl);
        const uint32_t tc    = mmioRd32(gDp.wQmp.va, kQmpOffCom + kComTypecCtrl);
        const uint32_t ovrd  = mmioRd32(gDp.wQmp.va, kQmpOffCom + kComResetOvrdCtrl);
        const uint32_t pPd   = mmioRd32(gDp.wQmp.va, kQmpOffDpPhy + kPhyPdCtl);
        const uint32_t pMode = mmioRd32(gDp.wQmp.va, kQmpOffDpPhy + kPhyMode);
        const uint32_t pSt   = mmioRd32(gDp.wQmp.va, kQmpOffDpPhy + kPhyStatus);
        const uint32_t cmn   = mmioRd32(gDp.wQmp.va, kQmpOffDpPll + kSerdesCmnStatus);
        const uint32_t crdy  = mmioRd32(gDp.wQmp.va, kQmpOffDpPll + kSerdesCReadyStatus);
        sm8845_usbcon_printf("[dp] qmp:    com(mode=0x%x pd=0x%x tc=0x%x ovrd=0x%x) phy(pd=0x%x mode=0x%x st=0x%x cmn=0x%x crdy=0x%x)\r\n",
                             mode, pd, tc, ovrd, pPd, pMode, pSt, cmn & 0xffu, crdy & 0xffu);
    } else {
        sm8845_usbcon_printf("[dp] qmp:    not clocked (phy_gdsc OFF)\r\n");
    }

    if ((mdssGdsc & kGdscPwrOnBit) && ((ccAhb & kCbcrClkOffBit) == 0u) && ((ccAux & kCbcrClkOffBit) == 0u)) {
        const uint32_t hwv  = mmioRd32(gDp.wDp.va, kDpOffAhb + kDpHwVersion);
        const uint32_t intr = mmioRd32(gDp.wDp.va, kDpOffAhb + kDpIntrStatus);
        const uint32_t intr2 = mmioRd32(gDp.wDp.va, kDpOffAhb + kDpIntrStatus2);
        const uint32_t actl = mmioRd32(gDp.wDp.va, kDpOffAux + kAuxCtrl);
        sm8845_usbcon_printf("[dp] ctrl:   hwver=0x%08x intr=0x%08x intr2=0x%08x aux_ctrl=0x%x\r\n",
                             hwv, intr, intr2, actl);
        if ((ccLink & kCbcrClkOffBit) == 0u && (ccLIntf & kCbcrClkOffBit) == 0u) {
            sm8845_usbcon_printf("[dp] link:   ml_ctrl=0x%08x state=0x%08x cfg=0x%08x ready=0x%08x tu=0x%x vb=0x%08x\r\n",
                                 mmioRd32(gDp.wDp.va, kDpOffLink + kLinkMainlinkCtrl),
                                 mmioRd32(gDp.wDp.va, kDpOffLink + kLinkStateCtrl),
                                 mmioRd32(gDp.wDp.va, kDpOffLink + kLinkConfigCtrl),
                                 mmioRd32(gDp.wDp.va, kDpOffLink + kLinkMainlinkReady),
                                 mmioRd32(gDp.wDp.va, kDpOffLink + kLinkTu),
                                 mmioRd32(gDp.wDp.va, kDpOffLink + kLinkValidBoundary));
        }
        if ((ccPix0 & kCbcrClkOffBit) == 0u) {
            sm8845_usbcon_printf("[dp] p0:     bist=0x%x te=0x%x intf_cfg=0x%x tpg=0x%x\r\n",
                                 mmioRd32(gDp.wDp.va, kDpOffP0 + kP0BistEn),
                                 mmioRd32(gDp.wDp.va, kDpOffP0 + kP0TimingEngineEn),
                                 mmioRd32(gDp.wDp.va, kDpOffP0 + kP0IntfConfig),
                                 mmioRd32(gDp.wDp.va, kDpOffP0 + kP0TpgMainCtrl));
        }
    } else {
        sm8845_usbcon_printf("[dp] ctrl:   not clocked (dptx0_aux OFF)\r\n");
    }

    uint8_t r00 = 0, r04 = 0, r05 = 0, r06 = 0, r07 = 0;
    const int wrc = opd2515_was4783_read_regs(&r00, &r04, &r05, &r06, &r07);
    sm8845_usbcon_printf("[dp] was4783: rc=%d id=0x%02x en=0x%02x sel=0x%02x st0=0x%02x st1=0x%02x\r\n",
                         wrc, r00, r04, r05, r06, r07);
}

// ---- Polled DP AUX Transfer (zero interrupt-enable writes) ----
__attribute__((noinline))
uint32_t auxXferRaw(bool native, bool read, bool noStop, uint32_t addr, uint8_t *buf, uint32_t len) {
    volatile uint8_t *dp = gDp.wDp.va;
    volatile uint8_t *qmp = gDp.wQmp.va;
    if (!dp || !qmp || len == 0u || len > 16u) return 1u << 31;

    uint32_t st = mmioRd32(dp, kDpOffAhb + kDpIntrStatus);
    if (st & kDpIntrStatus1Mask) {
        mmioWr32(dp, kDpOffAhb + kDpIntrStatus, ((st & kDpIntrStatus1Mask) << 1) | (st & kDpIntrEnables1Mask));
    }

    gDp.auxXfers++;
    const uint8_t h0 = static_cast<uint8_t>(((addr >> 16) & 0x0fu) | (read ? 0x10u : 0x00u));
    const uint8_t h1 = static_cast<uint8_t>((addr >> 8) & 0xffu);
    const uint8_t h2 = static_cast<uint8_t>(addr & 0xffu);
    const uint8_t h3 = static_cast<uint8_t>(len - 1u);
    const uint8_t hdr[4] = { h0, h1, h2, h3 };
    const uint32_t total = 4u + (read ? 0u : len);

    for (uint32_t i = 0u; i < total; ++i) {
        const uint8_t byteVal = (i < 4u) ? hdr[i] : buf[i - 4u];
        const uint32_t word = (static_cast<uint32_t>(byteVal) << 8) | ((i == 0u) ? 0x80000000u : 0u);
        mmioWr32(dp, kDpOffAux + kAuxData, word);
    }

    mmioWr32(dp, kDpOffAux + kAuxTransCtrl, 0u);
    (void)mmioRd32(dp, kDpOffAux + kAuxPhyIntStatus);
    mmioWr32(dp, kDpOffAux + kAuxPhyIntClear, 0x1fu);
    mmioWr32(dp, kDpOffAux + kAuxPhyIntClear, 0x9fu);
    mmioWr32(dp, kDpOffAux + kAuxPhyIntClear, 0x00u);
    mmioWr32(qmp, kQmpOffDpPhy + kPhyAuxIntClear, 0x1fu);
    mmioWr32(qmp, kQmpOffDpPhy + kPhyAuxIntClear, 0x9fu);
    mmioWr32(qmp, kQmpOffDpPhy + kPhyAuxIntClear, 0x00u);

    mmioWr32(dp, kDpOffAux + kAuxTransCtrl, buildDpAuxTransCtrl(native, read, noStop));

    uint32_t raw = 0u;
    st = 0u;
    for (uint32_t t = 0u; t < 5000u; ++t) { // up to 50 ms in 10 us steps
        raw = mmioRd32(dp, kDpOffAhb + kDpIntrStatus);
        st = raw & kDpIntrStatus1Mask;
        if (st != 0u) break;
        IODelay(10);
    }
    gDp.auxLastIntr   = raw;
    gDp.auxLastPhyInt = mmioRd32(qmp, kQmpOffDpPhy + kPhyAuxIntStatus);
    if (st != 0u) {
        mmioWr32(dp, kDpOffAhb + kDpIntrStatus, (st << 1) | (raw & kDpIntrEnables1Mask));
    }
    if (st & kDpIntrAuxError) {
        (void)mmioRd32(dp, kDpOffAux + kAuxPhyIntStatus);
        mmioWr32(dp, kDpOffAux + kAuxPhyIntClear, 0x1fu);
        mmioWr32(dp, kDpOffAux + kAuxPhyIntClear, 0x9fu);
        mmioWr32(dp, kDpOffAux + kAuxPhyIntClear, 0x00u);
        mmioWr32(qmp, kQmpOffDpPhy + kPhyAuxIntClear, 0x1fu);
        mmioWr32(qmp, kQmpOffDpPhy + kPhyAuxIntClear, 0x9fu);
        mmioWr32(qmp, kQmpOffDpPhy + kPhyAuxIntClear, 0x00u);
    }
    if (st == 0u || (st & ~kDpIntrAuxDone) != 0u) {
        gDp.auxLastErr = st ? st : (1u << 31);
        return gDp.auxLastErr;
    }

    if (read) {
        mmioWr32(dp, kDpOffAux + kAuxTransCtrl, mmioRd32(dp, kDpOffAux + kAuxTransCtrl) & ~kAuxTransGo);
        mmioWr32(dp, kDpOffAux + kAuxData, 0x80000001u);
        (void)mmioRd32(dp, kDpOffAux + kAuxData); // discard reply command byte
        for (uint32_t i = 0u; i < len; ++i) {
            const uint32_t v = mmioRd32(dp, kDpOffAux + kAuxData);
            buf[i] = static_cast<uint8_t>((v >> 8) & 0xffu);
            if (((v >> 16) & 0xffu) != i) {
                gDp.auxLastErr = 1u << 30;
                return gDp.auxLastErr;
            }
        }
    }
    gDp.auxLastErr = 0u;
    return 0u;
}

__attribute__((noinline))
uint32_t auxTry(bool native, bool read, bool noStop, uint32_t addr, uint8_t *buf, uint32_t len, uint32_t tries) {
    uint32_t rc = 0u;
    for (uint32_t i = 0u; i < tries; ++i) {
        rc = auxXferRaw(native, read, noStop, addr, buf, len);
        if (rc == 0u) return 0u;
        if ((rc & (kDpIntrRetryMask | (1u << 31))) == 0u) return rc;
        IODelay(600);
    }
    return rc;
}

// EDID I2C-over-AUX adapters for the shared robust block reader (Opd2515DpProto.h).
struct DpEdidReadCtx {
    uint32_t hpdAborts;
};

bool dpEdidWriteSegment(void *ctx, uint8_t seg, bool noStop, uint32_t tries) {
    (void)ctx;
    return auxTry(false, false, noStop, 0x30u, &seg, 1u, tries) == 0u;
}

bool dpEdidWriteOffset(void *ctx, uint8_t off, bool noStop, uint32_t tries) {
    (void)ctx;
    return auxTry(false, false, noStop, 0x50u, &off, 1u, tries) == 0u;
}

bool dpEdidRead16(void *ctx, uint8_t *dst, bool noStop, uint32_t tries) {
    (void)ctx;
    return auxTry(false, true, noStop, 0x50u, dst, 16u, tries) == 0u;
}

bool dpEdidDelayMs(void *ctx, uint32_t ms) {
    // s1RunProbeLocked() runs with gDp.lock held; release it during retry backoff so
    // altmode/HPD/status work is not blocked, then reacquire and verify HPD is still high.
    const uint32_t rests = gDp.rests;
    IOLockUnlock(gDp.lock);
    IOSleep(ms);
    IOLockLock(gDp.lock);
    // A system sleep may have ended everything meanwhile, before the display loses its power.
    const bool hpdOk = isPanLive(snapPan()) && gDp.rests == rests;
    if (!hpdOk) {
        DpEdidReadCtx *c = static_cast<DpEdidReadCtx *>(ctx);
        if (c) c->hpdAborts++;
    }
    return hpdOk;
}

__attribute__((noinline))
uint32_t dpcdWriteBytes(uint32_t addr, const uint8_t *data, uint32_t len) {
    uint8_t tmp[16];
    if (!data || len == 0u || len > 16u) return 1u << 31;
    memcpy(tmp, data, len);
    return auxTry(true, false, false, addr, tmp, len, 8u);
}

__attribute__((noinline))
uint32_t dpcdWrite1(uint32_t addr, uint8_t val) {
    return dpcdWriteBytes(addr, &val, 1u);
}

__attribute__((noinline))
bool waitIntr2Bit(uint32_t bit, uint32_t msLimit) {
    volatile uint8_t *dp = gDp.wDp.va;
    if (!dp) return false;
    for (uint32_t t = 0u; t <= msLimit; ++t) {
        const uint32_t v = mmioRd32(dp, kDpOffAhb + kDpIntrStatus2);
        if (v & bit) {
            mmioWr32(dp, kDpOffAhb + kDpIntrStatus2, (bit << 1) | (v & kDpIntr2EnablesMask));
            return true;
        }
        IOSleep(1);
    }
    return false;
}

void queueDpCmd(uint32_t bits);

// ---- Link Contract Publication (seqcount protected) ----
__attribute__((noinline))
void publishLinkLocked(bool up, const char *why) {
    __atomic_fetch_add(&gDp.lkGen, 1u, __ATOMIC_ACQ_REL); // odd = writing
    memset(&gDp.lk, 0, sizeof(gDp.lk));
    const PanSnap pan = snapPan();
    const bool panLive = isPanLive(pan);
    const bool panMatchesS1 = !s1NeedsRebuildNow(pan);
    const bool s2Up = (__atomic_load_n(&gDp.s2Active, __ATOMIC_ACQUIRE) != 0u);
    gDp.linkSeq++;
    if (gDp.linkSeq == 0u) gDp.linkSeq = 1u;
    gDp.lk.seq = gDp.linkSeq;
    gDp.lk.hpd = panLive ? 1u : 0u;

    if (up && panLive && panMatchesS1 && s2Up && gDp.trainedRateIdx >= 0 && gDp.trainedRateIdx < 4 &&
        gDp.chosenEdidIdx >= 0 && static_cast<uint32_t>(gDp.chosenEdidIdx) < gDp.edid.modeCount) {
        const DpPllRateCfg &rc = kDpPllRates[gDp.trainedRateIdx];
        const opd2515_dpwide::Limits lim = gDp.limits;
        memset(gDp.refused, 0, sizeof(gDp.refused));
        const uint8_t capBw = dpEffectivePublishBwCode(gDp.dpcd.maxBwCode,
                                                       gDp.maxTrainableRateIdx, rc.bwCode);
        const uint8_t capLn = dpEffectivePublishLaneCap(pan.mode, gDp.dpcd.maxLanes, gDp.trainedLanes, gDp.s1Combo);
        uint32_t n = 0u;
        uint32_t chosenOut = 0u;
        const bool pubOk = selectDpPublishedModesChecked(
            true, panLive, panMatchesS1, s2Up, gDp.edid.modeCount, gDp.chosenEdidIdx,
            gDp.trainedLanes, capLn, OPD2515_DP_LINK_MODES,
            gDp.linkMap, &n, &chosenOut,
            [&](uint32_t idx) {
                return opd2515_dpwide::checkMode(
                           gDp.edid.modes[idx], gDp.edid, rc.bwCode, gDp.trainedLanes,
                           gDp.tmdsMaxKhz, lim) == opd2515_dpwide::kFits;
            },
            [&](uint32_t idx) {
                const opd2515_dpwide::Why verdict = opd2515_dpwide::checkMode(
                    gDp.edid.modes[idx], gDp.edid, capBw, capLn, gDp.tmdsMaxKhz, lim);
                if (lim.level != opd2515_dpwide::kOff) gDp.refused[verdict]++;
                return verdict == opd2515_dpwide::kFits;
            });
        if (pubOk) {
            gDp.lk.up      = 1u;
            gDp.lk.wideBus = gDp.plan.wideBus ? 1u : 0u;
            gDp.lk.mixers  = gDp.plan.mixers;
            gDp.lk.lanes   = gDp.trainedLanes;
            gDp.lk.rateKhz = rc.linkKhz;
            const uint64_t linkMaxPclk = (static_cast<uint64_t>(rc.linkKhz) * gDp.trainedLanes * 8ULL * 994ULL) / 24000ULL;
            gDp.lk.maxPclkKhz = static_cast<uint32_t>(linkMaxPclk);
            if (gDp.tmdsMaxKhz && gDp.tmdsMaxKhz < gDp.lk.maxPclkKhz) gDp.lk.maxPclkKhz = gDp.tmdsMaxKhz;

            for (uint32_t k = 0u; k < n; ++k) {
                const DpTimingMode &em = gDp.edid.modes[gDp.linkMap[k]];
                Opd2515DpMode &dm = gDp.lk.modes[k];
                dm.pclkKhz     = em.pclkKhz;
                dm.vrefreshMhz = em.vrefreshMhz;
                dm.hdisplay    = em.hdisplay;
                dm.hfp         = em.hfp;
                dm.hsync       = em.hsync;
                dm.hbp         = em.hbp;
                dm.vdisplay    = em.vdisplay;
                dm.vfp         = em.vfp;
                dm.vsync       = em.vsync;
                dm.vbp         = em.vbp;
                dm.hsyncNeg    = em.hsyncNeg;
                dm.vsyncNeg    = em.vsyncNeg;
                dm.preferred   = em.preferred;
                dm.interlaced  = em.interlaced;
            }
            gDp.lk.nModes  = n;
            gDp.lk.chosen  = chosenOut;
            gDp.lk.edidLen = sanitizePublishedEdid(gDp.edidBuf, gDp.edidLen, gDp.lk.edid);
        } else {
            memset(gDp.refused, 0, sizeof(gDp.refused));
        }
    }

    __atomic_fetch_add(&gDp.lkGen, 1u, __ATOMIC_ACQ_REL); // even = ready
    sm8845_usbcon_printf("[dp] link publish: up=%u seq=%u modes=%u chosen=%u (%s)\r\n",
                         gDp.lk.up, gDp.lk.seq, gDp.lk.nModes, gDp.lk.chosen, why ? why : "-");
}

// ---- A6.2 DP Audio SDP / InfoFrame / ACR + ADSP DISPLAY_PORT-RX-0 + CoreAudio Device ----
__attribute__((noinline))
void s2AudioOffLocked(const char *why) {
    if (__atomic_load_n(&gDp.audioActive, __ATOMIC_ACQUIRE) == 0u) return;
    // Strict shutdown order (AGENTS / A6.2):
    //   1. Stop & close ADSP DISPLAY_PORT-RX-0 graphs
    //   2. Stop IO & terminate macOS DisplayPort IOAudio2Device (falls back to built-in Speakers)
    //   3. Disable DP controller AUDIO_CFG bit 0 & restore SDP/ACR/levels regs
    opd2515_rproc_dp_audio_allow(0);
    opd2515_audio_dp_set_present(0, nullptr);
    if (gDp.wDp.va && __atomic_load_n(&gDp.linkClkOn, __ATOMIC_ACQUIRE) != 0u) {
        volatile uint8_t *dp = gDp.wDp.va;
        mmioWr32(dp, kDpOffLink + kLinkAudioCfg, mmioRd32(dp, kDpOffLink + kLinkAudioCfg) & ~1u);
        mmioWr32(dp, kDpOffLink + kLinkAudioSdp, gDp.prevAudioSdp);
        mmioWr32(dp, kDpOffLink + kLinkAudioSdp2, gDp.prevAudioSdp2);
        mmioWr32(dp, kDpOffLink + kLinkAudioAcr, gDp.prevAudioAcr);
        mmioWr32(dp, kDpOffLink + kLinkMainlinkLevels, gDp.prevAudioLevels);
    }
    __atomic_store_n(&gDp.audioActive, 0u, __ATOMIC_RELEASE);
    sm8845_usbcon_printf("[dp] audio: OFF (%s)\r\n", why ? why : "-");
}

__attribute__((noinline))
void s2AudioOnLocked(const char *why) {
    if (__atomic_load_n(&gDp.audioActive, __ATOMIC_ACQUIRE) != 0u) return;
    if (__atomic_load_n(&gDp.s2Active, __ATOMIC_ACQUIRE) == 0u ||
        __atomic_load_n(&gDp.dpuStreamOn, __ATOMIC_ACQUIRE) == 0u ||
        __atomic_load_n(&gDp.linkClkOn, __ATOMIC_ACQUIRE) == 0u ||
        __atomic_load_n(&gDp.pixelClkOn, __ATOMIC_ACQUIRE) == 0u || !gDp.wDp.va) {
        return;
    }
    if (!gDp.edid.basicAudio) {
        sm8845_usbcon_printf("[dp] audio: skipped (sink EDID basicAudio=0)\r\n");
        return;
    }
    volatile uint8_t *dp = gDp.wDp.va;
    const uint32_t curSdp    = mmioRd32(dp, kDpOffLink + kLinkAudioSdp);
    const uint32_t curSdp2   = mmioRd32(dp, kDpOffLink + kLinkAudioSdp2);
    const uint32_t curAcr    = mmioRd32(dp, kDpOffLink + kLinkAudioAcr);
    const uint32_t curLevels = mmioRd32(dp, kDpOffLink + kLinkMainlinkLevels);
    const uint32_t curCfg    = mmioRd32(dp, kDpOffLink + kLinkAudioCfg);
    const bool isrcZero      = (((mmioRd32(dp, kDpOffLink + kLinkAudioIsrc0 + 4u) >> 16) & 0xffu) == 0u);
    gDp.prevAudioCfg    = curCfg;
    gDp.prevAudioSdp    = curSdp;
    gDp.prevAudioSdp2   = curSdp2;
    gDp.prevAudioAcr    = curAcr;
    gDp.prevAudioLevels = curLevels;

    const uint32_t acrVal = dpAudioAcrReg(gDp.trainedRateIdx);
    const uint32_t sfe    = dpAudioSafeToExitLevel(gDp.trainedLanes);
    // msm_dp_audio_prepare order: SDP_CFG -> headers -> ACR -> safe-to-exit -> AUDIO_CFG bit 0
    mmioWr32(dp, kDpOffLink + kLinkAudioSdp,  dpAudioSdpCfgVal(curSdp, isrcZero));
    mmioWr32(dp, kDpOffLink + kLinkAudioSdp2, curSdp2 & ~3u);
    mmioWr32(dp, kDpOffLink + kLinkAudioSt0,      kDpAudioHdrSt0);
    mmioWr32(dp, kDpOffLink + kLinkAudioSt0 + 4u, kDpAudioHdrSt1);
    mmioWr32(dp, kDpOffLink + kLinkAudioTs0,      kDpAudioHdrTs0);
    mmioWr32(dp, kDpOffLink + kLinkAudioTs0 + 4u, kDpAudioHdrTs1);
    mmioWr32(dp, kDpOffLink + kLinkAudioIf0,      kDpAudioHdrIf0);
    mmioWr32(dp, kDpOffLink + kLinkAudioIf0 + 4u, kDpAudioHdrIf1);
    mmioWr32(dp, kDpOffLink + kLinkAudioCm0,      kDpAudioHdrCm0);
    mmioWr32(dp, kDpOffLink + kLinkAudioCm0 + 4u, kDpAudioHdrCm1);
    if (isrcZero) {
        mmioWr32(dp, kDpOffLink + kLinkAudioIsrc0,      kDpAudioHdrIsrc0);
        mmioWr32(dp, kDpOffLink + kLinkAudioIsrc0 + 4u, kDpAudioHdrIsrc1);
    }
    mmioWr32(dp, kDpOffLink + kLinkAudioAcr,       acrVal);
    mmioWr32(dp, kDpOffLink + kLinkMainlinkLevels, (curLevels & 0xfe0u) | sfe);
    mmioWr32(dp, kDpOffLink + kLinkAudioCfg,       curCfg | 1u);
    __atomic_store_n(&gDp.audioActive, 1u, __ATOMIC_RELEASE);

    char nm[32];
    dpAudioSanitizeName(gDp.edid.name, nm, sizeof(nm));
    opd2515_rproc_dp_audio_allow(1);
    opd2515_audio_dp_set_present(1, nm);
    sm8845_usbcon_printf("[dp] audio: ON (%s) '%s' cfg=0x%08x st=0x%08x acr=0x%08x sfe=%u isrc=%u\r\n",
                         why ? why : "-", nm,
                         mmioRd32(dp, kDpOffLink + kLinkAudioCfg),
                         mmioRd32(dp, kDpOffLink + kLinkAudioStatus),
                         acrVal, sfe, isrcZero ? 1u : 0u);
}

__attribute__((noinline))
void stopDpuAndWaitLocked(const char *why) {
    s2AudioOffLocked(why);
    opd2515_dpout_set_want(0u);
    if (gDp.lk.up) publishLinkLocked(false, why);
    for (uint32_t i = 0u; i < 60u; ++i) {
        if (!opd2515_dpout_is_hw_on() && __atomic_load_n(&gDp.dpuStreamOn, __ATOMIC_ACQUIRE) == 0u) break;
        IOSleep(10);
    }
}

// ---- S2a: 3nm DP PLL + DISPCC Clocks + Mainlink Training + Stream/TPG ----
__attribute__((noinline))
void s2WriteSwingPre(uint8_t bwCode, uint8_t swing, uint8_t pre) {
    uint8_t vx = 0u, px = 0u;
    if (!lookupTxSwingPre(bwCode, swing, pre, &vx, &px)) return;
    volatile uint8_t *qmp = gDp.wQmp.va;
    mmioWr32(qmp, kQmpOffDpTx0 + kTxDrvLvl,     vx);
    mmioWr32(qmp, kQmpOffDpTx0 + kTxEmpPost1Lvl, px);
    mmioWr32(qmp, kQmpOffDpTx1 + kTxDrvLvl,     vx);
    mmioWr32(qmp, kQmpOffDpTx1 + kTxEmpPost1Lvl, px);
}

__attribute__((noinline))
bool s2PhyPowerOnLocked(int rateIdx, uint8_t lanes, bool reverseOrient) {
    volatile uint8_t *qmp = gDp.wQmp.va;
    const DpPllRateCfg &rc = kDpPllRates[rateIdx];

    // 1. SERDES COM common + rate-specific table
    for (size_t i = 0u; i < sizeof(kSerdesComCommon) / sizeof(kSerdesComCommon[0]); ++i) {
        mmioWr32(qmp, kQmpOffDpPll + kSerdesComCommon[i].off, kSerdesComCommon[i].val);
    }
    mmioWr32(qmp, kQmpOffDpPll + 0x03cu, rc.hsclkSel1);
    mmioWr32(qmp, kQmpOffDpPll + 0x088u, rc.decStart);
    mmioWr32(qmp, kQmpOffDpPll + 0x090u, rc.frac1);
    mmioWr32(qmp, kQmpOffDpPll + 0x094u, rc.frac2);
    mmioWr32(qmp, kQmpOffDpPll + 0x098u, rc.frac3);
    mmioWr32(qmp, kQmpOffDpPll + 0x080u, rc.lockCmp1);
    mmioWr32(qmp, kQmpOffDpPll + 0x084u, rc.lockCmp2);
    mmioWr32(qmp, kQmpOffDpPll + 0x120u, rc.lockCmpEn);
    mmioWr32(qmp, kQmpOffDpPll + 0x058u, rc.vcocal1);
    mmioWr32(qmp, kQmpOffDpPll + 0x05cu, rc.vcocal2);

    // 2. TX0 & TX1 init + baseline swing/pre (0, 0)
    for (uint32_t tx = 0u; tx < 2u; ++tx) {
        const uint32_t base = (tx == 0u) ? kQmpOffDpTx0 : kQmpOffDpTx1;
        for (size_t i = 0u; i < sizeof(kDpTxInitTbl) / sizeof(kDpTxInitTbl[0]); ++i) {
            mmioWr32(qmp, base + kDpTxInitTbl[i].off, kDpTxInitTbl[i].val);
        }
        mmioWr32(qmp, base + kTxDrvLvl,     0x2au);
        mmioWr32(qmp, base + kTxEmpPost1Lvl, 0x20u);
    }
    s2WriteSwingPre(rc.bwCode, 0u, 0u);

    // 3. DP_PHY config & PLL lock sequence
    mmioWr32(qmp, kQmpOffDpPhy + kPhyCfg1,       0x0fu);
    mmioWr32(qmp, kQmpOffDpPhy + kPhyPdCtl,      dpPhyPdCtl(lanes, reverseOrient));
    mmioWr32(qmp, kQmpOffDpPhy + kPhyMode,       dpPhyModeReg(reverseOrient));
    mmioWr32(qmp, kQmpOffDpPhy + kPhyAuxCfg0 + 4u, 0x13u);
    mmioWr32(qmp, kQmpOffDpPhy + kPhyAuxCfg0 + 8u, 0xa4u);
    mmioWr32(qmp, kQmpOffDpPhy + kPhyTx01LaneCtl, 0x05u);
    mmioWr32(qmp, kQmpOffDpPhy + kPhyTx23LaneCtl, 0x05u);
    mmioWr32(qmp, kQmpOffDpPhy + kPhyVcoDiv,     rc.phyVcoDiv);
    mmioWr32(qmp, kQmpOffDpPhy + kPhySpare0,     dpPhySpare0(lanes, reverseOrient));

    mmioWr32(qmp, kQmpOffDpPhy + kPhyCfg, 0x01u);
    mmioWr32(qmp, kQmpOffDpPhy + kPhyCfg, 0x05u);
    mmioWr32(qmp, kQmpOffDpPhy + kPhyCfg, 0x01u);
    mmioWr32(qmp, kQmpOffDpPhy + kPhyCfg, 0x09u);
    mmioWr32(qmp, kQmpOffDpPll + kSerdesResetsmCtrl, 0x20u);

    const bool k0 = waitBits(qmp, kQmpOffDpPll + kSerdesCReadyStatus, 1u, 1u, 10000u, 200u);
    const bool k1 = waitBits(qmp, kQmpOffDpPll + kSerdesCmnStatus,    3u, 3u, 10000u, 200u);
    mmioWr32(qmp, kQmpOffDpPhy + kPhyCfg, 0x19u);
    const bool k2 = waitBits(qmp, kQmpOffDpPhy + kPhyStatus,          3u, 3u, 10000u, 200u);

    gDp.pllLocked = (k0 && k1 && k2);
    if (!gDp.pllLocked) {
        sm8845_usbcon_printf("[dp] s2 phy: %uMbps x%u rev=%u -> lock=0 (crdy=%u cmn=%u phy=%u, raw crdy=0x%02x cmn=0x%02x st=0x%02x)\r\n",
                             rc.linkKhz / 100u, lanes, reverseOrient ? 1u : 0u,
                             k0 ? 1u : 0u, k1 ? 1u : 0u, k2 ? 1u : 0u,
                             mmioRd32(qmp, kQmpOffDpPll + kSerdesCReadyStatus) & 0xffu,
                             mmioRd32(qmp, kQmpOffDpPll + kSerdesCmnStatus) & 0xffu,
                             mmioRd32(qmp, kQmpOffDpPhy + kPhyStatus) & 0xffu);
    }
    return gDp.pllLocked;
}

// Stock `dp_ctrl_link_setup` (`msm/dp/dp_ctrl.c`) & `phy-qcom-qmp-combo.c`:
// `late_phy_init` MUST run AFTER `dptx0_link_clk` and `dptx0_link_intf_clk` are enabled.
__attribute__((noinline))
bool s2LatePhyInitLocked(int rateIdx, uint8_t lanes, bool reverseOrient) {
    volatile uint8_t *qmp = gDp.wQmp.va;
    const DpPllRateCfg &rc = kDpPllRates[rateIdx];

    uint8_t b0 = 0u, b1 = 0u, d0 = 0u, d1 = 0u;
    dpTxLaneBiasAndDrvr(lanes, reverseOrient, &b0, &b1, &d0, &d1);
    mmioWr32(qmp, kQmpOffDpTx0 + kTxHighzDrvrEn,     d0);
    mmioWr32(qmp, kQmpOffDpTx0 + kTxTransceiverBias, b0);
    mmioWr32(qmp, kQmpOffDpTx1 + kTxHighzDrvrEn,     d1);
    mmioWr32(qmp, kQmpOffDpTx1 + kTxTransceiverBias, b1);

    mmioWr32(qmp, kQmpOffDpPhy + kPhyCfg, 0x18u);
    IODelay(2000);
    mmioWr32(qmp, kQmpOffDpPhy + kPhyCfg, 0x19u);
    const bool k3 = waitBits(qmp, kQmpOffDpPhy + kPhyStatus, 2u, 2u, 10000u, 200u);

    mmioWr32(qmp, kQmpOffDpTx0 + kTxLanePol, 0x0au);
    mmioWr32(qmp, kQmpOffDpTx1 + kTxLanePol, 0x0au);
    s2WriteSwingPre(rc.bwCode, 0u, 0u);

    gDp.pllLocked = gDp.pllLocked && k3;
    sm8845_usbcon_printf("[dp] s2 phy: %uMbps x%u rev=%u -> lock=%u (late=%u, raw crdy=0x%02x cmn=0x%02x st=0x%02x)\r\n",
                         rc.linkKhz / 100u, lanes, reverseOrient ? 1u : 0u,
                         gDp.pllLocked ? 1u : 0u, k3 ? 1u : 0u,
                         mmioRd32(qmp, kQmpOffDpPll + kSerdesCReadyStatus) & 0xffu,
                         mmioRd32(qmp, kQmpOffDpPll + kSerdesCmnStatus) & 0xffu,
                         mmioRd32(qmp, kQmpOffDpPhy + kPhyStatus) & 0xffu);
    return gDp.pllLocked;
}

__attribute__((noinline))
bool s2LinkClksOnLocked() {
    volatile uint8_t *cc = gDp.wDispcc.va;
    if (__atomic_load_n(&gDp.linkClkOn, __ATOMIC_ACQUIRE) == 0u) {
        gDp.prevLinkCbcr     = mmioRd32(cc, kCcDptx0LinkCbcr);
        gDp.prevLinkIntfCbcr = mmioRd32(cc, kCcDptx0LinkIntfCbcr);
        gDp.prevLinkRcgCfg   = mmioRd32(cc, kCcDptx0LinkRcg + 4u);
    }
    const uint32_t cfg = (mmioRd32(cc, kCcDptx0LinkRcg + 4u) & ~0x371fu) | (1u << 8) | 1u;
    mmioWr32(cc, kCcDptx0LinkRcg + 4u, cfg);
    mmioWr32(cc, kCcDptx0LinkRcg, mmioRd32(cc, kCcDptx0LinkRcg) | kRcgCmdUpdate);
    (void)waitBits(cc, kCcDptx0LinkRcg, kRcgCmdUpdate, 0u, 1000u, 10u);

    mmioWr32(cc, kCcDptx0LinkCbcr,     mmioRd32(cc, kCcDptx0LinkCbcr)     | kCbcrEnableBit);
    mmioWr32(cc, kCcDptx0LinkIntfCbcr, mmioRd32(cc, kCcDptx0LinkIntfCbcr) | kCbcrEnableBit);
    const bool a = waitCbcrOn(cc, kCcDptx0LinkCbcr);
    const bool b = waitCbcrOn(cc, kCcDptx0LinkIntfCbcr);
    const bool u = waitBits(cc, kCcDptx0LinkRcg, kRcgCmdUpdate, 0u, 2000u, 10u);
    if (!a || !b || !u) {
        sm8845_usbcon_printf("[dp] s2 clk: link FAILED (a=%u b=%u u=%u rcg=0x%08x link=0x%08x lintf=0x%08x)\r\n",
                             a ? 1u : 0u, b ? 1u : 0u, u ? 1u : 0u,
                             mmioRd32(cc, kCcDptx0LinkRcg),
                             mmioRd32(cc, kCcDptx0LinkCbcr),
                             mmioRd32(cc, kCcDptx0LinkIntfCbcr));
        mmioWr32(cc, kCcDptx0LinkIntfCbcr, gDp.prevLinkIntfCbcr & ~kCbcrEnableBit);
        mmioWr32(cc, kCcDptx0LinkCbcr,     gDp.prevLinkCbcr & ~kCbcrEnableBit);
        __atomic_store_n(&gDp.linkClkOn, 0u, __ATOMIC_RELEASE);
        return false;
    }
    __atomic_store_n(&gDp.linkClkOn, 1u, __ATOMIC_RELEASE);
    return true;
}

__attribute__((noinline))
void s2LinkClksOffLocked() {
    if (__atomic_load_n(&gDp.linkClkOn, __ATOMIC_ACQUIRE) == 0u || !gDp.wDispcc.va) return;
    mmioWr32(gDp.wDispcc.va, kCcDptx0LinkIntfCbcr, gDp.prevLinkIntfCbcr & ~kCbcrEnableBit);
    mmioWr32(gDp.wDispcc.va, kCcDptx0LinkCbcr,     gDp.prevLinkCbcr & ~kCbcrEnableBit);
    __atomic_store_n(&gDp.linkClkOn, 0u, __ATOMIC_RELEASE);
}

// Restores QMP DP_PHY_PD_CTL without dropping S1 AUX (0x67 when s1Active, else 0x02).
__attribute__((noinline))
void s2PhyRestoreIdlePdLocked() {
    if (gDp.wQmp.va) {
        mmioWr32(gDp.wQmp.va, kQmpOffDpPhy + kPhyPdCtl,
                 (__atomic_load_n(&gDp.s1Active, __ATOMIC_ACQUIRE) != 0u) ? 0x67u : 0x02u);
    }
    gDp.pllLocked = false;
}

__attribute__((noinline))
bool s2PixelClkOnLocked(int rateIdx, uint32_t pclkKhz, Pixel0Mnd *outMnd) {
    volatile uint8_t *cc = gDp.wDispcc.va;
    const DpPllRateCfg &rc = kDpPllRates[rateIdx];
    const Pixel0Mnd mnd = solvePixel0Mnd(pclkKhz, rc.vcoDivKhz);
    if (outMnd) *outMnd = mnd;

    if (__atomic_load_n(&gDp.pixelClkOn, __ATOMIC_ACQUIRE) == 0u) {
        gDp.prevPixelCbcr   = mmioRd32(cc, kCcDptx0Pixel0Cbcr);
        gDp.prevPixelRcgCfg = mmioRd32(cc, kCcDptx0Pixel0Rcg + 4u);
    }
    if (mnd.useMnd) {
        mmioWr32(cc, kCcDptx0Pixel0Rcg + 0x08u, (mmioRd32(cc, kCcDptx0Pixel0Rcg + 0x08u) & ~0xffffu) | mnd.mReg);
        mmioWr32(cc, kCcDptx0Pixel0Rcg + 0x0cu, (mmioRd32(cc, kCcDptx0Pixel0Rcg + 0x0cu) & ~0xffffu) | mnd.nReg);
        mmioWr32(cc, kCcDptx0Pixel0Rcg + 0x10u, (mmioRd32(cc, kCcDptx0Pixel0Rcg + 0x10u) & ~0xffffu) | mnd.dReg);
    }
    const uint32_t cfg = (mmioRd32(cc, kCcDptx0Pixel0Rcg + 4u) & ~0x3700u) | (2u << 8) | (mnd.useMnd ? 0x2000u : 0u);
    mmioWr32(cc, kCcDptx0Pixel0Rcg + 4u, cfg);
    mmioWr32(cc, kCcDptx0Pixel0Rcg, mmioRd32(cc, kCcDptx0Pixel0Rcg) | kRcgCmdUpdate);
    (void)waitBits(cc, kCcDptx0Pixel0Rcg, kRcgCmdUpdate, 0u, 1000u, 10u);

    mmioWr32(cc, kCcDptx0Pixel0Cbcr, mmioRd32(cc, kCcDptx0Pixel0Cbcr) | kCbcrEnableBit);
    const bool b = waitCbcrOn(cc, kCcDptx0Pixel0Cbcr);
    const bool u = waitBits(cc, kCcDptx0Pixel0Rcg, kRcgCmdUpdate, 0u, 2000u, 10u);
    sm8845_usbcon_printf("[dp] s2 clk: pixel0=%ukHz (%ukHz * %u/%u) -> ok=%u u=%u cbcr=0x%08x\r\n",
                         pclkKhz, rc.vcoDivKhz, mnd.m, mnd.n, b ? 1u : 0u, u ? 1u : 0u,
                         mmioRd32(cc, kCcDptx0Pixel0Cbcr));
    if (!b || !u) {
        mmioWr32(cc, kCcDptx0Pixel0Cbcr, gDp.prevPixelCbcr & ~kCbcrEnableBit);
        __atomic_store_n(&gDp.pixelClkOn, 0u, __ATOMIC_RELEASE);
        return false;
    }
    __atomic_store_n(&gDp.pixelClkOn, 1u, __ATOMIC_RELEASE);
    return true;
}

__attribute__((noinline))
void s2PixelClkOffLocked() {
    if (__atomic_load_n(&gDp.pixelClkOn, __ATOMIC_ACQUIRE) == 0u || !gDp.wDispcc.va) return;
    mmioWr32(gDp.wDispcc.va, kCcDptx0Pixel0Cbcr, gDp.prevPixelCbcr & ~kCbcrEnableBit);
    __atomic_store_n(&gDp.pixelClkOn, 0u, __ATOMIC_RELEASE);
}

__attribute__((noinline))
bool s2SetTrainState(uint32_t bit) {
    volatile uint8_t *dp = gDp.wDp.va;
    mmioWr32(dp, kDpOffLink + kLinkStateCtrl, bit ? (1u << (bit - 1u)) : 0u);
    if (bit == 0u) return true;
    return waitBits(dp, kDpOffLink + kLinkMainlinkReady, 1u << (bit + 2u), 1u << (bit + 2u), 10000u, 200u);
}

__attribute__((noinline))
uint32_t s2ApplyTrainLevels(uint8_t bwCode, uint8_t lanes) {
    s2WriteSwingPre(bwCode, gDp.trainSwing, gDp.trainPre);
    uint8_t b[4] = {};
    const uint8_t enc = dpEncodeTrainLaneByte(gDp.trainSwing, gDp.trainPre);
    for (uint8_t i = 0u; i < lanes && i < 4u; ++i) b[i] = enc;
    return dpcdWriteBytes(0x00103u, b, lanes);
}

__attribute__((noinline))
void dpWaitTrainDelayUs(uint32_t delayUs) {
    if (delayUs >= 1000u) IOSleep(delayUs / 1000u);
    else                  IODelay(delayUs);
}

// Returns 0 = trained, 1 = CR failed, 2 = EQ failed
__attribute__((noinline))
int s2TrainOnceLocked(int rateIdx, uint8_t lanes, bool reverseOrient, uint8_t statusOut[6]) {
    const DpPllRateCfg &rc = kDpPllRates[rateIdx];
    const uint32_t crUs = dpClockRecoveryDelayUs(gDp.dpcd.rev, gDp.dpcd.raw[14]);
    const uint32_t eqUs = dpChannelEqDelayUs(gDp.dpcd.raw[14]);

    // 1. Clock Recovery (TPS1)
    mmioWr32(gDp.wDp.va, kDpOffLink + kLinkStateCtrl, 0u);
    if (!s2SetTrainState(1u)) {
        sm8845_usbcon_printf("[dp] s2 train: TPS1 mainlink_ready timeout (0x%08x)\r\n",
                             mmioRd32(gDp.wDp.va, kDpOffLink + kLinkMainlinkReady));
        return 1;
    }
    (void)dpcdWrite1(0x00102u, 0x21u); // TPS1 | disable scrambling
    gDp.trainSwing = 0u;
    gDp.trainPre   = 0u;
    (void)s2ApplyTrainLevels(rc.bwCode, lanes);

    uint8_t prevSwing = 0u;
    uint32_t sameSwingReads = 0u;
    bool crPassed = false;
    for (uint32_t iter = 0u; iter < 24u; ++iter) {
        dpWaitTrainDelayUs(crUs);
        if (shouldAbortDpTrain(reverseOrient)) return 1;
        if (auxTry(true, true, false, 0x00202u, statusOut, 6u, 8u) != 0u) return 1;
        if (dpCrOk(statusOut, lanes)) {
            crPassed = true;
            break;
        }
        if (!dpCrAdvanceOrAbort(statusOut, lanes, &gDp.trainSwing, &gDp.trainPre,
                                &prevSwing, &sameSwingReads)) {
            return 1;
        }
        (void)s2ApplyTrainLevels(rc.bwCode, lanes);
    }
    if (!crPassed) return 1;

    // 2. Channel Equalization (TPS4 / TPS3 / TPS2)
    const uint32_t tps = gDp.dpcd.tps4Supported ? 4u : (gDp.dpcd.tps3Supported ? 3u : 2u);
    const uint8_t pat  = (tps == 4u) ? 0x07u : (tps == 3u) ? 0x23u : 0x22u;
    mmioWr32(gDp.wDp.va, kDpOffLink + kLinkStateCtrl, 0u);
    if (!s2SetTrainState(tps)) {
        sm8845_usbcon_printf("[dp] s2 train: TPS%u mainlink_ready timeout (0x%08x)\r\n",
                             tps, mmioRd32(gDp.wDp.va, kDpOffLink + kLinkMainlinkReady));
        return 2;
    }
    (void)dpcdWrite1(0x00102u, pat);
    for (uint32_t iter = 0u; iter < 6u; ++iter) {
        dpWaitTrainDelayUs(eqUs);
        if (shouldAbortDpTrain(reverseOrient)) return 2;
        if (auxTry(true, true, false, 0x00202u, statusOut, 6u, 8u) != 0u) return 2;
        if (!dpCrOk(statusOut, lanes)) return 2;
        if (dpEqOk(statusOut, lanes)) {
            gDp.trainTps = static_cast<uint8_t>(tps);
            return 0;
        }
        dpAdjustLevels(statusOut, lanes, &gDp.trainSwing, &gDp.trainPre);
        (void)s2ApplyTrainLevels(rc.bwCode, lanes);
    }
    return 2;
}

__attribute__((noinline))
bool s2TrainLinkLocked(int startRateIdx, int maxRateIdx, uint8_t startLanes, bool reverseOrient) {
    int ri = startRateIdx;
    uint8_t ln = startLanes;
    uint8_t st[6] = {};
    const uint32_t rests = gDp.rests;

    if (shouldAbortDpTrain(reverseOrient)) return false;

    // Wake sink to D0 active
    (void)dpcdWrite1(0x00600u, 0x01u);

    for (uint8_t attempt = 1u; attempt <= kDpTrainMaxAttempts; ++attempt) {
        if (attempt > 1u) {
            mmioWr32(gDp.wDp.va, kDpOffLink + kLinkMainlinkCtrl,
                     mmioRd32(gDp.wDp.va, kDpOffLink + kLinkMainlinkCtrl) & ~1u);
            s2LinkClksOffLocked();
            s2PhyRestoreIdlePdLocked();
            IOLockUnlock(gDp.lock);
            IOSleep(20);
            IOLockLock(gDp.lock);
            if (gDp.rests != rests ||
                __atomic_load_n(&gDp.s1Active, __ATOMIC_ACQUIRE) == 0u ||
                __atomic_load_n(&gDp.s2Active, __ATOMIC_ACQUIRE) != 0u ||
                !gDp.dpcd.valid ||
                shouldAbortDpTrain(reverseOrient)) {
                return false;
            }
        } else if (shouldAbortDpTrain(reverseOrient)) {
            return false;
        }

        if (!s2PhyPowerOnLocked(ri, ln, reverseOrient)) {
            s2PhyRestoreIdlePdLocked();
            return false;
        }
        if (!s2LinkClksOnLocked()) {
            s2PhyRestoreIdlePdLocked();
            return false;
        }
        if (!s2LatePhyInitLocked(ri, ln, reverseOrient)) {
            s2LinkClksOffLocked();
            s2PhyRestoreIdlePdLocked();
            return false;
        }

        // Enable mainlink & configure link registers (explicitly clear FLUSH_MODE bits [24:23] & STATE_CTRL!)
        volatile uint8_t *dp = gDp.wDp.va;
        mmioWr32(dp, kDpOffLink + kLinkStateCtrl, 0u);
        mmioWr32(dp, kDpOffLink + kLinkMainlinkCtrl, 0u);
        mmioWr32(dp, kDpOffLink + kLinkMainlinkCtrl, 2u); // MAINLINK_RESET
        IODelay(100);
        mmioWr32(dp, kDpOffLink + kLinkMainlinkCtrl, 0u);
        mmioWr32(dp, kDpOffLink + kLinkMainlinkCtrl, 1u | 0x02000000u); // ENABLE | FB_BOUNDARY_SEL
        mmioWr32(dp, kDpOffLink + kLinkMainlinkLevels, 0x0a08u);
        const uint32_t cfg = (2u << 13) | (static_cast<uint32_t>(ln - 1u) << 4) | 0x107u |
                             (gDp.dpcd.enhancedFrame ? 0x40u : 0u) |
                             ((gDp.dpcd.raw[13] & 1u) ? 0x400u : 0u);
        mmioWr32(dp, kDpOffLink + kLinkConfigCtrl, cfg);
        mmioWr32(dp, kDpOffLink + kLinkLaneMap, 0xe4u);

        // Configure sink DPCD link parameters
        const DpPllRateCfg &rc = kDpPllRates[ri];
        (void)dpcdWrite1(0x00101u, static_cast<uint8_t>(ln | (gDp.dpcd.enhancedFrame ? 0x80u : 0u)));
        (void)dpcdWrite1(0x00100u, rc.bwCode);
        uint8_t cfg107[2] = { static_cast<uint8_t>(gDp.dpcd.downspread ? 0x10u : 0x00u), 0x01u };
        (void)dpcdWriteBytes(0x00107u, cfg107, 2u);
        if (gDp.dpcd.raw[13] & 1u) (void)dpcdWrite1(0x0010au, 0x01u);

        memset(st, 0, sizeof(st));
        const int tr = s2TrainOnceLocked(ri, ln, reverseOrient, st);
        mmioWr32(dp, kDpOffLink + kLinkStateCtrl, 0u);
        (void)dpcdWrite1(0x00102u, 0x00u);

        if (tr == 0) {
            gDp.trainedRateIdx = ri;
            gDp.trainedLanes   = ln;
            gDp.trainTries     = attempt;
            gDp.maxTrainableRateIdx = dpUpdateMaxTrainableRateIdx(
                gDp.maxTrainableRateIdx, maxRateIdx, startRateIdx, startLanes, ri, ln);
            sm8845_usbcon_printf("[dp] s2 train: PASS try=%u %uMbps x%u TPS%u v=%u p=%u (202-207=%02x %02x %02x %02x %02x %02x)\r\n",
                                 attempt, rc.linkKhz / 100u, ln, gDp.trainTps, gDp.trainSwing, gDp.trainPre,
                                 st[0], st[1], st[2], st[3], st[4], st[5]);
            return true;
        }
        sm8845_usbcon_printf("[dp] s2 train: FAIL try=%u stage=%s %uMbps x%u (202-207=%02x %02x %02x %02x %02x %02x)\r\n",
                             attempt, (tr == 1) ? "CR" : "EQ", rc.linkKhz / 100u, ln,
                             st[0], st[1], st[2], st[3], st[4], st[5]);
        if (shouldAbortDpTrain(reverseOrient) ||
            !dpTrainFallback(tr == 2, st, &ri, maxRateIdx, &ln)) {
            mmioWr32(dp, kDpOffLink + kLinkMainlinkCtrl,
                     mmioRd32(dp, kDpOffLink + kLinkMainlinkCtrl) & ~1u);
            s2LinkClksOffLocked();
            s2PhyRestoreIdlePdLocked();
            return false;
        }
        IOSleep(2);
    }
    if (gDp.wDp.va && __atomic_load_n(&gDp.linkClkOn, __ATOMIC_ACQUIRE) != 0u) {
        mmioWr32(gDp.wDp.va, kDpOffLink + kLinkMainlinkCtrl,
                 mmioRd32(gDp.wDp.va, kDpOffLink + kLinkMainlinkCtrl) & ~1u);
    }
    s2LinkClksOffLocked();
    s2PhyRestoreIdlePdLocked();
    return false;
}

// Asks the screen what it received: lane state and symbol errors since the last question. Does not disturb the picture.
__attribute__((noinline))
void readErrorsLocked() {
    uint8_t st[6] = {}, raw[8] = {};
    if (__atomic_load_n(&gDp.s2Active, __ATOMIC_ACQUIRE) == 0u) return;
    if (auxTry(true, true, false, 0x00202u, st, 6u, 4u) != 0u || auxTry(true, true, false, 0x00210u, raw, 8u, 4u) != 0u) {
        gDp.errAuxFails++;
        return;
    }
    gDp.errReads++;
    if (!dpEqOk(st, gDp.trainedLanes)) gDp.errLaneLost++;
    (void)opd2515_dpwide::addSymbolErrors(raw, gDp.trainedLanes, gDp.symErr);
}

// Training itself leaves errors behind; the count starts with the picture.
__attribute__((noinline))
void clearErrorsLocked() {
    uint8_t raw[8] = {};
    (void)auxTry(true, true, false, 0x00210u, raw, 8u, 4u);
    memset(gDp.symErr, 0, sizeof(gDp.symErr));
    gDp.errReads = gDp.errAuxFails = gDp.errLaneLost = 0u;
}

__attribute__((noinline))
bool s2ConfigureStreamLocked(int edidIdx, bool enableTpg) {
    if (edidIdx < 0 || static_cast<uint32_t>(edidIdx) >= gDp.edid.modeCount) return false;
    if (gDp.trainedRateIdx < 0 || gDp.trainedRateIdx >= 4) return false;
    const DpTimingMode &m = gDp.edid.modes[edidIdx];
    const DpPllRateCfg &rc = kDpPllRates[gDp.trainedRateIdx];

    const opd2515_dpwide::Limits lim = wideLimits();
    const opd2515_dpwide::Plan plan = opd2515_dpwide::planMode(m, lim);
    if (plan.why != opd2515_dpwide::kFits) return false;
    const bool wideBus = plan.wideBus;

    // L-20 two-phase barrier: clear `s2Active` & `dpuStreamOn` under leaf `streamLock` BEFORE
    // quiescing P0 or mutating/gating `pixel0_clk`, so `opd2515_dp_stream()` cannot touch P0/Link MMIO.
    if (gDp.streamLock) IOLockLock(gDp.streamLock);
    const bool wasS2 = (__atomic_load_n(&gDp.s2Active, __ATOMIC_ACQUIRE) != 0u);
    __atomic_store_n(&gDp.s2Active, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gDp.dpuStreamOn, 0u, __ATOMIC_RELEASE);
    if (gDp.streamLock) IOLockUnlock(gDp.streamLock);

    volatile uint8_t *dp = gDp.wDp.va;
    const bool linkOn = (__atomic_load_n(&gDp.linkClkOn, __ATOMIC_ACQUIRE) != 0u);
    const bool pixOn  = (__atomic_load_n(&gDp.pixelClkOn, __ATOMIC_ACQUIRE) != 0u);
    if (dp && linkOn && (wasS2 || pixOn || gDp.tpgOn)) {
        if (pixOn) {
            mmioWr32(dp, kDpOffP0 + kP0TpgMainCtrl,    0u);
            mmioWr32(dp, kDpOffP0 + kP0BistEn,         0u);
            mmioWr32(dp, kDpOffP0 + kP0TimingEngineEn, 0u);
            gDp.tpgOn = false;
        }
        mmioWr32(dp, kDpOffLink + kLinkStateCtrl, 0x100u); // PUSH_IDLE
        (void)waitIntr2Bit(kDpIntr2IdleSent, 30u);
        mmioWr32(dp, kDpOffLink + kLinkStateCtrl, 0u);
    }

    Pixel0Mnd mnd = {};
    if (!s2PixelClkOnLocked(gDp.trainedRateIdx, plan.pixelKhz, &mnd)) return false;

    gDp.limits = lim;
    gDp.plan = plan;
    const DpTuResult tu = (gDp.plan.mixers == 2u) ? opd2515_dpwide::wideTu(m, rc.bwCode, gDp.trainedLanes)
                                                  : calcDpTu(m, rc.bwCode, gDp.trainedLanes);
    uint32_t mvid = 0u, nvid = 0u;
    computeDpMvidNvid(mnd.m, mnd.n, rc.bwCode, wideBus, &mvid, &nvid);

    const uint32_t htot = static_cast<uint32_t>(m.hdisplay) + m.hfp + m.hsync + m.hbp;
    const uint32_t vtot = static_cast<uint32_t>(m.vdisplay) + m.vfp + m.vsync + m.vbp;
    const uint32_t hss  = static_cast<uint32_t>(m.hdisplay) + m.hfp;
    const uint32_t vss  = static_cast<uint32_t>(m.vdisplay) + m.vfp;

    mmioWr32(dp, kDpOffLink + kLinkMainlinkCtrl,
             mmioRd32(dp, kDpOffLink + kLinkMainlinkCtrl) | (3u << 23));
    mmioWr32(dp, kDpOffLink + kLinkMisc0,
             (mmioRd32(dp, kDpOffLink + kLinkMisc0) & ~0xe0u) | 0x21u); // 8 bpc, legacy RGB, sync clock
    mmioWr32(dp, kDpOffLink + kLinkTotalHorVer,  (vtot << 16) | htot);
    mmioWr32(dp, kDpOffLink + kLinkStartHorVer,  ((vtot - vss) << 16) | (htot - hss));
    mmioWr32(dp, kDpOffLink + kLinkSyncWidthPol,
             (m.vsyncNeg ? (1u << 31) : 0u) | (static_cast<uint32_t>(m.vsync) << 16) |
             (m.hsyncNeg ? (1u << 15) : 0u) | static_cast<uint32_t>(m.hsync));
    mmioWr32(dp, kDpOffLink + kLinkActiveHorVer, (static_cast<uint32_t>(m.vdisplay) << 16) | m.hdisplay);
    mmioWr32(dp, kDpOffP0 + kP0IntfConfig, (mmioRd32(dp, kDpOffP0 + kP0IntfConfig) & ~0x10u) | (wideBus ? 0x10u : 0u)); // DATABUS_WIDEN
    mmioWr32(dp, kDpOffLink + kLinkMvid, mvid);
    mmioWr32(dp, kDpOffLink + kLinkNvid, nvid);
    mmioWr32(dp, kDpOffP0 + kP0CompressionDto, 0u);
    mmioWr32(dp, kDpOffLink + kLinkValidBoundary,  tu.validBoundary);
    mmioWr32(dp, kDpOffLink + kLinkTu,             tu.tuReg);
    mmioWr32(dp, kDpOffLink + kLinkValidBoundary2, tu.validBoundary2);

    if (enableTpg) {
        const opd2515_dpwide::TpgTiming t = opd2515_dpwide::tpgTiming(m, wideBus);
        mmioWr32(dp, kDpOffP0 + kP0HsyncCtl,        t.hsyncCtl);
        mmioWr32(dp, kDpOffP0 + kP0VsyncPeriodF0,   t.vperiod);
        mmioWr32(dp, kDpOffP0 + kP0VsyncPulseF0,    t.vpulse);
        mmioWr32(dp, kDpOffP0 + kP0VsyncPeriodF1,   0u);
        mmioWr32(dp, kDpOffP0 + kP0VsyncPulseF1,    0u);
        mmioWr32(dp, kDpOffP0 + kP0DisplayHctl,     t.hctl);
        mmioWr32(dp, kDpOffP0 + kP0ActiveHctl,      0u);
        mmioWr32(dp, kDpOffP0 + kP0DisplayVStartF0, t.vstart);
        mmioWr32(dp, kDpOffP0 + kP0DisplayVEndF0,   t.vend);
        for (uint32_t o = 0x30u; o <= 0x48u; o += 4u) {
            if (o != kP0DisplayVEndF0) mmioWr32(dp, kDpOffP0 + o, 0u);
        }
        mmioWr32(dp, kDpOffP0 + kP0HsyncSkew,       0u);
        mmioWr32(dp, kDpOffP0 + kP0TpgMainCtrl,     0x100u); // checkered rectangles
        mmioWr32(dp, kDpOffP0 + kP0TpgCfgCtrl,      0x05u);  // 8bpc RGB
        mmioWr32(dp, kDpOffP0 + kP0BistEn,          1u);
        mmioWr32(dp, kDpOffP0 + kP0TimingEngineEn,  1u);
        gDp.tpgOn = true;
    } else {
        mmioWr32(dp, kDpOffP0 + kP0TpgMainCtrl,    0u);
        mmioWr32(dp, kDpOffP0 + kP0BistEn,         0u);
        mmioWr32(dp, kDpOffP0 + kP0TimingEngineEn, 0u);
        gDp.tpgOn = false;
    }

    mmioWr32(dp, kDpOffLink + kLinkStateCtrl, 0x80u); // SEND_VIDEO
    const bool rdy = waitIntr2Bit(kDpIntr2ReadyVideo, 200u);
    const bool mlRdy = waitBits(dp, kDpOffLink + kLinkMainlinkReady, 1u, 1u, 10000u, 200u);

    gDp.chosenEdidIdx = edidIdx;
    __atomic_store_n(&gDp.lastLinkChangeMs, dpNowMs(), __ATOMIC_RELEASE);
    if (gDp.streamLock) IOLockLock(gDp.streamLock);
    __atomic_store_n(&gDp.s2Active, 1u, __ATOMIC_RELEASE);
    if (gDp.streamLock) IOLockUnlock(gDp.streamLock);
    sm8845_usbcon_printf("[dp] s2 stream: %ux%u@%u.%03u pclk=%ukHz mvid=0x%x nvid=0x%x tu=0x%x vb=0x%08x vb2=0x%08x tpg=%u rdy=%u ml=0x%08x\r\n",
                         m.hdisplay, m.vdisplay, m.vrefreshMhz / 1000u, m.vrefreshMhz % 1000u, m.pclkKhz,
                         mvid, nvid, tu.tuReg, tu.validBoundary, tu.validBoundary2,
                         enableTpg ? 1u : 0u, rdy ? 1u : 0u,
                         mmioRd32(dp, kDpOffLink + kLinkMainlinkReady));
    (void)mlRdy;
    if (gDp.plan.mixers == 2u || wideBus) {
        sm8845_usbcon_printf("[dp] s2 wide: mixers=%u bus=%u pixel=%ukHz needs mdp=%ukHz mem=%ukB/s\r\n",
                             gDp.plan.mixers, wideBus ? 1u : 0u, gDp.plan.pixelKhz, gDp.plan.mixerKhz, gDp.plan.busKBps);
        clearErrorsLocked();
    }
    return true;
}

__attribute__((noinline))
void s2TeardownLocked(const char *reason) {
    s2AudioOffLocked(reason);
    const bool wasS2  = (__atomic_load_n(&gDp.s2Active, __ATOMIC_ACQUIRE) != 0u);
    const bool linkOn = (__atomic_load_n(&gDp.linkClkOn, __ATOMIC_ACQUIRE) != 0u);
    const bool pixOn  = (__atomic_load_n(&gDp.pixelClkOn, __ATOMIC_ACQUIRE) != 0u);
    if (!wasS2 && !linkOn && !pixOn && !gDp.pllLocked) {
        return;
    }
    // L-20 two-phase shutdown barrier: clear `s2Active` & `dpuStreamOn` under leaf `streamLock`
    // BEFORE resetting DP Link/P0 registers or gating `pixel0_clk`/`link_clk`, so no concurrent
    // `opd2515_dp_stream()` caller can enter or remain inside P0/Link MMIO while clocks gate off.
    if (gDp.streamLock) IOLockLock(gDp.streamLock);
    __atomic_store_n(&gDp.s2Active, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gDp.dpuStreamOn, 0u, __ATOMIC_RELEASE);
    if (gDp.streamLock) IOLockUnlock(gDp.streamLock);

    if (gDp.wDp.va && linkOn) {
        if (pixOn) {
            mmioWr32(gDp.wDp.va, kDpOffP0 + kP0TpgMainCtrl,    0u);
            mmioWr32(gDp.wDp.va, kDpOffP0 + kP0BistEn,         0u);
            mmioWr32(gDp.wDp.va, kDpOffP0 + kP0TimingEngineEn, 0u);
        }
        mmioWr32(gDp.wDp.va, kDpOffLink + kLinkStateCtrl, 0x100u); // PUSH_IDLE
        (void)waitIntr2Bit(kDpIntr2IdleSent, 30u);
        mmioWr32(gDp.wDp.va, kDpOffLink + kLinkStateCtrl, 0u);
        // Clear ENABLE + FLUSH_MODE_SDE_PERIPH_UPDATE (bits [24:23]) and pulse DP_SW_RESET
        // while link_clk is still running (`msm_dp_ctrl_off_link`), then restore AUX if S1 stays up.
        mmioWr32(gDp.wDp.va, kDpOffLink + kLinkMainlinkCtrl, 0u);
        mmioWr32(gDp.wDp.va, kDpOffLink + kLinkMainlinkCtrl, 2u);
        IODelay(200);
        mmioWr32(gDp.wDp.va, kDpOffLink + kLinkMainlinkCtrl, 0u);
        mmioWr32(gDp.wDp.va, kDpOffAhb + kDpSwReset, 1u);
        IOSleep(1);
        mmioWr32(gDp.wDp.va, kDpOffAhb + kDpSwReset, 0u);
        if (__atomic_load_n(&gDp.s1Active, __ATOMIC_ACQUIRE) != 0u) {
            mmioWr32(gDp.wDp.va, kDpOffAux + kAuxTimeoutCount, 0xffffu);
            mmioWr32(gDp.wDp.va, kDpOffAux + kAuxLimits, 0xffffu);
            mmioWr32(gDp.wDp.va, kDpOffAux + kAuxCtrl, (gDp.prevAuxCtrl & ~kAuxCtrlReset) | kAuxCtrlEnable);
        }
    }
    s2PixelClkOffLocked();
    s2LinkClksOffLocked();
    if (gDp.wQmp.va) {
        // Keep AUX powered (0x67) if S1 remains active, else S1 teardown powers PHY down (0x02)
        mmioWr32(gDp.wQmp.va, kQmpOffDpPhy + kPhyPdCtl,
                 (__atomic_load_n(&gDp.s1Active, __ATOMIC_ACQUIRE) != 0u) ? 0x67u : 0x02u);
    }
    gDp.tpgOn = false;
    gDp.pllLocked = false;
    gDp.plan = {};
    __atomic_store_n(&gDp.pendingModeReq, 0ULL, __ATOMIC_RELEASE);
    sm8845_usbcon_printf("[dp] s2: teardown (%s)\r\n", reason ? reason : "-");
}

__attribute__((noinline))
bool s2BringupLocked(const char *why) {
    if (!gDp.dpcd.valid || !gDp.edid.valid || gDp.edid.modeCount == 0u) {
        setStage("s2-no-edid");
        return false;
    }
    const PanSnap pan0 = snapPan();
    if (!isPanLive(pan0) || __atomic_load_n(&gDp.screenOff, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&gDp.enableMode, __ATOMIC_ACQUIRE) < 2 ||
        s1NeedsRebuildNow(pan0)) {
        queueDpCmd(kDpCmdReconcile);
        return false;
    }
    // Check optional branch downstream TMDS clock cap (DPCD 0x080)
    gDp.tmdsMaxKhz = 0u;
    if (gDp.dpcd.raw[5] & 0x01u) {
        memset(gDp.dpcdBranch, 0, sizeof(gDp.dpcdBranch));
        if (auxTry(true, true, false, 0x00080u, gDp.dpcdBranch, 4u, 6u) == 0u) {
            const uint8_t dt = gDp.dpcdBranch[0] & 0x07u;
            if ((gDp.dpcd.raw[5] & 0x10u) && (dt == 2u || dt == 3u) && gDp.dpcdBranch[1] != 0u) {
                gDp.tmdsMaxKhz = static_cast<uint32_t>(gDp.dpcdBranch[1]) * 2500u;
            }
        }
    }

    const opd2515_dpwide::Limits lim = wideLimits();
    // An HDMI screen behind a converter: its own limit counts too
    if (lim.level != opd2515_dpwide::kOff && (gDp.dpcd.raw[5] & 0x05u) == 0x05u && gDp.extras.tmdsKhz != 0u &&
        (gDp.tmdsMaxKhz == 0u || gDp.extras.tmdsKhz < gDp.tmdsMaxKhz)) {
        gDp.tmdsMaxKhz = gDp.extras.tmdsKhz;
    }

    const PanSnap pan = snapPan();
    if (!isPanLive(pan) || __atomic_load_n(&gDp.screenOff, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&gDp.enableMode, __ATOMIC_ACQUIRE) < 2 ||
        s1NeedsRebuildNow(pan)) {
        queueDpCmd(kDpCmdReconcile);
        return false;
    }

    int maxRi = 1;          // HBR if the screen names no rate we know
    uint8_t maxLanes = 2u;  // Pin D / USB3+DP 2-lane combo, or all four
    linkCapability(&maxRi, &maxLanes);

    const uint32_t maxW = opd2515_dpout_max_width();
    const int bestIdx = opd2515_dpwide::pickBest(gDp.edid, kDpPllRates[maxRi].bwCode, maxLanes, gDp.tmdsMaxKhz, lim);
    if (bestIdx < 0) {
        setStage("s2-no-mode");
        sm8845_usbcon_printf("[dp] s2: no fitting mode (maxW=%u maxBw=0x%02x ln=%u tmds=%u)\r\n",
                             maxW, kDpPllRates[maxRi].bwCode, maxLanes, gDp.tmdsMaxKhz);
        return false;
    }

    const int startRi = pickMinRateIdxForMode(gDp.edid.modes[bestIdx].pclkKhz, maxRi, maxLanes);
    const bool rev = gDp.sbuReverse;
    const uint32_t rests = gDp.rests;
    sm8845_usbcon_printf("[dp] s2: start (%s) mode=%ux%u@%u startRi=%d maxRi=%d ln=%u rev=%u tmds=%u\r\n",
                         why ? why : "-",
                         gDp.edid.modes[bestIdx].hdisplay, gDp.edid.modes[bestIdx].vdisplay,
                         gDp.edid.modes[bestIdx].vrefreshMhz / 1000u,
                         startRi, maxRi, maxLanes, rev ? 1u : 0u, gDp.tmdsMaxKhz);

    if (!s2TrainLinkLocked(startRi, maxRi, maxLanes, rev)) {
        if (gDp.rests == rests) {
            setStage("s2-train-fail");
            s2TeardownLocked("train-fail");
            const PanSnap pEnd = snapPan();
            if (s1NeedsRebuildNow(pEnd)) {
                queueDpCmd(kDpCmdReconcile);
            }
        }
        return false;
    }
    if (gDp.rests != rests || __atomic_load_n(&gDp.s1Active, __ATOMIC_ACQUIRE) == 0u ||
        shouldAbortDpTrain(rev)) {
        if (gDp.rests == rests) {
            s2TeardownLocked("train-abort");
            queueDpCmd(kDpCmdReconcile);
        }
        return false;
    }

    // Re-pick mode in case training fell back to a lower rate or lane count
    int useIdx = bestIdx;
    const DpPllRateCfg &trainedRc = kDpPllRates[gDp.trainedRateIdx];
    if (opd2515_dpwide::checkMode(gDp.edid.modes[useIdx], gDp.edid, trainedRc.bwCode, gDp.trainedLanes, gDp.tmdsMaxKhz, lim) != opd2515_dpwide::kFits) {
        useIdx = opd2515_dpwide::pickBest(gDp.edid, trainedRc.bwCode, gDp.trainedLanes, gDp.tmdsMaxKhz, lim);
        if (useIdx < 0) {
            setStage("s2-fallback-nomode");
            s2TeardownLocked("fallback-nomode");
            return false;
        }
    }

    if (!s2ConfigureStreamLocked(useIdx, true)) {
        setStage("s2-stream-fail");
        s2TeardownLocked("stream-fail");
        return false;
    }
    publishLinkLocked(true, "s2-up");
    if (!gDp.lk.up) {
        setStage("s2-pan-abort");
        s2TeardownLocked("pan-abort");
        queueDpCmd(kDpCmdReconcile);
        return false;
    }
    setStage("s2-tpg-ok");
    return true;
}

// ---- S1 Teardown / Undo (restores saved clocks/PHY/WAS4783 SBU bits cleanly) ----
__attribute__((noinline))
void s1TeardownLocked(const char *reason) {
    const bool wasActive = (__atomic_load_n(&gDp.s1Active, __ATOMIC_ACQUIRE) != 0u) ||
                           gDp.sbuEnabled || gDp.savedAuxCtrl || gDp.savedQmpCom ||
                           gDp.savedGccAux || gDp.savedDispAuxClk;
    if (!wasActive) return;

    if (gDp.savedAuxCtrl && gDp.wDp.va) {
        mmioWr32(gDp.wDp.va, kDpOffAux + kAuxCtrl, gDp.prevAuxCtrl & ~kAuxCtrlEnable);
        mmioWr32(gDp.wDp.va, kDpOffAux + kAuxTimeoutCount, gDp.prevAuxTimeout);
        mmioWr32(gDp.wDp.va, kDpOffAux + kAuxLimits, gDp.prevAuxLimits);
        gDp.savedAuxCtrl = false;
    }
    if (gDp.wQmp.va && gDp.savedQmpCom) {
        mmioWr32(gDp.wQmp.va, kQmpOffDpPhy + kPhyAuxIntMask, 0x00u);
        mmioWr32(gDp.wQmp.va, kQmpOffDpPhy + kPhyPdCtl, 0x02u);
        if (!opd2515_usb_is_ss_host_active()) {
            mmioWr32(gDp.wQmp.va, kQmpOffCom + kComTypecCtrl, gDp.prevComTypec);
            mmioWr32(gDp.wQmp.va, kQmpOffCom + kComPhyModeCtrl, gDp.prevComMode);
            mmioWr32(gDp.wQmp.va, kQmpOffCom + kComResetOvrdCtrl, gDp.prevComOvrd);
            mmioWr32(gDp.wQmp.va, kQmpOffCom + kComPwrDownCtrl, gDp.prevComPd);
        }
        gDp.savedQmpCom = false;
    }
    if (gDp.sbuEnabled) {
        uint8_t st1 = 0u;
        (void)opd2515_was4783_set_dp_aux(0, 0, &st1);
        gDp.sbuEnabled = false;
        gDp.wasSt1 = st1;
    }
    if (gDp.savedDispAuxClk && gDp.wDispcc.va) {
        if ((gDp.prevDispAuxCbcr & kCbcrEnableBit) == 0u) {
            mmioWr32(gDp.wDispcc.va, kCcDptx0AuxCbcr, gDp.prevDispAuxCbcr);
        }
        gDp.savedDispAuxClk = false;
    }
    if (gDp.savedGccAux && gDp.wGccUsb3.va && gDp.wTcsr.va) {
        if (!opd2515_usb_is_ss_host_active()) {
            if ((gDp.prevGccAuxCbcr & kCbcrEnableBit) == 0u) {
                mmioWr32(gDp.wGccUsb3.va, static_cast<uint32_t>(kGccUsb3AuxCbcr & 0xfffu), gDp.prevGccAuxCbcr);
            }
            if ((gDp.prevGccComAuxCbcr & kCbcrEnableBit) == 0u) {
                mmioWr32(gDp.wGccUsb3.va, static_cast<uint32_t>(kGccUsb3ComAuxCbcr & 0xfffu), gDp.prevGccComAuxCbcr);
            }
        }
        gDp.savedGccAux = false;
    }
    gDp.sbuReverse = false;
    gDp.s1Combo = false;
    __atomic_store_n(&gDp.s1Active, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gDp.pendingModeReq, 0ULL, __ATOMIC_RELEASE);
    gDp.maxTrainableRateIdx = -1;
    setStage(reason ? reason : "teardown");
    sm8845_usbcon_printf("[dp] s1: teardown (%s)\r\n", reason ? reason : "-");
}

// With wide modes on: completes all read EDID blocks (0..3) with link-aware faster-clock swap and probes sink DSC/FEC DPCD caps.
__attribute__((noinline))
void wideProbeLocked(bool there) {
    memset(&gDp.extras, 0, sizeof(gDp.extras));
    gDp.sinkDsc = gDp.sinkFec = gDp.sinkVscSdp = 0u;
    if (!there || __atomic_load_n(&gDp.wideLevel, __ATOMIC_ACQUIRE) == opd2515_dpwide::kOff) return;

    int ri = 1;
    uint8_t ln = 2u;
    linkCapability(&ri, &ln);
    const uint8_t bw = kDpPllRates[ri].bwCode;
    opd2515_dpwide::completeModes(gDp.edidBuf, gDp.edidLen, bw, ln, &gDp.edid, &gDp.extras);

    if (gDp.dpcd.rev >= 0x14u) {
        (void)auxTry(true, true, false, 0x00060u, &gDp.sinkDsc, 1u, 4u);
        (void)auxTry(true, true, false, 0x00090u, &gDp.sinkFec, 1u, 4u);
        (void)auxTry(true, true, false, 0x02210u, &gDp.sinkVscSdp, 1u, 4u);
    }
    sm8845_usbcon_printf("[dp] s1 wide: edid blocks=%u added=%u faster-dropped=%u full=%u bad=%u segfail=%u hdmi=%ukHz 420-only=%u 420-too=%u dsc=%u fec=%u\r\n",
                         gDp.edidLen / 128u, gDp.extras.added, gDp.extras.swapped, gDp.extras.full, gDp.extras.badBlocks,
                         gDp.segmentFails, gDp.extras.tmdsKhz, gDp.extras.y420Only, gDp.extras.y420Too, gDp.sinkDsc & 1u, gDp.sinkFec & 1u);
}

// ---- S1 Bringup: Clocks -> QMP COM -> WAS4783 SBU -> DP AUX Init -> DPCD + EDID ----
__attribute__((noinline))
bool s1RunProbeLocked(bool reverseOrient, bool comboTwoLane, const char *why) {
    if (!ensureWindows()) {
        setStage("mmap-fail");
        sm8845_usbcon_printf("[dp] s1: MMIO map failed\r\n");
        return false;
    }

    memset(gDp.dpcdRaw, 0, sizeof(gDp.dpcdRaw));
    memset(gDp.dpcdExt, 0, sizeof(gDp.dpcdExt));
    memset(gDp.dpcdLinkSt, 0, sizeof(gDp.dpcdLinkSt));
    memset(gDp.edidBuf, 0, sizeof(gDp.edidBuf));
    gDp.dpcd = {};
    memset(&gDp.edid, 0, sizeof(gDp.edid));
    gDp.edidLen = 0u;
    gDp.maxTrainableRateIdx = -1;
    __atomic_store_n(&gDp.pendingModeReq, 0ULL, __ATOMIC_RELEASE);
    gDp.haveExtCaps = false;
    gDp.haveLinkSt = false;

    const uint32_t mdssGdsc = mmioRd32(gDp.wDispcc.va, kCcMdssGdsc);
    const uint32_t ccAhb    = mmioRd32(gDp.wDispcc.va, kCcAhbCbcr);
    if ((mdssGdsc & kGdscPwrOnBit) == 0u || (ccAhb & kCbcrClkOffBit) != 0u) {
        setStage("mdss-off");
        sm8845_usbcon_printf("[dp] s1: refused (mdss_gdsc=0x%08x ahb=0x%08x)\r\n", mdssGdsc, ccAhb);
        return false;
    }
    if (!gDp.savedDispAuxClk) {
        gDp.prevDispAuxCbcr   = mmioRd32(gDp.wDispcc.va, kCcDptx0AuxCbcr);
        gDp.prevDispAuxRcgCfg = mmioRd32(gDp.wDispcc.va, kCcDptx0AuxRcg + 4u);
        gDp.savedDispAuxClk   = true;
    }
    if ((gDp.prevDispAuxRcgCfg & 0x700u) != 0u) {
        mmioWr32(gDp.wDispcc.va, kCcDptx0AuxRcg + 4u, 0u);
        mmioWr32(gDp.wDispcc.va, kCcDptx0AuxRcg, kRcgCmdUpdate);
        (void)waitBits(gDp.wDispcc.va, kCcDptx0AuxRcg, kRcgCmdUpdate, 0u, 1000u, 10u);
    }
    mmioWr32(gDp.wDispcc.va, kCcDptx0AuxCbcr, mmioRd32(gDp.wDispcc.va, kCcDptx0AuxCbcr) | kCbcrEnableBit);
    if (!waitCbcrOn(gDp.wDispcc.va, kCcDptx0AuxCbcr)) {
        setStage("aux-clk-off");
        s1TeardownLocked("aux-clk-fail");
        return false;
    }

    const uint32_t phyGdsc = mmioRd32(gDp.wGccPhy.va, static_cast<uint32_t>(kGccUsb3PhyGdsc & 0xfffu));
    if ((phyGdsc & kGdscPwrOnBit) == 0u) {
        setStage("phy-gdsc-off");
        s1TeardownLocked("phy-gdsc-off");
        return false;
    }
    if (!gDp.savedGccAux) {
        gDp.prevGccAuxCbcr    = mmioRd32(gDp.wGccUsb3.va, static_cast<uint32_t>(kGccUsb3AuxCbcr & 0xfffu));
        gDp.prevGccComAuxCbcr = mmioRd32(gDp.wGccUsb3.va, static_cast<uint32_t>(kGccUsb3ComAuxCbcr & 0xfffu));
        gDp.prevTcsrClkref    = mmioRd32(gDp.wTcsr.va, static_cast<uint32_t>(kTcsrUsb3Clkref & 0xfffu));
        gDp.savedGccAux       = true;
    }
    mmioWr32(gDp.wTcsr.va, static_cast<uint32_t>(kTcsrUsb3Clkref & 0xfffu), gDp.prevTcsrClkref | 1u);
    mmioWr32(gDp.wGccUsb3.va, static_cast<uint32_t>(kGccUsb3AuxCbcr & 0xfffu), gDp.prevGccAuxCbcr | kCbcrEnableBit);
    mmioWr32(gDp.wGccUsb3.va, static_cast<uint32_t>(kGccUsb3ComAuxCbcr & 0xfffu), gDp.prevGccComAuxCbcr | kCbcrEnableBit);
    (void)waitCbcrOn(gDp.wGccUsb3.va, static_cast<uint32_t>(kGccUsb3AuxCbcr & 0xfffu));
    (void)waitCbcrOn(gDp.wGccUsb3.va, static_cast<uint32_t>(kGccUsb3ComAuxCbcr & 0xfffu));

    if (!gDp.savedQmpCom) {
        gDp.prevComMode  = mmioRd32(gDp.wQmp.va, kQmpOffCom + kComPhyModeCtrl);
        gDp.prevComPd    = mmioRd32(gDp.wQmp.va, kQmpOffCom + kComPwrDownCtrl);
        gDp.prevComTypec = mmioRd32(gDp.wQmp.va, kQmpOffCom + kComTypecCtrl);
        gDp.prevComOvrd  = mmioRd32(gDp.wQmp.va, kQmpOffCom + kComResetOvrdCtrl);
        gDp.savedQmpCom  = true;
    }
    const bool usb3Live = (opd2515_usb_is_ss_host_active() != 0);
    const QmpComPlan cplan = planQmpComForDp(gDp.prevComMode, comboTwoLane, reverseOrient, usb3Live);
    const uint32_t curOvrd = cplan.needComReset ? 0u : mmioRd32(gDp.wQmp.va, kQmpOffCom + kComResetOvrdCtrl);
    RegVal8 comSeq[10] = {};
    const uint32_t comLen = buildQmpComInitSeq(cplan, curOvrd, comSeq);
    for (uint32_t i = 0u; i < comLen; ++i) {
        mmioWr32(gDp.wQmp.va, kQmpOffCom + comSeq[i].off, comSeq[i].val);
    }
    gDp.s1Combo = !cplan.needComReset;
    gDp.sbuReverse = reverseOrient;

    uint8_t st1 = 0u;
    const int sbuRc = opd2515_was4783_set_dp_aux(1, reverseOrient ? 1 : 0, &st1);
    gDp.wasSt1 = st1;
    if (sbuRc != 0) {
        setStage("sbu-fail");
        sm8845_usbcon_printf("[dp] s1: WAS4783 SBU enable failed rc=%d st1=0x%02x (rev=%u)\r\n",
                             sbuRc, st1, reverseOrient ? 1u : 0u);
        s1TeardownLocked("sbu-fail");
        return false;
    }
    gDp.sbuEnabled = true;
    gDp.sbuReverse = reverseOrient;

    if (!gDp.savedAuxCtrl) {
        gDp.prevAuxCtrl    = mmioRd32(gDp.wDp.va, kDpOffAux + kAuxCtrl);
        gDp.prevAuxTimeout = mmioRd32(gDp.wDp.va, kDpOffAux + kAuxTimeoutCount);
        gDp.prevAuxLimits  = mmioRd32(gDp.wDp.va, kDpOffAux + kAuxLimits);
        gDp.savedAuxCtrl   = true;
    }
    mmioWr32(gDp.wDp.va, kDpOffAhb + kDpSwReset, 1u);
    IODelay(1000);
    mmioWr32(gDp.wDp.va, kDpOffAhb + kDpSwReset, 0u);
    mmioWr32(gDp.wDp.va, kDpOffAux + kAuxTimeoutCount, 0xffffu);
    mmioWr32(gDp.wDp.va, kDpOffAux + kAuxLimits, 0xffffu);
    mmioWr32(gDp.wDp.va, kDpOffAux + kAuxCtrl, (gDp.prevAuxCtrl & ~kAuxCtrlReset) | kAuxCtrlEnable);

    mmioWr32(gDp.wDp.va, kDpOffAhb + kDpPhyCtrl, 0x05u);
    IODelay(1000);
    mmioWr32(gDp.wDp.va, kDpOffAhb + kDpPhyCtrl, 0x00u);

    mmioWr32(gDp.wQmp.va, kQmpOffDpPhy + kPhyPdCtl, 0x67u);
    mmioWr32(gDp.wQmp.va, kQmpOffDpPll + kSerdesBiasEn, 0x17u);
    for (uint32_t i = 0u; i < 10u; ++i) {
        mmioWr32(gDp.wQmp.va, kQmpOffDpPhy + kPhyAuxCfg0 + i * 4u, kAuxCfgSettings[i]);
    }
    mmioWr32(gDp.wQmp.va, kQmpOffDpPhy + kPhyAuxIntMask, 0x1fu);
    mmioWr32(gDp.wQmp.va, kQmpOffDpPhy + kPhyAuxIntClear, 0x1fu);
    mmioWr32(gDp.wQmp.va, kQmpOffDpPhy + kPhyAuxIntClear, 0x9fu);
    mmioWr32(gDp.wQmp.va, kQmpOffDpPhy + kPhyAuxIntClear, 0x00u);
    IOSleep(2);

    __atomic_store_n(&gDp.s1Active, 1u, __ATOMIC_RELEASE);
    const uint32_t hwv = mmioRd32(gDp.wDp.va, kDpOffAhb + kDpHwVersion);
    sm8845_usbcon_printf("[dp] s1: AUX ready (%s rev=%u combo=%u usb3=%u st1=0x%02x hwver=0x%08x)\r\n",
                         why ? why : "-", reverseOrient ? 1u : 0u, gDp.s1Combo ? 1u : 0u,
                         usb3Live ? 1u : 0u, st1, hwv);

    uint8_t probe1 = 0u;
    (void)auxTry(true, true, false, 0x00102u, &probe1, 1u, 16u);
    const uint32_t rcCap = auxTry(true, true, false, 0x00000u, gDp.dpcdRaw, 16u, 16u);
    if (rcCap != 0u) {
        setStage("dpcd-fail");
        sm8845_usbcon_printf("[dp] s1: DPCD 0x000 read FAILED rc=0x%08x intr=0x%08x phyInt=0x%x\r\n",
                             rcCap, gDp.auxLastIntr, gDp.auxLastPhyInt);
        return false;
    }
    gDp.dpcd = parseDpcdCaps(gDp.dpcdRaw);
    if (gDp.dpcd.extCapsPresent) {
        if (auxTry(true, true, false, 0x02200u, gDp.dpcdExt, 16u, 8u) == 0u) {
            gDp.haveExtCaps = true;
            gDp.dpcd = mergeDpcdExtCaps(gDp.dpcd, parseDpcdCaps(gDp.dpcdExt));
        }
    }
    if (auxTry(true, true, false, 0x00200u, gDp.dpcdLinkSt, 8u, 8u) == 0u) {
        gDp.haveLinkSt = true;
    }
    sm8845_usbcon_printf("[dp] s1: DPCD OK rev=0x%02x maxBw=0x%02x maxLn=%u enh=%u tps3=%u tps4=%u ext=%u rdInt=0x%02x sinkCnt=0x%02x\r\n",
                         gDp.dpcd.rev, gDp.dpcd.maxBwCode, gDp.dpcd.maxLanes,
                         gDp.dpcd.enhancedFrame ? 1u : 0u, gDp.dpcd.tps3Supported ? 1u : 0u,
                         gDp.dpcd.tps4Supported ? 1u : 0u, gDp.haveExtCaps ? 1u : 0u,
                         gDp.dpcd.raw[14] & 0x7fu,
                         gDp.haveLinkSt ? gDp.dpcdLinkSt[0] : 0u);

    EdidBlockStats edidStats = {};
    DpEdidReadCtx edidCtx = {};
    const EdidBlockIo edidIo = {
        &edidCtx,
        dpEdidWriteOffset,
        dpEdidRead16,
        dpEdidDelayMs,
    };
    gDp.edidLen = readEdidAllBlocksRobust(edidIo, dpEdidWriteSegment, gDp.edidBuf,
                                          &edidStats, &gDp.segmentFails);
    sm8845_usbcon_printf("[dp] s1: EDID diag mot=%u seg=%u retry=%u hpd_abort=%u\r\n",
                         edidStats.motAttempts, edidStats.segAttempts,
                         edidStats.segRetries, edidCtx.hpdAborts);
    if (edidCtx.hpdAborts != 0u || !isPanLive(snapPan())) {
        gDp.edidLen = 0u;
        s1TeardownLocked("edid-abort");
        return false;
    }
    parseEdidInto(gDp.edidBuf, gDp.edidLen, &gDp.edid);
    if (gDp.edid.valid) {
        const bool wideOn = (__atomic_load_n(&gDp.wideLevel, __ATOMIC_ACQUIRE) != opd2515_dpwide::kOff);
        parseEdidExtensions(gDp.edidBuf, gDp.edidLen, &gDp.edid, !wideOn);
        wideProbeLocked(true);
        setStage("edid-ok");
        const uint32_t pw = gDp.edid.modeCount ? gDp.edid.modes[0].hdisplay : 0u;
        const uint32_t ph = gDp.edid.modeCount ? gDp.edid.modes[0].vdisplay : 0u;
        const uint32_t hz = gDp.edid.modeCount ? (gDp.edid.modes[0].vrefreshMhz / 1000u) : 0u;
        sm8845_usbcon_printf("[dp] s1: EDID OK (%uB) mfg=%s prod=0x%04x name='%s' %ux%umm ext=%u(%u) audio=%u modes=%u pref=%ux%u@%uHz\r\n",
                             gDp.edidLen, gDp.edid.mfg, gDp.edid.productCode, gDp.edid.name,
                             gDp.edid.widthMm, gDp.edid.heightMm, gDp.edid.extCount,
                             gDp.edid.extValid ? 1u : 0u, gDp.edid.basicAudio ? 1u : 0u,
                             gDp.edid.modeCount, pw, ph, hz);
        return true;
    }
    setStage("edid-fail");
    sm8845_usbcon_printf("[dp] s1: EDID FAILED len=%u rc=0x%08x\r\n", gDp.edidLen, gDp.auxLastErr);
    return false;
}

// ---- Unified Reconcile State Machine (0=OFF, 1=S1, 2=S2a TPG, 3=S2b DPU bars, 4=S3 macOS) ----
__attribute__((noinline))
void reconcileLocked(const char *why) {
    const int32_t mode   = __atomic_load_n(&gDp.enableMode, __ATOMIC_ACQUIRE);
    const bool asleep    = (__atomic_load_n(&gDp.screenOff, __ATOMIC_ACQUIRE) != 0u);
    const PanSnap pan    = snapPan();
    const bool plugged   = isPanLive(pan);
    const bool rev       = (pan.orient == 2u);
    const bool combo     = wantComboNow(pan);

    if (mode <= 0 || asleep || !plugged) {
        // Transient HPD bounce guard during/right after our own link/stream change
        if (mode > 0 && !asleep && pan.orient != 0u && pan.pin != 0u && !pan.hpd &&
            __atomic_load_n(&gDp.s2Active, __ATOMIC_ACQUIRE) != 0u) {
            const uint64_t lastChg = __atomic_load_n(&gDp.lastLinkChangeMs, __ATOMIC_ACQUIRE);
            const uint64_t now = dpNowMs();
            if (lastChg != 0ULL && (now <= lastChg || (now - lastChg) < 2500ULL)) {
                const uint32_t rests = gDp.rests;
                IOLockUnlock(gDp.lock);
                IOSleep(300);
                IOLockLock(gDp.lock);
                if (gDp.rests == rests &&
                    __atomic_load_n(&gDp.s2Active, __ATOMIC_ACQUIRE) != 0u &&
                    isPanLive(snapPan())) {
                    sm8845_usbcon_printf("[dp] transient HPD low debounced\r\n");
                    return;
                }
            }
        }
        stopDpuAndWaitLocked((asleep && plugged) ? "sleep" : why);
        s2TeardownLocked((asleep && plugged) ? "sleep" : why);
        if (!asleep || !plugged || mode <= 0) s1TeardownLocked(why);
        else                                  setStage("sleep");
        return;
    }

    // If orientation or Pin C/D lane mode (`usb3_dp_com` `s1Combo`) changed while S1 is up, do a clean full rebuild
    if (s1NeedsRebuildNow(pan)) {
        const char *chgWhy = (gDp.sbuReverse != rev) ? "orient-chg" : "mode-chg";
        stopDpuAndWaitLocked(chgWhy);
        s2TeardownLocked(chgWhy);
        s1TeardownLocked(chgWhy);
    }

    // Step 1: Ensure S1 (AUX + DPCD + EDID)
    if (__atomic_load_n(&gDp.s1Active, __ATOMIC_ACQUIRE) == 0u || !gDp.edid.valid) {
        const uint32_t rests = gDp.rests;
        const bool s1Ok = s1RunProbeLocked(rev, combo, why);
        if (gDp.rests != rests) return;   // it let go of the lock meanwhile, and a system sleep ended everything; "screen on" is queued
        if (!s1Ok) {
            const bool s1Has = (__atomic_load_n(&gDp.s1Active, __ATOMIC_ACQUIRE) != 0u) ||
                               gDp.savedQmpCom || gDp.sbuEnabled ||
                               gDp.savedDispAuxClk || gDp.savedGccAux;
            if (dpNeedsPostS1FailReconcile(__atomic_load_n(&gDp.enableMode, __ATOMIC_ACQUIRE),
                                           __atomic_load_n(&gDp.screenOff, __ATOMIC_ACQUIRE) != 0u,
                                           isPanLive(snapPan()), s1Has)) {
                queueDpCmd(kDpCmdReconcile);
            }
            return;
        }
    }
    int32_t curMode = __atomic_load_n(&gDp.enableMode, __ATOMIC_ACQUIRE);
    if (curMode <= 0 || __atomic_load_n(&gDp.screenOff, __ATOMIC_ACQUIRE) != 0u || !isPanLive(snapPan())) {
        queueDpCmd(kDpCmdReconcile);
        return;
    }
    if (curMode == 1) {
        stopDpuAndWaitLocked("mode=1");
        s2TeardownLocked("mode=1");
        setStage("edid-ok");
        return;
    }

    // Step 2: Ensure S2a (PLL + Link Training + Stream)
    if (__atomic_load_n(&gDp.s2Active, __ATOMIC_ACQUIRE) == 0u) {
        if (!s2BringupLocked(why)) return;
    }
    curMode = __atomic_load_n(&gDp.enableMode, __ATOMIC_ACQUIRE);
    if (curMode < 2 || __atomic_load_n(&gDp.screenOff, __ATOMIC_ACQUIRE) != 0u || !isPanLive(snapPan())) {
        opd2515_dpout_set_want(0u);
        s2TeardownLocked("mode<2");
        queueDpCmd(kDpCmdReconcile);
        return;
    }

    // Step 3: Route stream to TPG (mode=2), DPU RAM bars (mode=3), or macOS dual display (mode=4)
    if (curMode == 2) {
        if (opd2515_dpout_is_hw_on() || __atomic_load_n(&gDp.dpuStreamOn, __ATOMIC_ACQUIRE) != 0u) {
            stopDpuAndWaitLocked("mode=2");
            if (!s2ConfigureStreamLocked(gDp.chosenEdidIdx, true)) {
                setStage("s2-stream-fail");
                s2TeardownLocked("mode2-stream-fail");
                return;
            }
            publishLinkLocked(true, "mode=2-tpg");
            if (!gDp.lk.up) {
                setStage("s2-pan-abort");
                s2TeardownLocked("mode2-pan-abort");
                queueDpCmd(kDpCmdReconcile);
                return;
            }
        } else {
            opd2515_dpout_set_want(0u);
        }
        setStage("s2-tpg-ok");
    } else if (curMode == 3) {
        if (!gDp.lk.up) publishLinkLocked(true, "mode=3");
        if (!gDp.lk.up) {
            opd2515_dpout_set_want(0u);
            setStage("s2-pan-abort");
            s2TeardownLocked("mode3-pan-abort");
            queueDpCmd(kDpCmdReconcile);
            return;
        }
        opd2515_dpout_set_want(2u); // DPU RAM 8-color-bar test pattern
        setStage("s2b-dpu-bars");
    } else if (curMode >= 4) {
        if (!gDp.lk.up) publishLinkLocked(true, "mode=4");
        if (!gDp.lk.up) {
            opd2515_dpout_set_want(0u);
            setStage("s2-pan-abort");
            s2TeardownLocked("mode4-pan-abort");
            queueDpCmd(kDpCmdReconcile);
            return;
        }
        opd2515_dpout_set_want(1u); // Native macOS 27.3 dual display
        setStage("s3-macos");
    }
}

__attribute__((noinline))
void applyPendingModeSwitchLocked() {
    const uint64_t packed = __atomic_exchange_n(&gDp.pendingModeReq, 0ULL, __ATOMIC_ACQ_REL);
    int req = -1;
    if (!decodeDpPendingModeReq(packed, gDp.linkSeq, gDp.lk.up != 0u, gDp.edid.modeCount, &req)) return;
    if (__atomic_load_n(&gDp.s2Active, __ATOMIC_ACQUIRE) == 0u ||
        gDp.trainedRateIdx < 0 || gDp.trainedRateIdx >= 4) {
        return;
    }
    if (req == gDp.chosenEdidIdx) return;

    const PanSnap pan0 = snapPan();
    if (!isPanLive(pan0) || __atomic_load_n(&gDp.screenOff, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&gDp.enableMode, __ATOMIC_ACQUIRE) < 2) {
        return;
    }
    const opd2515_dpwide::Limits lim0 = wideLimits();
    const uint8_t capBw0 = dpEffectivePublishBwCode(
        gDp.dpcd.maxBwCode, gDp.maxTrainableRateIdx, kDpPllRates[gDp.trainedRateIdx].bwCode);
    const uint8_t capLn0 = dpEffectivePublishLaneCap(pan0.mode, gDp.dpcd.maxLanes, gDp.trainedLanes, gDp.s1Combo);
    if (opd2515_dpwide::checkMode(gDp.edid.modes[req], gDp.edid, capBw0, capLn0, gDp.tmdsMaxKhz, lim0) !=
        opd2515_dpwide::kFits) {
        return;
    }

    sm8845_usbcon_printf("[dp] mode switch: %d -> %d (%ux%u@%u)\r\n",
                         gDp.chosenEdidIdx, req,
                         gDp.edid.modes[req].hdisplay, gDp.edid.modes[req].vdisplay,
                         gDp.edid.modes[req].vrefreshMhz / 1000u);

    // Unpublish first so DP audio + DPU tear down cleanly BEFORE mode/rate switch
    s2AudioOffLocked("mode-switch");
    publishLinkLocked(false, "mode-switch");
    for (uint32_t i = 0u; i < 60u; ++i) {
        if (!opd2515_dpout_is_hw_on() && __atomic_load_n(&gDp.dpuStreamOn, __ATOMIC_ACQUIRE) == 0u) break;
        IOSleep(10);
    }

    const PanSnap pan = snapPan();
    const bool rev = (pan.orient == 2u);
    if (!isPanLive(pan) || __atomic_load_n(&gDp.screenOff, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&gDp.enableMode, __ATOMIC_ACQUIRE) < 2) {
        s2TeardownLocked("mode-unplug");
        queueDpCmd(kDpCmdReconcile);
        return;
    }
    if (s1NeedsRebuildNow(pan)) {
        s2TeardownLocked("mode-pan-chg");
        queueDpCmd(kDpCmdReconcile);
        return;
    }

    const int prevIdx = gDp.chosenEdidIdx;
    const opd2515_dpwide::Limits lim = wideLimits();
    const bool wideOn = (lim.level != opd2515_dpwide::kOff);
    const DpTimingMode &nm = gDp.edid.modes[req];
    const DpPllRateCfg &curRc = kDpPllRates[gDp.trainedRateIdx];
    const uint32_t rests = gDp.rests;
    if (opd2515_dpwide::checkMode(nm, gDp.edid, curRc.bwCode, gDp.trainedLanes, gDp.tmdsMaxKhz, lim) !=
        opd2515_dpwide::kFits) {
        int maxRi = 1;
        uint8_t capLanes = 2u;
        linkCapability(&maxRi, &capLanes);
        capLanes = dpEffectivePublishLaneCap(pan.mode, capLanes, gDp.trainedLanes, gDp.s1Combo);
        if (capLanes == 0u) capLanes = 2u;
        const int needRi = pickMinRateIdxForMode(nm.pclkKhz, maxRi, capLanes);
        s2TeardownLocked("retrain-mode");
        if (!s2TrainLinkLocked(needRi, maxRi, capLanes, rev)) {
            if (dpShouldReconcileAfterModeSwitchFail(rests, gDp.rests)) {
                opd2515_dpout_set_want(0u);
                setStage("s2-retrain-fail");
                s2TeardownLocked("retrain-fail");
                queueDpCmd(kDpCmdReconcile);
            }
            return;
        }
        if (gDp.rests != rests || __atomic_load_n(&gDp.s1Active, __ATOMIC_ACQUIRE) == 0u ||
            shouldAbortDpTrain(rev)) {
            if (dpShouldReconcileAfterModeSwitchFail(rests, gDp.rests)) {
                s2TeardownLocked("retrain-abort");
                queueDpCmd(kDpCmdReconcile);
            }
            return;
        }
    }

    int useIdx = req;
    const DpPllRateCfg &trainedRc = kDpPllRates[gDp.trainedRateIdx];
    if (opd2515_dpwide::checkMode(gDp.edid.modes[useIdx], gDp.edid, trainedRc.bwCode, gDp.trainedLanes,
                                  gDp.tmdsMaxKhz, lim) != opd2515_dpwide::kFits) {
        if (wideOn) gDp.switchBack++;
        if (prevIdx >= 0 && static_cast<uint32_t>(prevIdx) < gDp.edid.modeCount &&
            opd2515_dpwide::checkMode(gDp.edid.modes[prevIdx], gDp.edid, trainedRc.bwCode, gDp.trainedLanes,
                                      gDp.tmdsMaxKhz, lim) == opd2515_dpwide::kFits) {
            useIdx = prevIdx;
        } else {
            useIdx = opd2515_dpwide::pickBest(gDp.edid, trainedRc.bwCode, gDp.trainedLanes, gDp.tmdsMaxKhz, lim);
        }
        sm8845_usbcon_printf("[dp] mode switch: mode %d oversubscribes %uMbps x%u -> fallback %d\r\n",
                             req, trainedRc.linkKhz / 100u, gDp.trainedLanes, useIdx);
        if (useIdx < 0) {
            opd2515_dpout_set_want(0u);
            setStage("s2-retrain-nomode");
            s2TeardownLocked("retrain-nomode");
            if (dpShouldReconcileAfterModeSwitchFail(rests, gDp.rests)) queueDpCmd(kDpCmdReconcile);
            return;
        }
    }

    if (s2ConfigureStreamLocked(useIdx, true)) {
        publishLinkLocked(true, "mode-switched");
        if (!gDp.lk.up) {
            opd2515_dpout_set_want(0u);
            setStage("s2-pan-abort");
            s2TeardownLocked("mode-pan-abort");
            queueDpCmd(kDpCmdReconcile);
        }
    } else {
        opd2515_dpout_set_want(0u);
        setStage("s2-stream-fail");
        s2TeardownLocked("mode-stream-fail");
        if (dpShouldReconcileAfterModeSwitchFail(rests, gDp.rests)) queueDpCmd(kDpCmdReconcile);
    }
}

__attribute__((noinline))
void dumpStatus() {
    opd2515_dp_format_status(gDp.statusTmp, static_cast<uint32_t>(sizeof(gDp.statusTmp)));
    sm8845_usbcon_printf("[dp] %s\r\n", gDp.statusTmp);
}

__attribute__((noinline))
void dumpWide() {
    IOLockLock(gDp.lock);
    const opd2515_dpwide::Limits lim = wideLimits();
    sm8845_usbcon_printf("[dp] wide: level=%u mdp=%ukHz now(mixers=%u bus=%u pixel=%ukHz needs=%ukHz mem=%ukB/s) back=%u segfail=%u\r\n",
                         lim.level, lim.mdpKhz, gDp.plan.mixers, gDp.plan.wideBus ? 1u : 0u, gDp.plan.pixelKhz, gDp.plan.mixerKhz,
                         gDp.plan.busKBps, gDp.switchBack, gDp.segmentFails);
    sm8845_usbcon_printf("[dp] wide: modes");
    for (uint32_t i = 0u; i < opd2515_dpwide::kWhyCount; ++i) sm8845_usbcon_printf(" %s=%u", opd2515_dpwide::whyName(i), gDp.refused[i]);
    sm8845_usbcon_printf("\r\n");
    int ri = 1;
    uint8_t ln = 2u;
    linkCapability(&ri, &ln);
    const PanSnap pan = snapPan();
    const bool s2Up = (__atomic_load_n(&gDp.s2Active, __ATOMIC_ACQUIRE) != 0u);
    ln = dpEffectivePublishLaneCap(pan.mode, ln, s2Up ? gDp.trainedLanes : 0u, gDp.s1Combo);
    if (ln == 0u) ln = 2u;
    for (uint32_t i = 0u; i < gDp.edid.modeCount && gDp.edid.valid; ++i) {
        const DpTimingMode &m = gDp.edid.modes[i];
        const opd2515_dpwide::Why w = opd2515_dpwide::checkMode(m, gDp.edid, kDpPllRates[ri].bwCode, ln, gDp.tmdsMaxKhz, lim);
        const opd2515_dpwide::Plan p = opd2515_dpwide::planMode(m, lim);
        sm8845_usbcon_printf("[dp]  %c %ux%u@%u.%03u %ukHz %s mixers=%u bus=%u\r\n", static_cast<int>(i) == gDp.chosenEdidIdx ? '*' : ' ',
                             m.hdisplay, m.vdisplay, m.vrefreshMhz / 1000u, m.vrefreshMhz % 1000u, m.pclkKhz,
                             opd2515_dpwide::whyName(w), p.mixers, p.wideBus ? 1u : 0u);
    }
    IOLockUnlock(gDp.lock);
}

__attribute__((noinline))
void dumpErrors() {
    IOLockLock(gDp.lock);
    readErrorsLocked();
    sm8845_usbcon_printf("[dp] errors: reads=%u aux-fails=%u lane-lost=%u symbols=%u %u %u %u (%uMbps x%u)\r\n",
                         gDp.errReads, gDp.errAuxFails, gDp.errLaneLost, gDp.symErr[0], gDp.symErr[1], gDp.symErr[2], gDp.symErr[3],
                         (gDp.trainedRateIdx >= 0 && gDp.trainedRateIdx < 4) ? kDpPllRates[gDp.trainedRateIdx].linkKhz / 100u : 0u, gDp.trainedLanes);
    IOLockUnlock(gDp.lock);
}

void onDpWork(thread_call_param_t, thread_call_param_t) {
    if (!tryEnterDpWork(&gDp.workRunning)) return;
    for (;;) {
        const uint32_t mask = nextDpWorkMaskOrExit(&gDp.pendingCmd, &gDp.workRunning);
        if (mask == 0u) break;
        if (mask & kDpCmdRegs) dumpRegsRo();
        if (mask & kDpCmdSbuRead) {
            uint8_t r00 = 0, r04 = 0, r05 = 0, r06 = 0, r07 = 0;
            const int rc = opd2515_was4783_read_regs(&r00, &r04, &r05, &r06, &r07);
            sm8845_usbcon_printf("[dp] sbu: rc=%d id=0x%02x en=0x%02x sel=0x%02x st0=0x%02x st1=0x%02x\r\n",
                                 rc, r00, r04, r05, r06, r07);
        }
        if (mask & (kDpCmdSbuNorm | kDpCmdSbuRev | kDpCmdSbuOff)) {
            const int en  = (mask & kDpCmdSbuOff) ? 0 : 1;
            const int rev = (mask & kDpCmdSbuRev) ? 1 : 0;
            uint8_t st1 = 0u;
            const int rc = opd2515_was4783_set_dp_aux(en, rev, &st1);
            sm8845_usbcon_printf("[dp] sbu: set en=%d rev=%d -> rc=%d st1=0x%02x\r\n", en, rev, rc, st1);
        }
        if (mask & kDpCmdRetrain) {
            IOLockLock(gDp.lock);
            stopDpuAndWaitLocked("retrain");
            s2TeardownLocked("retrain");
            s1TeardownLocked("retrain");
            reconcileLocked("retrain");
            IOLockUnlock(gDp.lock);
        } else if (mask & kDpCmdReconcile) {
            IOLockLock(gDp.lock);
            reconcileLocked("reconcile");
            IOLockUnlock(gDp.lock);
        }
        if (mask & kDpCmdSetMode) {
            IOLockLock(gDp.lock);
            applyPendingModeSwitchLocked();
            IOLockUnlock(gDp.lock);
        }
        if (mask & kDpCmdAudioUp) {
            IOLockLock(gDp.lock);
            s2AudioOnLocked("stream-on");
            IOLockUnlock(gDp.lock);
        }
        if (mask & kDpCmdStatus) dumpStatus();
        if (mask & kDpCmdWide) dumpWide();
        if (mask & kDpCmdErrors) dumpErrors();
    }
}

void queueDpCmd(uint32_t bits) {
    if (!queueDpWorkBits(&gDp.pendingCmd, bits)) return;
    if (gDp.workCall) thread_call_enter(gDp.workCall);
}

void dpResetHook(void) {
    if (__atomic_load_n(&gDp.s2Active, __ATOMIC_ACQUIRE) != 0u && gDp.wDp.va) {
        if (__atomic_load_n(&gDp.pixelClkOn, __ATOMIC_ACQUIRE) != 0u) {
            mmioWr32(gDp.wDp.va, kDpOffP0 + kP0TpgMainCtrl,    0u);
            mmioWr32(gDp.wDp.va, kDpOffP0 + kP0BistEn,         0u);
            mmioWr32(gDp.wDp.va, kDpOffP0 + kP0TimingEngineEn, 0u);
        }
        if (__atomic_load_n(&gDp.linkClkOn, __ATOMIC_ACQUIRE) != 0u) {
            mmioWr32(gDp.wDp.va, kDpOffLink + kLinkStateCtrl, 0x100u);
            mmioWr32(gDp.wDp.va, kDpOffLink + kLinkMainlinkCtrl, 0u);
        }
        __atomic_store_n(&gDp.s2Active, 0u, __ATOMIC_RELEASE);
    }
    if (__atomic_load_n(&gDp.s1Active, __ATOMIC_ACQUIRE) != 0u) {
        if (gDp.wDp.va) mmioWr32(gDp.wDp.va, kDpOffAux + kAuxCtrl, 0u);
        if (gDp.wQmp.va) {
            mmioWr32(gDp.wQmp.va, kQmpOffDpPhy + kPhyAuxIntMask, 0x00u);
            mmioWr32(gDp.wQmp.va, kQmpOffDpPhy + kPhyPdCtl, 0x02u);
        }
        __atomic_store_n(&gDp.s1Active, 0u, __ATOMIC_RELEASE);
    }
}

int cmdDp(const char *line) {
    if (!line || strncmp(line, "dp", 2) != 0) return 0;
    const char *arg = line + 2;
    if (*arg != '\0' && *arg != ' ') return 0;
    while (*arg == ' ') ++arg;

    if (*arg == '\0' || strcmp(arg, "status") == 0) queueDpCmd(kDpCmdStatus);
    else if (strcmp(arg, "regs") == 0) queueDpCmd(kDpCmdRegs);
    else if (strcmp(arg, "sbu") == 0 || strcmp(arg, "sbu status") == 0) queueDpCmd(kDpCmdSbuRead);
    else if (strcmp(arg, "sbu norm") == 0) queueDpCmd(kDpCmdSbuNorm);
    else if (strcmp(arg, "sbu rev") == 0) queueDpCmd(kDpCmdSbuRev);
    else if (strcmp(arg, "sbu off") == 0) queueDpCmd(kDpCmdSbuOff);
    else if (strcmp(arg, "aux") == 0 || strcmp(arg, "edid") == 0 || strcmp(arg, "retrain") == 0) {
        queueDpCmd(kDpCmdRetrain);
    } else if (strcmp(arg, "off") == 0 || strcmp(arg, "enable 0") == 0 || strcmp(arg, "enable off") == 0) {
        (void)opd2515_dp_set_enable_mode(0);
    } else if (strcmp(arg, "enable 1") == 0 || strcmp(arg, "s1") == 0) {
        (void)opd2515_dp_set_enable_mode(1);
    } else if (strcmp(arg, "enable 2") == 0 || strcmp(arg, "tpg") == 0 || strcmp(arg, "s2") == 0) {
        (void)opd2515_dp_set_enable_mode(2);
    } else if (strcmp(arg, "enable 3") == 0 || strcmp(arg, "bars") == 0) {
        (void)opd2515_dp_set_enable_mode(3);
    } else if (strcmp(arg, "enable 4") == 0 || strcmp(arg, "on") == 0 || strcmp(arg, "s3") == 0) {
        (void)opd2515_dp_set_enable_mode(4);
    } else if (strcmp(arg, "errors") == 0) {
        queueDpCmd(kDpCmdErrors);
    } else if (strcmp(arg, "wide") == 0) {
        queueDpCmd(kDpCmdWide);
    } else if (strncmp(arg, "wide ", 5) == 0 && arg[5] >= '0' && arg[5] < static_cast<char>('0' + opd2515_dpwide::kLevels) && arg[6] == '\0') {
        opd2515_dp_set_wide(static_cast<uint32_t>(arg[5] - '0'));
        sm8845_usbcon_printf("[dp] wide=%u\r\n", opd2515_dp_get_wide());
    } else {
        sm8845_usbcon_printf("[dp] usage: dp <status|regs|sbu [status|norm|rev|off]|retrain|enable <0..4>|wide [0..4]|errors>\r\n");
    }
    return 1;
}

} // namespace

extern "C" int opd2515_dp_console(const char *line) { return cmdDp(line); }

extern "C" void opd2515_dp_init(void) {
    if (__atomic_load_n(&gDp.inited, __ATOMIC_ACQUIRE) != 0u) return;
    IOLock *lock = IOLockAlloc();
    IOLock *panLock = IOLockAlloc();
    IOLock *streamLock = IOLockAlloc();
    thread_call_t workCall = thread_call_allocate(onDpWork, nullptr);
    if (!lock || !panLock || !streamLock || !workCall) {
        if (workCall) thread_call_free(workCall);
        if (streamLock) IOLockFree(streamLock);
        if (panLock) IOLockFree(panLock);
        if (lock) IOLockFree(lock);
        return;
    }
    gDp.enableMode = 4; // Plug-and-play S3 native macOS dual display (0 boot MMIO/I2C writes until PAN HPD=1)
    gDp.trainedRateIdx = -1;
    gDp.maxTrainableRateIdx = -1;
    gDp.chosenEdidIdx = -1;
    gDp.pendingModeReq = 0ULL;
    uint32_t wide = 0u;
    if (PE_parse_boot_argn("dp-wide", &wide, sizeof(wide)) && wide < opd2515_dpwide::kLevels) gDp.wideLevel = wide;
    setStage("idle");
    gDp.lock = lock;
    gDp.panLock = panLock;
    gDp.streamLock = streamLock;
    gDp.workCall = workCall;
    __atomic_store_n(&gDp.inited, 1u, __ATOMIC_RELEASE);
    sm8845_usbcon_register_reset_hook(dpResetHook);
    sm8845_usbcon_register_cmd(cmdDp);
}

extern "C" void opd2515_dp_on_altmode(uint8_t portIndex, uint8_t orient, uint8_t mux,
                                      uint8_t pin, uint8_t mode, int hpdHigh, int hpdIrq) {
    if (__atomic_load_n(&gDp.inited, __ATOMIC_ACQUIRE) == 0u || !gDp.panLock) return;
    IOLockLock(gDp.panLock);
    const bool prevHpd    = gDp.panHpd;
    const uint8_t prevPin = gDp.panPin;
    const uint8_t prevOri = gDp.panOrient;
    const uint8_t prevMod = gDp.panMode;
    gDp.panPort   = portIndex;
    gDp.panOrient = orient;
    gDp.panMux    = mux;
    gDp.panPin    = pin;
    gDp.panMode   = mode;
    gDp.panHpd    = (hpdHigh != 0);
    gDp.panIrq    = (hpdIrq != 0);
    gDp.panRxCnt++;
    IOLockUnlock(gDp.panLock);

    const int32_t enMode = __atomic_load_n(&gDp.enableMode, __ATOMIC_ACQUIRE);
    const bool isActive  = (__atomic_load_n(&gDp.s1Active, __ATOMIC_ACQUIRE) != 0u);
    const bool s2Up      = (__atomic_load_n(&gDp.s2Active, __ATOMIC_ACQUIRE) != 0u);

    if (enMode <= 0) return;

    if (orient == 0u || pin == 0u || hpdHigh == 0) {
        if (isActive || prevHpd) queueDpCmd(kDpCmdReconcile);
    } else if (!isActive || (enMode >= 2 && !s2Up) || !prevHpd || pin != prevPin || orient != prevOri || mode != prevMod) {
        queueDpCmd(kDpCmdReconcile);
    }
}

extern "C" int opd2515_dp_has_active_display(void) {
    if (__atomic_load_n(&gDp.inited, __ATOMIC_ACQUIRE) == 0u) return 0;
    // Do not wait for link training from a sysctl. Busy/unstable is a veto.
    if (!gDp.lock || !IOLockTryLock(gDp.lock)) return 1;
    const PanSnap pan = snapPan();
    const uint32_t pending = __atomic_load_n(&gDp.pendingCmd, __ATOMIC_ACQUIRE);
    const bool active = opd_idle::activeDisplay({
        pan.orient, pan.pin, pan.hpd, gDp.lk.up != 0,
        __atomic_load_n(&gDp.s2Active, __ATOMIC_ACQUIRE) != 0,
        __atomic_load_n(&gDp.dpuStreamOn, __ATOMIC_ACQUIRE) != 0 || opd2515_dpout_is_hw_on(),
        __atomic_load_n(&gDp.audioActive, __ATOMIC_ACQUIRE) != 0,
        (pending & (kDpCmdReconcile | kDpCmdRetrain | kDpCmdSetMode)) != 0});
    IOLockUnlock(gDp.lock);
    return active;
}

extern "C" int opd2515_dp_is_active(void) {
    if (__atomic_load_n(&gDp.inited, __ATOMIC_ACQUIRE) == 0u) return 0;
    const PanSnap pan = snapPan();
    return (__atomic_load_n(&gDp.s1Active, __ATOMIC_ACQUIRE) != 0u) ||
           (pan.pin != 0u && pan.orient != 0u) ? 1 : 0;
}

extern "C" int opd2515_dp_wants_4lane(void) {
    if (__atomic_load_n(&gDp.inited, __ATOMIC_ACQUIRE) == 0u) return 0;
    const PanSnap pan = snapPan();
    return (pan.pin != 0u && pan.mode == 1u) ? 1 : 0;
}

extern "C" uint32_t opd2515_dp_get_wide(void) {
    return __atomic_load_n(&gDp.wideLevel, __ATOMIC_ACQUIRE);
}

extern "C" void opd2515_dp_set_wide(uint32_t level) {
    if (level >= opd2515_dpwide::kLevels) return;
    if (__atomic_exchange_n(&gDp.wideLevel, level, __ATOMIC_ACQ_REL) != level &&
        __atomic_load_n(&gDp.inited, __ATOMIC_ACQUIRE) != 0u) {
        queueDpCmd(kDpCmdRetrain);
    }
}

extern "C" int opd2515_dp_get_enable_mode(void) {
    return __atomic_load_n(&gDp.enableMode, __ATOMIC_ACQUIRE);
}

extern "C" int opd2515_dp_set_enable_mode(int mode) {
    if (__atomic_load_n(&gDp.inited, __ATOMIC_ACQUIRE) == 0u || !gDp.lock) return -1;
    if (mode < 0 || mode > 4) return -1;
    __atomic_store_n(&gDp.enableMode, mode, __ATOMIC_RELEASE);
    sm8845_usbcon_printf("[dp] enable=%d\r\n", mode);
    queueDpCmd(kDpCmdReconcile);
    return 0;
}

extern "C" void opd2515_dp_set_screen_off(int off) {
    if (__atomic_load_n(&gDp.inited, __ATOMIC_ACQUIRE) == 0u || !gDp.lock) return;
    const uint32_t want = off ? 1u : 0u;
    const uint32_t prev = __atomic_exchange_n(&gDp.screenOff, want, __ATOMIC_ACQ_REL);
    if (prev == want) return;
    if (want) {
        if (__atomic_load_n(&gDp.s1Active, __ATOMIC_ACQUIRE) != 0u ||
            __atomic_load_n(&gDp.s2Active, __ATOMIC_ACQUIRE) != 0u ||
            __atomic_load_n(&gDp.audioActive, __ATOMIC_ACQUIRE) != 0u ||
            opd2515_dpout_is_hw_on()) {
            queueDpCmd(kDpCmdReconcile);
        }
    } else if ((__atomic_load_n(&gDp.enableMode, __ATOMIC_ACQUIRE) > 0 && isPanLive(snapPan())) ||
               __atomic_load_n(&gDp.s1Active, __ATOMIC_ACQUIRE) != 0u) {
        queueDpCmd(kDpCmdReconcile);
    }
}

// Nothing of it uses the display's clocks any more. Without a lock: also asked by the last core before a sleep.
extern "C" bool opd2515_dp_is_idle(void) {
    if (__atomic_load_n(&gDp.inited, __ATOMIC_ACQUIRE) == 0u) return true;
    return __atomic_load_n(&gDp.s1Active, __ATOMIC_ACQUIRE) == 0u &&
           __atomic_load_n(&gDp.s2Active, __ATOMIC_ACQUIRE) == 0u &&
           __atomic_load_n(&gDp.dpuStreamOn, __ATOMIC_ACQUIRE) == 0u &&
           __atomic_load_n(&gDp.audioActive, __ATOMIC_ACQUIRE) == 0u &&
           __atomic_load_n(&gDp.linkClkOn, __ATOMIC_ACQUIRE) == 0u &&
           __atomic_load_n(&gDp.pixelClkOn, __ATOMIC_ACQUIRE) == 0u;
}

// Before the display loses its power: with the screen off the stream is gone or on its way, but the side channel (AUX) of a connected screen
// stays up. It is ended here as if the screen had been unplugged; "screen on" finds it again. Returns whether everything rests.
extern "C" bool opd2515_dp_rest(void) {
    if (__atomic_load_n(&gDp.inited, __ATOMIC_ACQUIRE) == 0u || !gDp.lock) return true;
    IOLockLock(gDp.lock);   // always: the worker may be in the middle of finding a screen, before anything counts as active
    if (!opd2515_dp_is_idle() && __atomic_load_n(&gDp.screenOff, __ATOMIC_ACQUIRE) != 0u) {
        stopDpuAndWaitLocked("sleep");
        s2TeardownLocked("sleep");
        s1TeardownLocked("sleep");
        setStage("sleep");
        gDp.rests++;
    }
    const bool idle = opd2515_dp_is_idle();
    IOLockUnlock(gDp.lock);
    return idle;
}

extern "C" bool opd2515_dp_get_link(struct Opd2515DpLink *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (__atomic_load_n(&gDp.inited, __ATOMIC_ACQUIRE) == 0u) return false;
    for (uint32_t i = 0u; i < 64u; ++i) {
        const uint32_t g0 = __atomic_load_n(&gDp.lkGen, __ATOMIC_ACQUIRE);
        if (g0 & 1u) { IODelay(10); continue; }
        memcpy(out, &gDp.lk, sizeof(*out));
        __asm__ volatile("dmb ish" ::: "memory");
        if (__atomic_load_n(&gDp.lkGen, __ATOMIC_ACQUIRE) == g0) return true;
    }
    memset(out, 0, sizeof(*out));
    return false;
}

extern "C" int opd2515_dp_set_mode(uint32_t index) {
    if (__atomic_load_n(&gDp.inited, __ATOMIC_ACQUIRE) == 0u) return -1;
    uint8_t edidIdx = 0xffu;
    uint64_t packedReq = 0ULL;
    bool ok = false;
    for (uint32_t i = 0u; i < 64u; ++i) {
        const uint32_t g0 = __atomic_load_n(&gDp.lkGen, __ATOMIC_ACQUIRE);
        if (g0 & 1u) { IODelay(10); continue; }
        const uint32_t up  = gDp.lk.up;
        const uint32_t seq = gDp.lk.seq;
        const uint32_t n   = gDp.lk.nModes;
        const uint8_t cand = (index < n && index < OPD2515_DP_LINK_MODES) ? gDp.linkMap[index] : 0xffu;
        __asm__ volatile("dmb ish" ::: "memory");
        const uint32_t g1 = __atomic_load_n(&gDp.lkGen, __ATOMIC_ACQUIRE);
        bool retry = false;
        ok = finalizeDpModeEdidIdxAttempt(g0, up, n, cand, OPD2515_DP_LINK_MODES,
                                          index, g1, &retry, &edidIdx, seq, &packedReq);
        if (!retry) break;
    }
    if (!ok || edidIdx == 0xffu || packedReq == 0ULL) return -1;
    __atomic_store_n(&gDp.pendingModeReq, packedReq, __ATOMIC_RELEASE);
    queueDpCmd(kDpCmdSetMode);
    return 0;
}

extern "C" void opd2515_dp_stream(bool on) {
    if (__atomic_load_n(&gDp.inited, __ATOMIC_ACQUIRE) == 0u || !gDp.streamLock || !gDp.wDp.va) return;
    IOLockLock(gDp.streamLock);
    __atomic_store_n(&gDp.lastLinkChangeMs, dpNowMs(), __ATOMIC_RELEASE);
    const bool active = (__atomic_load_n(&gDp.s2Active, __ATOMIC_ACQUIRE) != 0u) &&
                        (__atomic_load_n(&gDp.linkClkOn, __ATOMIC_ACQUIRE) != 0u) &&
                        (__atomic_load_n(&gDp.pixelClkOn, __ATOMIC_ACQUIRE) != 0u);
    if (on && active) {
        mmioWr32(gDp.wDp.va, kDpOffP0 + kP0TpgMainCtrl,    0u);
        mmioWr32(gDp.wDp.va, kDpOffP0 + kP0BistEn,         0u);
        mmioWr32(gDp.wDp.va, kDpOffP0 + kP0TimingEngineEn, 0u);
        gDp.tpgOn = false;
        mmioWr32(gDp.wDp.va, kDpOffLink + kLinkStateCtrl,  0x80u); // SEND_VIDEO (INTF_0 live!)
        const bool rdy = waitIntr2Bit(kDpIntr2ReadyVideo, 100u);
        __atomic_store_n(&gDp.dpuStreamOn, 1u, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("[dp] stream ON: TPG off -> INTF_0 live (rdy=%u ml=0x%08x)\r\n",
                             rdy ? 1u : 0u, mmioRd32(gDp.wDp.va, kDpOffLink + kLinkMainlinkReady));
        queueDpCmd(kDpCmdAudioUp);
    } else if (!on && __atomic_load_n(&gDp.dpuStreamOn, __ATOMIC_ACQUIRE) != 0u && active) {
        mmioWr32(gDp.wDp.va, kDpOffLink + kLinkStateCtrl, 0x100u); // PUSH_IDLE
        const bool ok = waitIntr2Bit(kDpIntr2IdleSent, 30u);
        __atomic_store_n(&gDp.dpuStreamOn, 0u, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("[dp] stream OFF: PUSH_IDLE (%s)\r\n", ok ? "ok" : "timeout");
    } else if (!on) {
        __atomic_store_n(&gDp.dpuStreamOn, 0u, __ATOMIC_RELEASE);
    }
    IOLockUnlock(gDp.streamLock);
}

extern "C" __attribute__((noinline)) void opd2515_dp_format_status(char *buf, uint32_t bufSize) {
    if (!buf || bufSize == 0u) return;
    if (__atomic_load_n(&gDp.inited, __ATOMIC_ACQUIRE) == 0u || !gDp.lock) {
        snprintf(buf, bufSize, "en=0 s1=0 s2=0 ready=0");
        return;
    }
    IOLockLock(gDp.lock);
    const int32_t en     = __atomic_load_n(&gDp.enableMode, __ATOMIC_ACQUIRE);
    const uint32_t s1    = __atomic_load_n(&gDp.s1Active, __ATOMIC_ACQUIRE);
    const uint32_t s2    = __atomic_load_n(&gDp.s2Active, __ATOMIC_ACQUIRE);
    const uint32_t dpu   = __atomic_load_n(&gDp.dpuStreamOn, __ATOMIC_ACQUIRE);
    const uint32_t aud   = __atomic_load_n(&gDp.audioActive, __ATOMIC_ACQUIRE);
    const PanSnap pan    = snapPan();
    const uint8_t orient = pan.orient, mux = pan.mux, pin = pan.pin, mode = pan.mode;
    const bool hpd       = pan.hpd, irq = pan.irq;
    const uint32_t rx    = pan.rxCnt;
    const uint8_t st1    = gDp.wasSt1;
    const bool dOk       = gDp.dpcd.valid;
    const uint8_t dRev   = gDp.dpcd.rev, dBw = gDp.dpcd.maxBwCode, dLn = gDp.dpcd.maxLanes;
    const bool eOk       = gDp.edid.valid;
    const uint32_t eModes = gDp.edid.modeCount;
    const int cIdx       = (gDp.chosenEdidIdx >= 0 && static_cast<uint32_t>(gDp.chosenEdidIdx) < eModes)
                             ? gDp.chosenEdidIdx : 0;
    const uint32_t cw    = eModes ? gDp.edid.modes[cIdx].hdisplay : 0u;
    const uint32_t ch    = eModes ? gDp.edid.modes[cIdx].vdisplay : 0u;
    const uint32_t chz   = eModes ? ((gDp.edid.modes[cIdx].vrefreshMhz + 500u) / 1000u) : 0u;
    const uint32_t trMbps = (s2 && gDp.trainedRateIdx >= 0 && gDp.trainedRateIdx < 4)
                              ? (kDpPllRates[gDp.trainedRateIdx].linkKhz / 100u) : 0u;
    const uint8_t trLn   = s2 ? gDp.trainedLanes : 0u;
    char name[16];
    char stage[32];
    memcpy(name, gDp.edid.name, sizeof(name));
    name[15] = '\0';
    memcpy(stage, gDp.lastStage, sizeof(stage));
    stage[31] = '\0';
    const uint32_t err   = gDp.auxLastErr;
    const uint32_t xfers = gDp.auxXfers;
    IOLockUnlock(gDp.lock);

    // Split the two varargs payloads to stay within the kernel stack budget.
    const int n = snprintf(buf, bufSize,
             "en=%d s1=%u s2=%u dpu=%u aud=%u st=%s pan(rx=%u o=%u mux=%u pin=%u m=%u hpd=%u irq=%u) ",
             en, s1, s2, dpu, aud, stage, rx, orient, mux, pin, mode, hpd ? 1u : 0u, irq ? 1u : 0u);
    if (n < 0 || static_cast<uint32_t>(n) >= bufSize) return;
    snprintf(buf + n, bufSize - static_cast<uint32_t>(n),
             "st1=0x%02x xfer=%u err=0x%x link(%uMbpsx%u) dpcd(%u rev=0x%02x bw=0x%02x ln=%u) "
             "edid(%u '%s' modes=%u cur=%ux%u@%u)",
             st1, xfers, err, trMbps, trLn, dOk ? 1u : 0u, dRev, dBw, dLn,
             eOk ? 1u : 0u, name, eModes, cw, ch, chz);
}
