// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P) Stage 5C:
//   1. Strictly Read-Only DPU 13.0 / DSI0 / Display-SMMU Survey (`dpu probe|pipes|intf|dsi|smmu`)
//   2. DPU 13.0 120 Hz Zero-Copy Direct Scanout (`dpu-scanout=2`, CB3 + VIG0/VIG1 + CTL0_FLUSH)
//      with UFS CB0 census, 100 ms fault/frame verification, auto-rollback on fault, and clean reset undo
//   3. On-demand BOE XN254 DSI0 DCS `0x0a` read (`dpu dcs_read`) & DCS `0x51` OLED brightness (`dpu bl <N>`)
//
// Hardware truth verified live in Boot #44 (`dpu probe`):
//   - MDSS / DPU 13.0: 0x09800000 (0x1c9000), HW_REV=0xd0010000
//   - CTL0: +0x20000 (ACT_INTF=0x2, FLUSH=+0x20018, mask=0x20003 = VIG0|VIG1|CTL)
//   - VIG0 REC0: +0x2d000, VIG1 REC0: +0x36000 (addr=0xfc800000, stride=6720, 840x2520 each)
//   - INTF1 (DSI0): +0x18f000 (FRAME_COUNT=+0x18f0ac, 120 Hz command-mode auto-refresh)
//   - DSI0: 0x09ac0000 (0x1000), v2.10 (0x200a0000), CTRL=0x1f5, CMD_DMA_CTRL(+0x3c)=0x14000000
//   - apps-smmu: 0x15000000 (0x0d0000), SMR[3]=0x80020800 -> S2CR[3]=0x3 -> CB3 (CBAR=0x1f000, VA64=1, SCTLR=0xe0)
//   - cont_splash_region: 0xfc800000..0xff300000 (43 MiB); last page 0xff2ff000 used for DSI DMA packets.
//
// Gunyah EL2 ISV=1 guarantee: ALL MMIO accesses go through noinline non-writeback ldr/str asm.

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>
#include "Opd2515PowerProto.h"
#include "Opd2515DisplayProto.h"
#include "Opd2515DispIdle.h"
#include "Opd2515IdleDisplay.h"
#include "Opd2515DispGate.h"
#include "Opd2515AodProto.h"
#include "Opd2515Backlight.h"
#include "Opd2515AuxProto.h"
#include "Opd2515Colour.h"
#include "Opd2515Dp.h"
#include "Opd2515DpWide.h"
#include "Opd2515DpProto.h"

extern "C" void opd2515_backlight_publish(int pct);
extern "C" int opd2515_buttons_is_screen_off(void);
extern "C" int opd2515_buttons_is_sleep_paced(void);
extern "C" uint32_t opd2515_quiet_delay_ms(uint32_t mult);
extern "C" int opd2515_dispcold_save(void);      // Opd2515DispCold.cpp
extern "C" int opd2515_dispcold_restore(void);
extern "C" void opd2515_dispcold_hold_pads(uint32_t on);
extern "C" int opd2515_dispcold_alone(int on);

extern "C" {
boolean_t ml_set_interrupts_enabled(boolean_t enable);
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                           uint32_t *out_rb, uint64_t *out_router);
IOReturn armcpu_spi_mask(uint32_t intid, bool masked);
void sm8845_usbcon_register_cmd(int (*fn)(const char *line));
void sm8845_usbcon_register_reset_hook(void (*fn)(void));
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);

volatile uint32_t native_ufs_dpu_state = 0;
extern volatile uint32_t vt_host_frames_decoded;   // qcom_iris/kernel/VtHost.cpp
bool     opd2515_dpu_direct_start(void);
uint32_t native_ufs_dpu_map(unsigned slot, const uint64_t *pages, unsigned count);
bool     opd2515_dpu_flip(uint32_t iova, uint32_t stride);
bool     opd2515_dpu_flushed(void);
void     opd2515_dpu_direct_undo(void);
bool     opd2515_dpu_set_fps(uint32_t hz);
bool     opd2515_dpu_in_fps_switch_guard(void);
uint32_t opd2515_dpu_get_fps(void);
void     opd2515_dpu_idle_tick(uint32_t nowMs, uint32_t inputAgoMs, int off);
int      opd2515_dpu_vblank_register(void (*cb)(void *), void *ctx);
void     opd2515_dpu_vblank_arm(bool enable);
bool     opd2515_dpu_vblank_teardown(void);
uint64_t opd2515_dpu_vblank_last_abs(void);
void     opd2515_dpu_probe_init(void);
void     dpoPrintStatus(void);
int      opd2515_dpu_power_save(void);
int      opd2515_dpu_power_back(void);
uint32_t opd2515_dpu_rest_state(void);
uint32_t opd2515_dpu_aod_map(const uint64_t *pages, uint32_t count);
int      opd2515_dpu_aod_show(uint32_t address, uint32_t level, uint64_t epoch);
int      opd2515_dpu_aod_renew(uint32_t address);
int      opd2515_dpu_aod_alone(uint32_t address);
int      opd2515_dpu_aod_dark(void);
uint32_t opd2515_dpu_aod_shown(void);
void     opd2515_aod_init(void);                 // Opd2515Aod.cpp
bool     opd2515_aod_begin(uint64_t epoch);
void     opd2515_aod_status(void);
}

static int powerBackLocked(uint32_t *bankWords);   // all further down
static bool externalIdle(void);
static bool aodLinkUpLocked(volatile uint8_t *dsi, volatile uint8_t *pkt);
static bool aodBackLocked(volatile uint8_t *dsi, volatile uint8_t *pkt);
static bool aodLeaveLateLocked(volatile uint8_t *dsi, volatile uint8_t *pkt);
static void aodGoneLocked(void);

namespace {

constexpr uint64_t kMdssPhys     = 0x09800000ULL;
constexpr uint64_t kMdssSize     = 0x001c9000ULL;
constexpr uint64_t kDsi0Phys     = 0x09ac0000ULL;
constexpr uint64_t kDsi0Size     = 0x00001000ULL;
constexpr uint64_t kAppsSmmuPhys = 0x15000000ULL;
constexpr uint64_t kAppsSmmuSize = 0x000d0000ULL;

constexpr uint64_t kSplashPhys   = 0xfc800000ULL;
constexpr uint64_t kSplashSize   = 0x02b00000ULL; // 43 MiB
constexpr uint64_t kDsiPktPhys   = kSplashPhys + kSplashSize - 0x1000ULL; // 0xff2ff000

constexpr uint32_t kPanelWidth   = 1680u;
constexpr uint32_t kPanelHeight  = 2520u;
constexpr uint32_t kPanelStride  = 6720u;
constexpr uint32_t kCtl0FlushOff = 0x20018u;
constexpr uint32_t kFlushMask    = (1u << 0) | (1u << 1); // VIG0 | VIG1
constexpr uint32_t kVigRec0[2]   = { 0x2d000u, 0x36000u };
constexpr uint32_t kRecSize      = 0x14u;
constexpr uint32_t kRecXy        = 0x18u;
constexpr uint32_t kRecAddr      = 0x4cu;
constexpr uint32_t kRecStride    = 0x5cu;
constexpr uint32_t kIntf1Frame   = 0x18f0acu;

constexpr uint32_t kDisplaySid   = 0x800u;
constexpr uint32_t kFsrFault     = 0x1feu | (1u << 30) | (1u << 31);
constexpr uint32_t kSctlrOn      = (1u << 12) | (1u << 5) | (1u << 2) | (1u << 1) | (1u << 0); // ASIDPNE|CFRE|AFE|TRE|M
constexpr uint32_t kSctlrCheck   = kSctlrOn & ~(1u << 12);   // read back after a sleep
constexpr uint32_t kTcr32Bit     = (1u << 23) | (3u << 12) | (1u << 10) | (1u << 8) | 32u;     // EPD1, IS WB, 4KB, T0SZ=32
constexpr uint32_t kTcrLpae      = (1u << 31) | (1u << 23) | (3u << 12) | (1u << 10) | (1u << 8);
constexpr uint32_t kTcr2_40Bit   = 2u | (7u << 15);
constexpr uint32_t kMair0        = 0x44u | (0xffu << 8) | (0x04u << 16) | (0xf4u << 24);
constexpr uint32_t kDispAsid     = 0x2du;

constexpr uint32_t kSlotBase       = 0x80000000u;
constexpr uint32_t kSlotBytes      = 32u << 20; // 32 MiB per slot
constexpr uint32_t kSlots          = 4u;
constexpr uint32_t kSlotL3Count    = kSlots * (kSlotBytes >> 21); // 64 L3 tables (0x80000000..0x87ffffff)
constexpr uint32_t kDpoDirBase     = kSlotBase + kSlots * kSlotBytes; // 0x88000000 (4 x 32 MiB dpout direct slots)
constexpr uint32_t kDpoDirSlots    = 4u;
constexpr uint32_t kDpoDirL3Count  = kDpoDirSlots * (kSlotBytes >> 21); // 64 L3 tables (0x88000000..0x8fffffff)
constexpr uint32_t kDpoIova        = kDpoDirBase + kDpoDirSlots * kSlotBytes; // 0x90000000 (2 x 32 MiB static/boot/colorbar halves)
constexpr uint32_t kDpoHalfBytes   = 32u << 20;
constexpr uint32_t kDpoL3Count     = (2u * kDpoHalfBytes) >> 21; // 32 L3 tables (0x90000000..0x93ffffff)
constexpr uint32_t kDpoPagesMax    = kDpoHalfBytes / 4096u;      // 8192 x 4 KiB pages per slot/half
constexpr uint32_t kSplashL3Count  = 22u; // 0xfc800000..0xff3fffff = 22 x 2 MiB
constexpr uint32_t kTotalTables    = 3u + kSlotL3Count + kDpoDirL3Count + kDpoL3Count + kSplashL3Count; // 185 x 4 KiB pages

// DPU 13.0 DP-out block offsets (verified against capture/live.dts)
constexpr uint32_t kDpoTopStatus = 0x001014u;
constexpr uint32_t kDpoTopClear  = 0x001018u;
constexpr uint32_t kDpoUnderBit  = 1u << 24;
constexpr uint32_t kDpoCtl1Off   = opd2515_dpwide::kCtlOff;
constexpr uint32_t kDpoIntf0Off  = opd2515_dpwide::kIntfOff;
constexpr uint32_t kDpoUnderrunCount = 0x268u; // INTF: counts while the interface runs dry
constexpr uint32_t kDpoJournalCap = opd2515_dpwide::kJournalCap;

// DSI 6G v2.10 register offsets
constexpr uint32_t kDsiCtrl      = 0x004u;
constexpr uint32_t kDsiStatus0   = 0x008u;
constexpr uint32_t kDsiFifo      = 0x00cu;
constexpr uint32_t kDsiCmdDmaCtl = 0x03cu;
constexpr uint32_t kDsiDmaBase   = 0x048u;
constexpr uint32_t kDsiDmaLen    = 0x04cu;
constexpr uint32_t kDsiAckErr    = 0x068u;
constexpr uint32_t kDsiRdbk0     = 0x06cu;
constexpr uint32_t kDsiTrigCtl   = 0x084u;
constexpr uint32_t kDsiTrigDma   = 0x090u;
constexpr uint32_t kDsiIntrCtl   = 0x110u;
constexpr uint32_t kDsiRdbkCtl   = 0x1d4u;
constexpr uint32_t kDsiIrqDmaDone = 1u << 0;
constexpr uint32_t kDsiIrqStatus  = 0x01110101u;

constexpr uint32_t kMaskPipes   = 1u << 0;
constexpr uint32_t kMaskIntf    = 1u << 1;
constexpr uint32_t kMaskDsi     = 1u << 2;
constexpr uint32_t kMaskSmmu    = 1u << 3;
constexpr uint32_t kMaskAll     = kMaskPipes | kMaskIntf | kMaskDsi | kMaskSmmu;
constexpr uint32_t kMaskDcsRead = 1u << 4;
constexpr uint32_t kMaskBlSet   = 1u << 5;
constexpr uint32_t kMaskFpsSet  = 1u << 6;
constexpr uint32_t kMaskUlpsTest = 1u << 7;
constexpr uint32_t kMaskHbmSet  = 1u << 8;
constexpr uint32_t kMaskFpsIdle = 1u << 9;

static inline uint64_t pteLeafRo(uint64_t pa) {
    // 4 KiB page leaf: valid|page, AF=1, OSH=2, AP=RO(3), AttrIndx=0(NC), nG=1, UXN|PXN
    return (pa & 0xfffffffff000ULL) | 3ULL | (1ULL << 10) | (2ULL << 8) | (3ULL << 6) | (1ULL << 11) | (3ULL << 53);
}

// Gunyah EL2 requires ISV=1 (no pre/post-index writeback) on any trapped MMIO access.
__attribute__((noinline))
uint32_t mmioRd32(volatile uint8_t *base, uint32_t off) {
    uint32_t v = 0;
    volatile uint8_t *addr = base + off;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(addr) : "memory");
    return v;
}

__attribute__((noinline))
void mmioWr32(volatile uint8_t *base, uint32_t off, uint32_t v) {
    volatile uint8_t *addr = base + off;
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" : : "r"(v), "r"(addr) : "memory");
}

void cleanDcacheRange(void *va, size_t len) {
    uintptr_t p = reinterpret_cast<uintptr_t>(va) & ~uintptr_t(63);
    uintptr_t end = reinterpret_cast<uintptr_t>(va) + len;
    for (; p < end; p += 64) {
        __asm__ volatile("dc civac, %0" : : "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" : : : "memory");
}

IOMemoryMap *mapMmio(uint64_t phys, uint64_t size, volatile uint8_t **outVa) {
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, size);
    if (!mem) return nullptr;
    IOMemoryMap *map = mem->map(kIOMapInhibitCache);
    mem->release();
    if (!map) return nullptr;
    *outVa = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
    return map;
}

// Persistent DPU 13.0 direct-scanout state
struct DirectState {
    IOMemoryMap *mdssMap = nullptr;
    IOMemoryMap *smmuMap = nullptr;
    IOBufferMemoryDescriptor *ptBuf = nullptr;
    volatile uint8_t *mdss = nullptr;
    volatile uint8_t *smmu = nullptr;
    uint8_t *tablesVa = nullptr;
    uint64_t tablesPa = 0;
    uint32_t bank = 0;
    uint32_t pgSz = 0x1000u;
    uint32_t cbBaseOff = 0x80000u;
    uint32_t cbOff = 0;
    uint32_t cb0Off = 0;
    bool     va64 = false;
    bool     live = false;
    bool     tried = false;
    uint32_t found[7] = {}; // TCR2, TTBR0_L, TTBR0_H, TCR, MAIR0, MAIR1, SCTLR
    uint32_t ufsBefore[4] = {};
    uint32_t flipCount = 0;
    uint32_t faultCount = 0;
    uint32_t lastIova = 0;
    uint32_t lastStride = 0;
};
static DirectState gDir;
static volatile uint32_t gFlipHold = 0u;   // pictures are only remembered
static opd2515_dispgate::Gate gMdss = {};  // shut while the display's power domains are off
struct MdssUse : opd2515_dispgate::Use {
    MdssUse() : Use(gMdss) {}
};
static volatile uint32_t gAodShown = 0u;   // the level of the always-on picture, 0 = none is shown; written under gDsiLock
static opd2515_aod::Leave gAodLeave = {};  // under gDsiLock
static bool gAodEnding = false;            // under gDsiLock: shown, but the way to a dark panel has begun, "display off" may arrive or not

static inline uint64_t *ptPage(uint32_t idx) {
    return reinterpret_cast<uint64_t *>(gDir.tablesVa + static_cast<size_t>(idx) * 4096u);
}

static void spinUs(uint32_t us) {   // by the 19.2 MHz counter alone, also with interrupts masked
    uint64_t t0 = 0, t = 0;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(t0));
    do { __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(t)); } while ((t - t0) * 10u < us * 192ull);
}

void cbTlbAll(bool alone = false) {
    mmioWr32(gDir.smmu, gDir.cbOff + 0x618u, 0u); // TLBIALL
    mmioWr32(gDir.smmu, gDir.cbOff + 0x7f0u, 0u); // TLBSYNC
    for (uint32_t i = 0; i < 1000u; ++i) {
        if ((mmioRd32(gDir.smmu, gDir.cbOff + 0x7f4u) & 1u) == 0u) break;
        if (alone) spinUs(10); else IODelay(10);
    }
}

#include "Opd2515PanelMask.h"

// RC 1.1 sits after the two 840-pixel mixers in physical panel space.
// See OPPO SM8845 alor-sde-common.dtsi and the SDE RC / unified DSPP flush
// descriptions. Both halves use the same stream, loaded through RC0 once.
constexpr uint32_t kRcBase[] = {0x109800u, 0x111800u};
constexpr uint32_t kRcEnable = 0x0f11u; // All four slices, top and bottom.
constexpr uint32_t kRcFlush = 1u << 29;
constexpr uint32_t kRcRegisters[] = {0x04, 0x08, 0x0c, 0x10, 0x14, 0x18, 0x1c, 0x20, 0x24, 0x34};
constexpr uint32_t kRcRegisterCount = sizeof(kRcRegisters) / sizeof(kRcRegisters[0]);
static uint32_t gRcSaved[2][kRcRegisterCount];
static bool gRcOwned = false;
// CTL0 DSPP_0_FLUSH and DSPP_1_FLUSH, one word per block. They are written and never read back: a write replaces the
// sub-blocks the next frame takes over, so each write names every block in use. An unchanged block taken over again stays as it is.
constexpr uint32_t kCtl0DsppFlushOff = 0x2013cu;
constexpr uint32_t kDsppFlushPcc     = 1u << 4;
constexpr uint32_t kDsppFlushRc      = 1u << 10;
static bool colourOn(void);   // further down

void stagePanelMaskFlush() {
    const uint32_t bits = kDsppFlushRc | (colourOn() ? kDsppFlushPcc : 0u);
    for (uint32_t d = 0u; d < 2u; ++d) mmioWr32(gDir.mdss, kCtl0DsppFlushOff + 4u * d, bits);
}

void restorePanelMask() {
    for (uint32_t i = 0; i < 2; ++i) {
        for (uint32_t j = 0; j < kRcRegisterCount; ++j)
            mmioWr32(gDir.mdss, kRcBase[i] + kRcRegisters[j], gRcSaved[i][j]);
    }
    stagePanelMaskFlush();
    gRcOwned = false;
}

constexpr uint32_t kMaskWords = sizeof(kMaskData) / sizeof(kMaskData[0]);
static_assert(kMaskWords <= 2720 && kMaskSliceWidth * 4 == kPanelWidth, "RC geometry or capacity");

// Loads the shape and switches both units on. Taken over with the first frame after the CTL0 flush, which is the caller's.
void writePanelMask() {
    volatile uint8_t *mdss = gDir.mdss;
    // The data port consumes the low and high 18 bits in sequence. The
    // initial strobe selects SRAM address zero, then the port auto-increments.
    for (uint32_t i = 0; i < kMaskWords; ++i) {
        uint32_t low = static_cast<uint32_t>(kMaskData[i] & 0x3ffffu);
        if (i == 0) low |= 1u << 30;
        mmioWr32(mdss, kRcBase[0] + 0x28, low);
        mmioWr32(mdss, kRcBase[0] + 0x28, static_cast<uint32_t>(kMaskData[i] >> 18));
    }
    for (uint32_t base : kRcBase) {
        mmioWr32(mdss, base + 0x34, 0); // Full-frame update, Y origin zero.
        mmioWr32(mdss, base + 0x24, 1); // Dual-pipe merge.
        mmioWr32(mdss, base + 0x08, kMaskTopEnd | (kMaskBottomStart << 16));
        constexpr uint32_t widths = kMaskSliceWidth | (kMaskSliceWidth << 16);
        mmioWr32(mdss, base + 0x0c, widths);
        mmioWr32(mdss, base + 0x10, widths);
        for (uint32_t j = 0; j < 4; ++j) {
            uint32_t pair = kMaskOffsets[2 * j] | (kMaskOffsets[2 * j + 1] << 16);
            mmioWr32(mdss, base + 0x14 + j * 4, pair);
        }
        mmioWr32(mdss, base + 4, kRcEnable);
    }
    stagePanelMaskFlush();
}

// The RC units and their SRAM lose the mask with the display's power, and opd2515_dispcold keeps no RC words. After a
// rebuild, while the panel still sleeps: the flush is taken over with the first frame after its wake.
// opd2515_dpu_direct_undo() does not take gDsiLock: if direct scan-out ended during the write, its configuration goes back.
void panelMaskBack() {
    if (!gRcOwned || !gDir.live || !gDir.mdss) return;
    writePanelMask();
    if (!__atomic_load_n(&gDir.live, __ATOMIC_ACQUIRE)) restorePanelMask();
    mmioWr32(gDir.mdss, kCtl0FlushOff, kRcFlush);
}

void initPanelMask() {
    unsigned enabled = 1;
    if (PE_parse_boot_argn("dpu-panel-mask", &enabled, sizeof(enabled)) && !enabled) return;

    volatile uint8_t *mdss = gDir.mdss;
    // The direct-start handoff already checked HW_REV and VIG0/1. Only take
    // over idle RC units on CTL0 driving LM0+LM1 to the built-in DSI panel.
    if (mmioRd32(mdss, 0x20130u) != 3u || mmioRd32(mdss, 0x200f4u) != 2u ||
        (mmioRd32(mdss, kCtl0FlushOff) & kRcFlush)) {
        sm8845_usbcon_printf("[dpu] RC skipped: unexpected topology or pending flush\r\n");
        return;
    }
    constexpr uint32_t mixerSize = (kPanelHeight << 16) | (kPanelWidth / 2);
    for (uint32_t i = 0; i < 2; ++i) {
        if (mmioRd32(mdss, 0x104004u + i * 0x8000u) != mixerSize ||
            mmioRd32(mdss, kRcBase[i]) != 0x20000000u || mmioRd32(mdss, kRcBase[i] + 4)) {
            sm8845_usbcon_printf("[dpu] RC%u skipped: busy or incompatible handoff\r\n", i);
            return;
        }
        for (uint32_t j = 0; j < kRcRegisterCount; ++j)
            gRcSaved[i][j] = mmioRd32(mdss, kRcBase[i] + kRcRegisters[j]);
    }

    writePanelMask();
    const uint32_t frame = mmioRd32(mdss, kIntf1Frame);
    mmioWr32(mdss, kCtl0FlushOff, kRcFlush);
    for (unsigned i = 0; i < 45; ++i) {
        IOSleep(1);
        if (mmioRd32(mdss, kIntf1Frame) == frame || (mmioRd32(mdss, kCtl0FlushOff) & kRcFlush))
            continue;
        if (mmioRd32(mdss, kRcBase[0] + 4) == kRcEnable && mmioRd32(mdss, kRcBase[1] + 4) == kRcEnable) {
            gRcOwned = true;
            sm8845_usbcon_printf("[dpu] RC panel mask active (%u words)\r\n", kMaskWords);
            return;
        }
    }
    restorePanelMask();
    mmioWr32(mdss, kCtl0FlushOff, kRcFlush);
    sm8845_usbcon_printf("[dpu] RC latch failed, restored panel configuration\r\n");
}

void pipesToPanel(bool waitFlush) {
    for (uint32_t p = 0; p < 2u; ++p) {
        mmioWr32(gDir.mdss, kVigRec0[p] + kRecAddr, static_cast<uint32_t>(kSplashPhys));
        mmioWr32(gDir.mdss, kVigRec0[p] + kRecStride, kPanelStride);
    }
    uint32_t flush = kFlushMask;
    if (gRcOwned) {
        restorePanelMask();
        flush |= kRcFlush;
    }
    mmioWr32(gDir.mdss, kCtl0FlushOff, flush);
    if (waitFlush) {
        for (uint32_t i = 0; i < 60u; ++i) {
            if ((mmioRd32(gDir.mdss, kCtl0FlushOff) & flush) == 0u) break;
            IODelay(500);
        }
    }
}

void restoreBank() {
    mmioWr32(gDir.smmu, gDir.cbOff + 0x00u, gDir.found[6]); // SCTLR as found
    cbTlbAll();
    uint32_t fsr = mmioRd32(gDir.smmu, gDir.cbOff + 0x58u);
    if (fsr) mmioWr32(gDir.smmu, gDir.cbOff + 0x58u, fsr);
    mmioWr32(gDir.smmu, gDir.cbOff + 0x20u, gDir.found[1]);
    mmioWr32(gDir.smmu, gDir.cbOff + 0x24u, gDir.found[2]);
    mmioWr32(gDir.smmu, gDir.cbOff + 0x30u, gDir.found[3]);
    mmioWr32(gDir.smmu, gDir.cbOff + 0x38u, gDir.found[4]);
    mmioWr32(gDir.smmu, gDir.cbOff + 0x3cu, gDir.found[5]);
    if (gDir.va64) {
        mmioWr32(gDir.smmu, gDir.cbOff + 0x10u, gDir.found[0]);
    }
}

static volatile uint32_t gProbeBusy = 0;
static volatile uint32_t gProbeMask = 0;
static volatile uint32_t gBlTarget  = opd2515_bl::dbv(55);
static volatile uint32_t gBlAppliedDbv = opd2515_bl::dbv(55);
static volatile uint32_t gBlAlsTargetDbv = opd2515_bl::dbv(55);
static volatile uint32_t gAlsRampGen = 0u;
static volatile uint32_t gAlsRampBusy = 0u;
static volatile uint64_t gManualUntil = 0;
static volatile int32_t  gBlCurPct  = 55;
static volatile uint64_t gFpsSwitchBlGuardUntil = 0ULL;
static volatile uint32_t gFpsTarget = 120u;
static volatile uint32_t gFpsCur    = 120u; // what the panel runs at, 0 = not known
static volatile uint32_t gFpsUser   = 120u; // what macOS or `dpu fps` selected
// Still picture / ProMotion controller (Opd2515DispIdle.h), serialized by gProMotionLock (outer to gArefLock).
static IOLock *gProMotionLock = nullptr;
static opd2515_dispidle::Controller gPmCtrl = {};
static volatile uint32_t gIdleRefreshHz = 0u; // atomic mirror of gPmCtrl.idleRefreshHz for leaf arefSet()
extern "C" volatile uint32_t opd2515_fb_idle_fps;
extern "C" volatile uint64_t opd2515_fb_idle_pace_packed;
static inline void publishIdlePaceMirrors(uint32_t fps, uint32_t afterMs) {
    __atomic_store_n(&opd2515_fb_idle_pace_packed, opd2515_dispidle::packIdlePace(fps, afterMs), __ATOMIC_RELEASE);
    __atomic_store_n(&opd2515_fb_idle_fps, fps, __ATOMIC_RELEASE);
}
static IOSimpleLock *gArefLock = nullptr;       // the autorefresh register and the next three
static opd2515_dispidle::Autoref gAref = { 0x80000001u, 0u };
static uint32_t gArefHold   = 0u;               // the panel's sleep owns the register
static uint32_t gArefSlowCnt = 0u;
static volatile uint32_t gUlpsEnable = 1u;
static volatile uint32_t gUlpsActive = 0u;
static volatile uint32_t gUlpsEnterCnt = 0u;
static volatile uint32_t gUlpsExitCnt  = 0u;
static volatile uint32_t gSavedAutoref = 0x80000001u;
static volatile uint32_t gSavedPhyClkLn = 0u;
static IOLock *gDsiLock = nullptr;
static IOLock *gCb3Lock = nullptr;
static IOSimpleLock *gVblankSpinLock = nullptr;
// Under gDsiLock. DMA completion is controller feedback, not a panel ACK.
// Preserve the attempted entry mask even if recovery immediately exits ULPS.
static OpdPanelResult gPanelResult = {0, 0, 0, 0, 0, false, false, "none", 0};
static bool gPanelAsleep = false; // guarded by gDsiLock
static opd2515_disp::DsiCmdBatch gFpsBatch;
static opd2515_disp::DpuVblankState gVblank;
static volatile uint32_t gVblankOptIn = 0u; // Hot-Toggle First: default OFF unless dpu-hw-vblank=1

// ---- Colour temperature (`dpu colour`), default off ----
// One PCC block per half of the picture, behind each of the two mixers. Registers: Linux drivers/gpu/drm/msm/disp/dpu1/dpu_hw_dspp.c (PCC v4 and up).
constexpr uint32_t kPcc0Off          = 0x107700u;
constexpr uint32_t kPccStep          = 0x8000u;
constexpr uint32_t kPccCoeffFirst    = 0x04u, kPccCoeffLast = 0x7cu;
constexpr uint32_t kPccRed           = 0x10u, kPccGreen = 0x20u, kPccBlue = 0x30u;
constexpr uint32_t kFlushDspp        = 1u << 29;
static volatile uint32_t gColourKelvin = 0u;       // 0 = off, the blocks stay bypassed
static bool colourOn(void) { return gColourKelvin != 0u; }

// The new values are taken over with the next frame. After a deep sleep powerBackLocked() writes them again.
static bool colourWrite(uint32_t kelvin) {
    const MdssUse use;
    if (!gDir.live || !gDir.mdss || !use.ok) return false;
    const opd2515_colour::Gains g = opd2515_colour::fromKelvin(kelvin);
    const uint32_t on = opd2515_colour::neutral(g) ? 0u : 1u;
    for (uint32_t d = 0u; d < 2u; ++d) {
        const uint32_t pcc = kPcc0Off + d * kPccStep;
        for (uint32_t o = kPccCoeffFirst; o <= kPccCoeffLast; o += 4u)
            mmioWr32(gDir.mdss, pcc + o, o == kPccRed ? g.r : o == kPccGreen ? g.g : o == kPccBlue ? g.b : 0u);
        mmioWr32(gDir.mdss, pcc, on);
    }
    // Serial `dpu colour` comes here without gDsiLock. Set before the flush, so a mask flush written meanwhile names PCC as well.
    gColourKelvin = on ? kelvin : 0u;
    for (uint32_t d = 0u; d < 2u; ++d) mmioWr32(gDir.mdss, kCtl0DsppFlushOff + 4u * d, kDsppFlushPcc | (gRcOwned ? kDsppFlushRc : 0u));
    __asm__ volatile("dsb sy" ::: "memory");
    mmioWr32(gDir.mdss, kCtl0FlushOff, kFlushDspp);
    return true;
}

uint32_t vblankRdMdss(void *, uint32_t off) {
    const MdssUse use;
    return gDir.mdss && use.ok ? mmioRd32(gDir.mdss, off) : 0u;
}
void vblankWrMdss(void *, uint32_t off, uint32_t val) {
    const MdssUse use;   // macOS arms and disarms when it likes; vblankResume sets the mask once the panel is awake
    if (gDir.mdss && use.ok) mmioWr32(gDir.mdss, off, val);
}
void vblankMaskGic(void *, bool masked) {
    (void)armcpu_spi_mask(opd2515_disp::kMdssGicIntId, masked);
}
uint64_t vblankNowAbs(void *) {
    return mach_absolute_time();
}
void vblankBarrier(void *) {
    __asm__ volatile("dsb sy" ::: "memory");
}
// L-09: thread context uses ml_set_interrupts_enabled(FALSE) + IOSimpleLockLock (lck_spin_lock,
// never _nopreempt); hard-IRQ context uses IOSimpleLockLock directly on the same spinlock.
uintptr_t vblankLockIrqSave(void *) {
    const boolean_t prev = ml_set_interrupts_enabled(FALSE);
    if (gVblankSpinLock) IOSimpleLockLock(gVblankSpinLock);
    return static_cast<uintptr_t>(prev);
}
void vblankUnlockIrqRestore(void *, uintptr_t flags) {
    if (gVblankSpinLock) IOSimpleLockUnlock(gVblankSpinLock);
    (void)ml_set_interrupts_enabled(static_cast<boolean_t>(flags));
}
void vblankLockIsr(void *) {
    if (gVblankSpinLock) IOSimpleLockLock(gVblankSpinLock);
}
void vblankUnlockIsr(void *) {
    if (gVblankSpinLock) IOSimpleLockUnlock(gVblankSpinLock);
}
void vblankPause(void *) {
    IODelay(1);
}
void dpuVblankIsr(void *) {
    opd2515_disp::vblankHandleIrq(&gVblank);
}

__attribute__((noinline))
void initDpuHwVblankLocked() {
    if (__atomic_load_n(&gVblank.attached, __ATOMIC_ACQUIRE) != 0u || !gDir.mdss) return;
    unsigned optIn = 0u;
    (void)PE_parse_boot_argn("dpu-hw-vblank", &optIn, sizeof(optIn));
    __atomic_store_n(&gVblankOptIn, optIn ? 1u : 0u, __ATOMIC_RELEASE);
    if (optIn == 0u) return;

    if (!gVblankSpinLock) gVblankSpinLock = IOSimpleLockAlloc();
    if (!gVblankSpinLock) {
        sm8845_usbcon_printf("[dpu] vblank: spinlock alloc failed, staying on software PLL\r\n");
        return;
    }

    const opd2515_disp::DpuVblankIo io = {
        nullptr,
        vblankRdMdss, vblankWrMdss, vblankMaskGic, vblankNowAbs, vblankBarrier,
        vblankLockIrqSave, vblankUnlockIrqRestore, vblankLockIsr, vblankUnlockIsr, vblankPause
    };
    opd2515_disp::vblankInit(&gVblank, io);
    opd2515_disp::vblankWriteRdPtrMask(&gVblank, false, true);

    uint32_t rb = 0u;
    uint64_t rt = 0ULL;
    const IOReturn kr = armcpu_spi_attach(opd2515_disp::kMdssGicIntId, false, dpuVblankIsr, nullptr, &rb, &rt);
    if (kr != kIOReturnSuccess) {
        sm8845_usbcon_printf("[dpu] vblank: GIC SPI %u (INTID %u) attach failed (kr=0x%x), staying on software PLL\r\n",
                             opd2515_disp::kMdssGicSpi, opd2515_disp::kMdssGicIntId,
                             static_cast<unsigned>(kr));
        return;
    }
    (void)armcpu_spi_mask(opd2515_disp::kMdssGicIntId, true);
    __atomic_store_n(&gVblank.attached, 1u, __ATOMIC_RELEASE);
    sm8845_usbcon_printf("[dpu] vblank: INTF_1 RD_PTR IRQ armed on GIC SPI %u (INTID %u, rb=0x%x rt=0x%llx)\r\n",
                         opd2515_disp::kMdssGicSpi, opd2515_disp::kMdssGicIntId,
                         rb, static_cast<unsigned long long>(rt));
}

__attribute__((noinline))
void printVblankStatus() {
    const MdssUse use;
    volatile uint8_t *mdss = use.ok ? gDir.mdss : nullptr;
    IOMemoryMap *tmpMdss = nullptr;
    if (!mdss && use.ok) tmpMdss = mapMmio(kMdssPhys, kMdssSize, &mdss);
    const uint32_t hwIntr = mdss ? mmioRd32(mdss, opd2515_disp::kMdssHwIntrStatusOff) : 0u;
    const uint32_t tearEn = mdss ? mmioRd32(mdss, opd2515_disp::kIntf1TearIntrEnOff) : 0u;
    const uint32_t tearSt = mdss ? mmioRd32(mdss, opd2515_disp::kIntf1TearIntrStatOff) : 0u;
    if (tmpMdss) tmpMdss->release();

    sm8845_usbcon_printf(
        "\r\n[dpu] vblank: optin=%u attached=%u armed=%u soft_off=%u susp=%u fault=%u storm=%u irqs=%llu last=%llu\r\n",
        __atomic_load_n(&gVblankOptIn, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gVblank.attached, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gVblank.armed, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gVblank.softDisabled, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gVblank.suspended, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gVblank.faulted, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gVblank.nonMdpStorm, __ATOMIC_ACQUIRE),
        static_cast<unsigned long long>(__atomic_load_n(&gVblank.irqCount, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(opd2515_disp::vblankLastAbs(&gVblank)));
    sm8845_usbcon_printf(
        "[dpu]   empty=%u spur=%u(s=%u) non_mdp=%u(mask=0x%x) disarmed=%u drain=%u | HW=0x%08x EN=0x%08x ST=0x%08x\r\n",
        __atomic_load_n(&gVblank.emptyIrqs, __ATOMIC_RELAXED),
        __atomic_load_n(&gVblank.spuriousTotal, __ATOMIC_RELAXED),
        __atomic_load_n(&gVblank.spuriousStreak, __ATOMIC_RELAXED),
        __atomic_load_n(&gVblank.nonMdpIrqs, __ATOMIC_RELAXED),
        __atomic_load_n(&gVblank.nonMdpSeenMask, __ATOMIC_RELAXED),
        __atomic_load_n(&gVblank.disarmedIrqs, __ATOMIC_RELAXED),
        __atomic_load_n(&gVblank.drainLoops, __ATOMIC_RELAXED),
        hwIntr, tearEn, tearSt);
}

void dumpMdssAndPipes(volatile uint8_t *mdss) {
    uint32_t hwVer   = mmioRd32(mdss, 0x00000u);
    uint32_t hwIntr  = mmioRd32(mdss, 0x00010u);
    uint32_t mdpVer  = mmioRd32(mdss, 0x01000u);
    uint32_t intfSel = mmioRd32(mdss, 0x01004u);
    uint32_t mdpIntr = mmioRd32(mdss, 0x01014u);
    sm8845_usbcon_printf(
        "\r\n[dpu] MDSS@0x09800000: HW_REV=0x%08x HW_INTR=0x%08x | MDP_VER=0x%08x INTF_SEL=0x%08x MDP_INTR=0x%08x\r\n",
        hwVer, hwIntr, mdpVer, intfSel, mdpIntr);

    for (uint32_t c = 0; c < 3; ++c) {
        uint32_t base = 0x20000u + c * 0x1000u;
        uint32_t top  = mmioRd32(mdss, base + 0x00u);
        uint32_t flsh = mmioRd32(mdss, base + 0x18u);
        uint32_t act  = mmioRd32(mdss, base + 0xf4u);
        uint32_t fpa  = mmioRd32(mdss, base + 0xfcu);
        if (top || flsh || act || fpa || c == 0) {
            sm8845_usbcon_printf("[dpu]   CTL%u(+0x%x): TOP=0x%08x FLUSH=0x%08x ACT_INTF=0x%08x FETCH_ACTIVE=0x%08x\r\n",
                                 c, base, top, flsh, act, fpa);
        }
    }

    if (gRcOwned) {
        sm8845_usbcon_printf("[dpu] RC panel mask: op=%x,%x rows=%x,%x\r\n",
            mmioRd32(mdss, kRcBase[0] + 4), mmioRd32(mdss, kRcBase[1] + 4),
            mmioRd32(mdss, kRcBase[0] + 8), mmioRd32(mdss, kRcBase[1] + 8));
    }
    static const uint32_t kAllVig[4] = { 0x2d000u, 0x36000u, 0x3f000u, 0x48000u };
    for (uint32_t i = 0; i < 4; ++i) {
        uint32_t b = kAllVig[i];
        uint32_t ssz = mmioRd32(mdss, b + 0x14u);
        uint32_t sxy = mmioRd32(mdss, b + 0x18u);
        uint32_t osz = mmioRd32(mdss, b + 0x1cu);
        uint32_t oxy = mmioRd32(mdss, b + 0x20u);
        uint32_t fmt = mmioRd32(mdss, b + 0x30u);
        uint32_t adr = mmioRd32(mdss, b + 0x4cu);
        uint32_t str = mmioRd32(mdss, b + 0x5cu);
        uint32_t cur = mmioRd32(mdss, b + 0x64u);
        sm8845_usbcon_printf(
            "[dpu]   VIG%u(+0x%x): addr=0x%08x cur=0x%08x stride=%u fmt=0x%08x src=%ux%u@(%u,%u) out=%ux%u@(%u,%u)\r\n",
            i, b, adr, cur, str & 0xffffu, fmt,
            ssz & 0xffffu, ssz >> 16, sxy & 0xffffu, sxy >> 16,
            osz & 0xffffu, osz >> 16, oxy & 0xffffu, oxy >> 16);
    }
    // True SSPP_SRC_FORMAT / UNPACK_PATTERN live at VIG base (0x2c000 / 0x35000), not REC0 (+0x1000)
    for (uint32_t p = 0; p < 2u; ++p) {
        uint32_t sb = opd2515_disp::kVigSsppBase[p];
        uint32_t sfmt = mmioRd32(mdss, sb + opd2515_disp::kSsppSrcFormatOff);
        uint32_t upat = mmioRd32(mdss, sb + opd2515_disp::kSsppUnpackPatOff);
        uint32_t opmd = mmioRd32(mdss, sb + 0x38u);
        sm8845_usbcon_printf("[dpu]   VIG%u_SSPP(+0x%x): SRC_FORMAT=0x%08x UNPACK_PAT=0x%08x OP_MODE=0x%08x\r\n",
                             p, sb, sfmt, upat, opmd);
    }
}

void dumpIntf(volatile uint8_t *mdss) {
    static const uint32_t kIntfOff[3] = { 0x18e000u, 0x18f000u, 0x190000u };
    uint32_t f0[3] = {}, r0[3] = {}, l0[3] = {};
    for (uint32_t i = 0; i < 3; ++i) {
        uint32_t b = kIntfOff[i];
        f0[i] = mmioRd32(mdss, b + 0x0acu);
        l0[i] = mmioRd32(mdss, b + 0x0b0u);
        r0[i] = mmioRd32(mdss, b + 0x298u);
    }
    IOSleep(100);
    for (uint32_t i = 0; i < 3; ++i) {
        uint32_t b    = kIntfOff[i];
        uint32_t en   = mmioRd32(mdss, b + 0x000u);
        uint32_t cen  = mmioRd32(mdss, b + 0x0a8u);
        uint32_t f1   = mmioRd32(mdss, b + 0x0acu);
        uint32_t l1   = mmioRd32(mdss, b + 0x0b0u);
        uint32_t ten  = mmioRd32(mdss, b + 0x284u);
        uint32_t tcfg = mmioRd32(mdss, b + 0x288u);
        uint32_t tini = mmioRd32(mdss, b + 0x294u);
        uint32_t r1   = mmioRd32(mdss, b + 0x298u);
        uint32_t aref = mmioRd32(mdss, b + 0x2b4u);
        if (en || cen || f1 || ten || aref || i == 1) {
            sm8845_usbcon_printf(
                "[dpu]   INTF%u(+0x%x): EN=%u CNT_EN=0x%x FR=%u->%u(+%u/100ms) LN=%u->%u | TEAR en=0x%x cfg=0x%x init=%u rdptr=%u->%u autoref=0x%x\r\n",
                i, b, en, cen, f0[i], f1, f1 - f0[i], l0[i], l1,
                ten, tcfg, tini, r0[i] & 0xffffu, r1 & 0xffffu, aref);
        }
    }
}

void dumpDsi0() {
    volatile uint8_t *dsi = nullptr;
    IOMemoryMap *map = mapMmio(kDsi0Phys, kDsi0Size, &dsi);
    if (!map) {
        sm8845_usbcon_printf("[dpu] DSI0 map failed\r\n");
        return;
    }
    uint32_t laneSt  = mmioRd32(dsi, opd2515_disp::kDsiLaneStatusOff);
    uint32_t laneCtl = mmioRd32(dsi, opd2515_disp::kDsiLaneCtrlOff);
    uint32_t clkCtl  = mmioRd32(dsi, opd2515_disp::kDsiClkCtrlOff);
    uint32_t clkSt   = mmioRd32(dsi, opd2515_disp::kDsiClkStatusOff);
    sm8845_usbcon_printf(
        "[dpu] DSI0@0x09ac0000: REV=0x%08x CTRL=0x%08x STAT=0x%08x FIFO=0x%08x\r\n"
        "[dpu]   CMD_DMA_CTRL=0x%08x DMA_BASE=0x%08x DMA_LEN=0x%08x ACK_ERR=0x%08x\r\n"
        "[dpu]   TRIG_CTRL=0x%08x INTR_CTRL=0x%08x RDBK_CTRL=0x%08x\r\n"
        "[dpu]   LANE_STATUS=0x%08x (ulps=0x%02x) LANE_CTRL=0x%08x CLK_CTRL=0x%08x CLK_STATUS=0x%08x\r\n",
        mmioRd32(dsi, 0x000u), mmioRd32(dsi, kDsiCtrl), mmioRd32(dsi, kDsiStatus0), mmioRd32(dsi, kDsiFifo),
        mmioRd32(dsi, kDsiCmdDmaCtl), mmioRd32(dsi, kDsiDmaBase), mmioRd32(dsi, kDsiDmaLen), mmioRd32(dsi, kDsiAckErr),
        mmioRd32(dsi, kDsiTrigCtl), mmioRd32(dsi, kDsiIntrCtl), mmioRd32(dsi, kDsiRdbkCtl),
        laneSt, opd2515_disp::dsiLanesInUlps(laneSt), laneCtl, clkCtl, clkSt);
    map->release();

    volatile uint8_t *phy = nullptr;
    IOMemoryMap *phyMap = mapMmio(opd2515_disp::kDsiPhy0Phys, opd2515_disp::kDsiPhy0Size, &phy);
    if (phyMap) {
        uint32_t ulpsSt = mmioRd32(phy, opd2515_disp::kDsiPhyUlpsStatOff);
        uint32_t idleSt = mmioRd32(phy, opd2515_disp::kDsiPhyIdleStatOff);
        sm8845_usbcon_printf(
            "[dpu] DSI_PHY0@0x09ac1000: REV=0x%08x REQ_A4=0x%08x EXIT_A8=0x%08x CLR_AC=0x%08x ULPS_148=0x%08x(in=0x%02x) IDLE_14C=0x%08x CLK_414=0x%08x\r\n",
            mmioRd32(phy, 0x000u), mmioRd32(phy, 0x0a4u), mmioRd32(phy, 0x0a8u), mmioRd32(phy, 0x0acu),
            ulpsSt, opd2515_disp::dsiPhyLanesInUlps(ulpsSt), idleSt, mmioRd32(phy, opd2515_disp::kDsiPhyClkLnCfgOff));
        phyMap->release();
    }
}

void dumpDisplaySmmu() {
    volatile uint8_t *smmu = nullptr;
    IOMemoryMap *map = mapMmio(kAppsSmmuPhys, kAppsSmmuSize, &smmu);
    if (!map) {
        sm8845_usbcon_printf("[dpu] apps-smmu map failed\r\n");
        return;
    }
    uint32_t idr0 = mmioRd32(smmu, 0x020u);
    uint32_t idr1 = mmioRd32(smmu, 0x024u);
    uint32_t nSmrg = idr0 & 0xffu;
    uint32_t nCb   = idr1 & 0xffu;
    uint32_t pgSz  = (idr1 & (1u << 31)) ? 0x10000u : 0x1000u;
    uint32_t numPg = 1u << (((idr1 >> 28) & 7u) + 1u);
    uint32_t cbBaseOff = numPg * pgSz;
    sm8845_usbcon_printf("[dpu] apps-smmu@0x15000000: smrg=%u cb=%u pgSz=0x%x cbBase=+0x%x\r\n",
                         nSmrg, nCb, pgSz, cbBaseOff);

    for (uint32_t i = 0; i < nSmrg && i < 128u; ++i) {
        uint32_t smr  = mmioRd32(smmu, 0x800u + i * 4u);
        if (!(smr & (1u << 31))) continue;
        uint32_t s2cr = mmioRd32(smmu, 0xc00u + i * 4u);
        uint32_t sid  = smr & 0x7fffu;
        uint32_t mask = (smr >> 16) & 0x7fffu;
        bool isDisp = ((sid & ~mask) == (kDisplaySid & ~mask)) || ((sid & 0x0f00u) == 0x0800u);
        if (i == 0 || isDisp) {
            uint32_t type = (s2cr >> 16) & 3u;
            uint32_t cb   = s2cr & 0xffu;
            sm8845_usbcon_printf("[dpu]   SMR[%u]=0x%08x (sid=0x%04x mask=0x%04x) -> S2CR=0x%08x (type=%u cb=%u)%s\r\n",
                                 i, smr, sid, mask, s2cr, type, cb, isDisp ? " [DISP]" : " [UFS]");
            if (isDisp && type == 0 && cb < nCb) {
                uint32_t gr1  = pgSz;
                uint32_t cbar = mmioRd32(smmu, gr1 + 0x000u + cb * 4u);
                uint32_t cba2 = mmioRd32(smmu, gr1 + 0x800u + cb * 4u);
                uint32_t cbo  = cbBaseOff + cb * pgSz;
                if (cbo + 0x60u <= kAppsSmmuSize) {
                    sm8845_usbcon_printf(
                        "[dpu]     CB%u: CBAR=0x%08x CBA2R=0x%08x SCTLR=0x%08x TCR=0x%08x TCR2=0x%08x TTBR0=0x%08x_%08x MAIR0=0x%08x FSR=0x%08x\r\n",
                        cb, cbar, cba2,
                        mmioRd32(smmu, cbo + 0x00u), mmioRd32(smmu, cbo + 0x30u), mmioRd32(smmu, cbo + 0x10u),
                        mmioRd32(smmu, cbo + 0x24u), mmioRd32(smmu, cbo + 0x20u),
                        mmioRd32(smmu, cbo + 0x38u), mmioRd32(smmu, cbo + 0x58u));
                }
            }
        }
    }
    map->release();
}

// On-demand DSI0 6G v2.10 DMA packet helper (uses identity-mapped 0xff2ff000 page at end of splash_region).
bool dsi0SendDma(volatile uint8_t *dsi, volatile uint8_t *pktVa, const uint32_t *words, uint32_t nWords, uint32_t byteLen, const char *label, bool quiet = false) {
    uint32_t ctrl = mmioRd32(dsi, kDsiCtrl);
    if ((ctrl & 0x05u) != 0x05u) {
        sm8845_usbcon_printf("[dpu] dsi %s: refused (CTRL=0x%08x not CMD enabled)\r\n", label, ctrl);
        return false;
    }
    // Wait briefly if CMD DMA engine is busy
    for (uint32_t i = 0; i < 200u; ++i) {
        if ((mmioRd32(dsi, kDsiStatus0) & (1u << 3)) == 0u) break;
        IODelay(50);
    }
    if (mmioRd32(dsi, kDsiStatus0) & (1u << 3)) {
        sm8845_usbcon_printf("[dpu] dsi %s: CMD_DMA_BUSY timeout (STAT=0x%08x)\r\n", label, mmioRd32(dsi, kDsiStatus0));
        return false;
    }

    uint32_t savedDmaCtl  = mmioRd32(dsi, kDsiCmdDmaCtl);
    uint32_t savedTrigCtl = mmioRd32(dsi, kDsiTrigCtl);

    for (uint32_t i = 0; i < nWords; ++i) {
        mmioWr32(pktVa, i * 4u, words[i]);
    }
    mmioWr32(pktVa, nWords * 4u, 0xffffffffu);
    cleanDcacheRange(const_cast<uint8_t *>(pktVa), (nWords + 1u) * 4u);

    // Preserve existing DMA_CTRL bits, ensure FROM_FB(28) | LOW_POWER(26)
    mmioWr32(dsi, kDsiCmdDmaCtl, (savedDmaCtl & ~0x00000000u) | (1u << 28) | (1u << 26));
    // Clear stale CMD_DMA_DONE status bit only
    uint32_t intr0 = mmioRd32(dsi, kDsiIntrCtl);
    mmioWr32(dsi, kDsiIntrCtl, (intr0 & ~kDsiIrqStatus) | kDsiIrqDmaDone);
    mmioWr32(dsi, kDsiDmaBase, static_cast<uint32_t>(kDsiPktPhys));
    mmioWr32(dsi, kDsiDmaLen, byteLen);

    uint64_t t0 = mach_absolute_time();
    mmioWr32(dsi, kDsiTrigDma, 1u);

    bool ok = false;
    uint64_t ns = 0;
    for (;;) {
        uint32_t intr = mmioRd32(dsi, kDsiIntrCtl);
        absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
        if (intr & kDsiIrqDmaDone) {
            mmioWr32(dsi, kDsiIntrCtl, (intr & ~kDsiIrqStatus) | kDsiIrqDmaDone);
            ok = true;
            break;
        }
        if (ns > 100ULL * NSEC_PER_MSEC) {
            sm8845_usbcon_printf("[dpu] dsi %s: DMA timeout (intr=0x%08x stat=0x%08x fifo=0x%08x)\r\n",
                                 label, intr, mmioRd32(dsi, kDsiStatus0), mmioRd32(dsi, kDsiFifo));
            break;
        }
        IODelay(20);
    }

    mmioWr32(dsi, kDsiCmdDmaCtl, savedDmaCtl);
    mmioWr32(dsi, kDsiTrigCtl, savedTrigCtl);
    if (ok && !quiet) {
        sm8845_usbcon_printf("[dpu] dsi %s: DMA OK in %llu us (stat=0x%08x ack=0x%08x)\r\n",
                             label, static_cast<unsigned long long>(ns / 1000ULL),
                             mmioRd32(dsi, kDsiStatus0), mmioRd32(dsi, kDsiAckErr));
    }
    return ok;
}

// Slow down or restore the autorefresh. The flip path calls this with false and under gCb3Lock: keep it short.
void arefSet(bool slow) {
    if (!gArefLock || !gDir.mdss) return;
    const IOInterruptState irq = IOSimpleLockLockDisableInterrupt(gArefLock);
    if (!slow || (gDir.live && !gArefHold)) {
        const bool entry = slow && gAref.slow == 0u;
        const uint32_t v = opd2515_dispidle::autorefStep(gAref, slow, entry ? mmioRd32(gDir.mdss, opd2515_disp::kIntf1TearAutoref) : 0u,
                                                         __atomic_load_n(&gFpsCur, __ATOMIC_ACQUIRE), __atomic_load_n(&gIdleRefreshHz, __ATOMIC_ACQUIRE));
        if (v != 0u) mmioWr32(gDir.mdss, opd2515_disp::kIntf1TearAutoref, v);
        if (v != 0u && entry) gArefSlowCnt = gArefSlowCnt + 1u;
    }
    IOSimpleLockUnlockEnableInterrupt(gArefLock, irq);
}

// The end of direct scanout, possibly on the way into a restart: the lock's owner may be a processor that no longer runs, so 1 ms at most.
void arefEnd() {
    if (!gArefLock || !gDir.mdss) return;
    const boolean_t irq = ml_set_interrupts_enabled(FALSE);
    bool locked = IOSimpleLockTryLock(gArefLock);
    for (uint32_t i = 0u; i < 1000u && !locked; ++i) {
        IODelay(1);
        locked = IOSimpleLockTryLock(gArefLock);
    }
    const uint32_t v = opd2515_dispidle::autorefStep(gAref, false, 0u, 0u, 0u);
    if (v != 0u) mmioWr32(gDir.mdss, opd2515_disp::kIntf1TearAutoref, v);
    if (locked) IOSimpleLockUnlock(gArefLock);
    (void)ml_set_interrupts_enabled(irq);
}

// ULPS entry reads, saves and clears the register: give it the normal value and stay away until ULPS is over.
void arefHold(bool hold) {
    if (hold) arefSet(false);
    if (!gArefLock) return;
    const IOInterruptState irq = IOSimpleLockLockDisableInterrupt(gArefLock);
    gArefHold = hold ? 1u : 0u;
    IOSimpleLockUnlockEnableInterrupt(gArefLock, irq);
}

// Verified against msm_drm.ko dsi_phy_hw_v7_2_ulps_request / ulps_exit / wait_for_lane_idle / is_lanes_in_ulps:
// Caller holds gDsiLock. Drives DSI_PHY0@0x09ac1000 directly without wedging DSI0 CMD FIFO.
bool dsi0ExitUlpsLocked(volatile uint8_t *dsi, uint32_t lanes);

bool dsi0EnterUlpsLocked(volatile uint8_t *dsi, uint32_t lanes) {
    if (__atomic_load_n(&gUlpsActive, __ATOMIC_ACQUIRE)) return false;
    volatile uint8_t *phy = nullptr;
    IOMemoryMap *phyMap = mapMmio(opd2515_disp::kDsiPhy0Phys, opd2515_disp::kDsiPhy0Size, &phy);
    if (!phyMap) {
        sm8845_usbcon_printf("[dpu] ulps ENTER: DSI_PHY0 map failed\r\n");
        return false;
    }
    volatile uint8_t *mdss = gDir.mdss;
    IOMemoryMap *tmpMdss = nullptr;
    if (!mdss) tmpMdss = mapMmio(kMdssPhys, kMdssSize, &mdss);
    (void)opd2515_disp::vblankSuspendAndDrain(&gVblank);
    arefHold(true);
    if (mdss) {
        uint32_t aref = mmioRd32(mdss, opd2515_disp::kIntf1TearAutoref);
        if (aref) __atomic_store_n(&gSavedAutoref, aref, __ATOMIC_RELEASE);
        mmioWr32(mdss, opd2515_disp::kIntf1TearAutoref, 0u);
    }
    // 1. Wait for CMD_MODE_MDP_BUSY (DSI_STATUS bit 2) == 0 and PHY lanes idle (+0x14c)
    bool idle = false;
    uint32_t idleSt = 0;
    for (uint32_t ms = 0; ms < 25u; ++ms) {
        uint32_t st0 = mmioRd32(dsi, kDsiStatus0);
        idleSt = mmioRd32(phy, opd2515_disp::kDsiPhyIdleStatOff);
        if ((st0 & (1u << 2)) == 0u && opd2515_disp::dsiPhyLanesIdle(idleSt, lanes)) {
            idle = true;
            break;
        }
        IOSleep(1);
    }
    if (!idle) {
        if (mdss) mmioWr32(mdss, opd2515_disp::kIntf1TearAutoref, __atomic_load_n(&gSavedAutoref, __ATOMIC_ACQUIRE));
        arefHold(false);
        if (!gPanelAsleep) opd2515_disp::vblankResume(&gVblank);
        if (tmpMdss) tmpMdss->release();
        phyMap->release();
        sm8845_usbcon_printf("[dpu] ulps ENTER skipped (not idle: DSI_STAT=0x%08x PHY_14C=0x%08x)\r\n",
                             mmioRd32(dsi, kDsiStatus0), idleSt);
        return false;
    }
    // 2. dsi_phy_hw_v7_2_ulps_request: REQ(+0xa4)=lanes, 150us, CLK_LN(+0x414)=0
    uint32_t savedClk = mmioRd32(phy, opd2515_disp::kDsiPhyClkLnCfgOff);
    __atomic_store_n(&gSavedPhyClkLn, savedClk, __ATOMIC_RELEASE);
    mmioWr32(phy, opd2515_disp::kDsiPhyUlpsReqOff, lanes & opd2515_disp::kDsiLanesAll5);
    IODelay(150);
    mmioWr32(phy, opd2515_disp::kDsiPhyClkLnCfgOff, 0u);
    IODelay(50);

    uint32_t ulpsSt = mmioRd32(phy, opd2515_disp::kDsiPhyUlpsStatOff);
    uint32_t inUlps = opd2515_disp::dsiPhyLanesInUlps(ulpsSt);
    gPanelResult.enterMask = inUlps;
    const bool ok = opd_idle::fiveLanes(inUlps);
    __atomic_store_n(&gUlpsActive, inUlps, __ATOMIC_RELEASE);
    if (tmpMdss) tmpMdss->release();
    phyMap->release();

    if (ok) {
        __atomic_fetch_add(&gUlpsEnterCnt, 1u, __ATOMIC_RELAXED);
        sm8845_usbcon_printf("[dpu] ulps ENTER lanes=0x%02x -> OK (PHY_148=0x%08x inUlps=0x%02x clk414=0x%x)\r\n",
                             lanes, ulpsSt, inUlps, savedClk);
        return true;
    }
    sm8845_usbcon_printf("[dpu] ulps ENTER lanes=0x%02x -> FAIL (PHY_148=0x%08x inUlps=0x%02x) -> clean exit\r\n",
                         lanes, ulpsSt, inUlps);
    (void)dsi0ExitUlpsLocked(dsi, lanes);
    return false;
}

bool dsi0ExitUlpsLocked(volatile uint8_t *dsi, uint32_t lanes) {
    (void)dsi;
    volatile uint8_t *phy = nullptr;
    IOMemoryMap *phyMap = mapMmio(opd2515_disp::kDsiPhy0Phys, opd2515_disp::kDsiPhy0Size, &phy);
    const uint32_t previous = __atomic_load_n(&gUlpsActive, __ATOMIC_ACQUIRE);
    uint32_t ulpsSt = 0, inUlps = previous;
    bool ok = false;
    if (phyMap) {
        // dsi_phy_hw_v7_2_ulps_exit: restore CLK_LN(+0x414), EXIT(+0xa8)=lanes, 1.1ms, REQ=0, EXIT=0, CLR=lanes, CLR=0, 150us
        mmioWr32(phy, opd2515_disp::kDsiPhyClkLnCfgOff, __atomic_load_n(&gSavedPhyClkLn, __ATOMIC_ACQUIRE));
        mmioWr32(phy, opd2515_disp::kDsiPhyUlpsExitOff, lanes & opd2515_disp::kDsiLanesAll5);
        IODelay(1100);
        mmioWr32(phy, opd2515_disp::kDsiPhyUlpsReqOff, 0u);
        mmioWr32(phy, opd2515_disp::kDsiPhyUlpsExitOff, 0u);
        mmioWr32(phy, opd2515_disp::kDsiPhyUlpsClrOff, lanes & opd2515_disp::kDsiLanesAll5);
        mmioWr32(phy, opd2515_disp::kDsiPhyUlpsClrOff, 0u);
        IODelay(150);
        ulpsSt = mmioRd32(phy, opd2515_disp::kDsiPhyUlpsStatOff);
        inUlps = opd2515_disp::dsiPhyLanesInUlps(ulpsSt);
        ok = ((inUlps & lanes) == 0u);
        phyMap->release();
    }
    __atomic_store_n(&gUlpsActive, inUlps, __ATOMIC_RELEASE);
    if (ok && opd_idle::fiveLanes(previous))
        __atomic_fetch_add(&gUlpsExitCnt, 1u, __ATOMIC_RELAXED);

    volatile uint8_t *mdss = gDir.mdss;
    IOMemoryMap *tmpMdss = nullptr;
    if (!mdss) tmpMdss = mapMmio(kMdssPhys, kMdssSize, &mdss);
    if (mdss) {
        uint32_t aref = __atomic_load_n(&gSavedAutoref, __ATOMIC_ACQUIRE);
        if (!aref) aref = 0x80000001u;
        mmioWr32(mdss, opd2515_disp::kIntf1TearAutoref, aref);
    }
    arefHold(false);
    if (tmpMdss) tmpMdss->release();
    opd2515_disp::vblankResume(&gVblank);
    sm8845_usbcon_printf("[dpu] ulps EXIT  lanes=0x%02x -> %s (PHY_148=0x%08x inUlps=0x%02x)\r\n",
                         lanes, ok ? "OK" : "FAIL", ulpsSt, inUlps);
    return ok;
}

// policy = the switch for a still picture: says nothing on success and leaves the selected rate as it is.
bool runDsiFpsSwitch(uint32_t hz, bool measureIntf, bool policy = false) {
    if (!opd2515_disp::findModeByHz(hz)) {
        sm8845_usbcon_printf("[dpu] fps: unsupported %u Hz (valid: 60 90 120 144)\r\n", hz);
        return false;
    }
    if (gDsiLock) IOLockLock(gDsiLock);
    if (gPanelAsleep) {
        if (gDsiLock) IOLockUnlock(gDsiLock);
        return false;
    }
    bool ok = false;
    volatile uint8_t *dsi = nullptr, *pkt = nullptr;
    IOMemoryMap *dsiMap = mapMmio(kDsi0Phys, kDsi0Size, &dsi);
    IOMemoryMap *pktMap = mapMmio(kDsiPktPhys, 0x1000u, &pkt);
    if (dsiMap && pktMap && opd2515_disp::buildFpsSwitchBatch(hz, &gFpsBatch)) {
        ok = true;
        for (uint32_t i = 0; i < gFpsBatch.count; ++i) {
            const auto &c = gFpsBatch.cmds[i];
            if (!dsi0SendDma(dsi, pkt, c.words, c.nWords, c.byteLen, "FPS_DCS", true)) {
                ok = false;
                break;
            }
        }
    }
    if (pktMap) pktMap->release();
    if (dsiMap) dsiMap->release();
    if (ok && !policy) __atomic_store_n(&gFpsUser, hz, __ATOMIC_RELEASE);
    __atomic_store_n(&gFpsCur, opd2515_dispidle::panelHzAfterSwitch(__atomic_load_n(&gFpsCur, __ATOMIC_ACQUIRE), hz, ok, policy), __ATOMIC_RELEASE);
    if (gDsiLock) IOLockUnlock(gDsiLock);

    if (ok && measureIntf) {
        const MdssUse use;
        if (!use.ok) return ok;
        volatile uint8_t *mdss = gDir.mdss;
        IOMemoryMap *tmpMdss = nullptr;
        if (!mdss) tmpMdss = mapMmio(kMdssPhys, kMdssSize, &mdss);
        uint32_t df = 0, tcfg = 0;
        if (mdss) {
            IOSleep(30); // let new TE cadence settle
            uint32_t f0 = mmioRd32(mdss, kIntf1Frame);
            IOSleep(200);
            uint32_t f1 = mmioRd32(mdss, kIntf1Frame);
            df = f1 - f0;
            tcfg = mmioRd32(mdss, opd2515_disp::kIntf1TearSyncCfg);
        }
        if (tmpMdss) tmpMdss->release();
        sm8845_usbcon_printf("[dpu] fps=%u Hz OK (9 DCS pkts, INTF1 FR +%u/200ms ~= %u Hz, TEAR_CFG=0x%08x)\r\n",
                             hz, df, df * 5u, tcfg);
    } else if (!policy || !ok) {
        sm8845_usbcon_printf("[dpu] fps=%u Hz %s\r\n", hz, ok ? "OK" : "FAIL");
    }
    return ok;
}

void runDsiUlpsTest() {
    if (gDsiLock) IOLockLock(gDsiLock);
    if (opd2515_dispgate::isClosed(gMdss)) {
        if (gDsiLock) IOLockUnlock(gDsiLock);
        return;
    }
    volatile uint8_t *dsi = nullptr;
    IOMemoryMap *dsiMap = mapMmio(kDsi0Phys, kDsi0Size, &dsi);
    if (dsiMap) {
        bool entered = dsi0EnterUlpsLocked(dsi, opd2515_disp::kDsiLanesAll5);
        if (entered) {
            IOSleep(50);
            (void)dsi0ExitUlpsLocked(dsi, opd2515_disp::kDsiLanesAll5);
        }
        dsiMap->release();
    } else {
        sm8845_usbcon_printf("[dpu] ulps test: DSI0 map failed\r\n");
    }
    if (gDsiLock) IOLockUnlock(gDsiLock);
}

void runDsiDcsRead() {
    volatile uint8_t *dsi = nullptr, *pkt = nullptr;
    IOMemoryMap *dsiMap = mapMmio(kDsi0Phys, kDsi0Size, &dsi);
    IOMemoryMap *pktMap = mapMmio(kDsiPktPhys, 0x1000u, &pkt);
    if (!dsiMap || !pktMap) {
        sm8845_usbcon_printf("[dpu] dcs_read: map failed\r\n");
        if (dsiMap) dsiMap->release();
        if (pktMap) pktMap->release();
        return;
    }
    // 1. SET_MAXIMUM_RETURN_PACKET_SIZE = 1 (dt=0x37, p0=1, p1=0, flags=0x80)
    uint32_t mrps[1] = { 0x80370001u };
    // Clear readback counter
    mmioWr32(dsi, kDsiRdbkCtl, 1u);
    mmioWr32(dsi, kDsiRdbkCtl, 0u);
    if (dsi0SendDma(dsi, pkt, mrps, 1u, 4u, "MRPS(1)")) {
        // 2. DCS_READ reg 0x0a (get_power_mode, expect 0x9c): dt=0x06, p0=0x0a, p1=0, flags=0xa0 (last|BTA)
        uint32_t rd0a[1] = { 0xa006000au };
        if (dsi0SendDma(dsi, pkt, rd0a, 1u, 4u, "DCS_RD(0x0a)")) {
            IODelay(200);
            uint32_t r0 = mmioRd32(dsi, kDsiRdbk0);
            uint32_t r1 = mmioRd32(dsi, kDsiRdbk0 + 4u);
            sm8845_usbcon_printf("[dpu] dcs_read 0x0a: RDBK0=0x%08x RDBK1=0x%08x (expect dt=0x21 val=0x9c)\r\n", r0, r1);
        }
    }
    pktMap->release();
    dsiMap->release();
}

void runDsiBacklight(uint32_t level, bool allowHbm = false) {
    const uint32_t cap = allowHbm ? opd2515_disp::kDsiBlHbmMax : opd2515_disp::kDsiBlNormalMax;
    // The power button uses zero to blank the OLED on the original driver.
    if ((level && opd2515_buttons_is_screen_off()) ||
        level != __atomic_load_n(&gBlTarget, __ATOMIC_ACQUIRE)) return;
    if (level > cap) level = cap;
    if (gDsiLock) IOLockLock(gDsiLock);
    if (gPanelAsleep) {
        if (gDsiLock) IOLockUnlock(gDsiLock);
        return;
    }
    volatile uint8_t *dsi = nullptr, *pkt = nullptr;
    IOMemoryMap *dsiMap = mapMmio(kDsi0Phys, kDsi0Size, &dsi);
    IOMemoryMap *pktMap = mapMmio(kDsiPktPhys, 0x1000u, &pkt);
    if (!dsiMap || !pktMap) {
        sm8845_usbcon_printf("[dpu] bl: map failed\r\n");
        if (dsiMap) dsiMap->release();
        if (pktMap) pktMap->release();
        if (gDsiLock) IOLockUnlock(gDsiLock);
        return;
    }
    // BOE XN254 inverted DBV DCS Long Write (0x39), 3 bytes: [0x51, hi, lo]
    // 6G DMA long packet format: word0 = [wc_lo=3, wc_hi=0, dt=0x39, flags=0xc0(last|long)]
    //                            word1 = [0x51, hi, lo, 0x00]
    uint32_t hi = (level >> 8) & 0xffu;
    uint32_t lo = level & 0xffu;
    uint32_t pktWords[2] = {
        0xc0390003u,
        0x51u | (hi << 8) | (lo << 16),
    };
    sm8845_usbcon_printf("\r\n[dpu] %s: sending BOE XN254 DCS 0x51 level=%u (0x%02x %02x)\r\n",
                         allowHbm ? "hbm" : "bl", level, hi, lo);
    const bool sent = dsi0SendDma(dsi, pkt, pktWords, 2u, 8u, allowHbm ? "DCS_HBM(0x51)" : "DCS_BL(0x51)");
    pktMap->release();
    dsiMap->release();
    if (gDsiLock) IOLockUnlock(gDsiLock);
    if (sent && level && !allowHbm) {
        __atomic_store_n(&gBlAppliedDbv, level, __ATOMIC_RELEASE);
    }
    if (sent && level && !allowHbm && level == __atomic_load_n(&gBlTarget, __ATOMIC_ACQUIRE))
        opd2515_backlight_publish(__atomic_load_n(&gBlCurPct, __ATOMIC_ACQUIRE));
}

// Smooth 60 Hz (~16 ms) perceptually-uniform DBV ramp for tcs3720 auto-brightness.
// Runs in its own lightweight worker so manual slider, FPS switches, and ULPS are never blocked.
static void alsBlRampWorker(void *, wait_result_t) {
    volatile uint8_t *dsi = nullptr, *pkt = nullptr;
    IOMemoryMap *dsiMap = mapMmio(kDsi0Phys, kDsi0Size, &dsi);
    IOMemoryMap *pktMap = mapMmio(kDsiPktPhys, 0x1000u, &pkt);
    if (!dsiMap || !pktMap) {
        if (dsiMap) dsiMap->release();
        if (pktMap) pktMap->release();
        __atomic_store_n(&gAlsRampBusy, 0u, __ATOMIC_RELEASE);
        thread_terminate(current_thread());
        return;
    }

    for (;;) {
        const uint32_t myGen = __atomic_load_n(&gAlsRampGen, __ATOMIC_ACQUIRE);
        int32_t lastPubPct = __atomic_load_n(&gBlCurPct, __ATOMIC_ACQUIRE);
        uint32_t stepCount = 0u;

        for (;;) {
            if (opd2515_buttons_is_screen_off() ||
                myGen != __atomic_load_n(&gAlsRampGen, __ATOMIC_ACQUIRE) ||
                mach_absolute_time() < __atomic_load_n(&gManualUntil, __ATOMIC_ACQUIRE)) {
                break;
            }
            const uint32_t cur = __atomic_load_n(&gBlAppliedDbv, __ATOMIC_ACQUIRE);
            const uint32_t tgt = __atomic_load_n(&gBlAlsTargetDbv, __ATOMIC_ACQUIRE);
            if (cur == tgt) break;

            const uint32_t next = opd2515_aux::smoothBacklightStep(cur, tgt);
            const uint32_t hi = (next >> 8) & 0xffu;
            const uint32_t lo = next & 0xffu;
            const uint32_t pktWords[2] = {
                0xc0390003u,
                0x51u | (hi << 8) | (lo << 16),
            };

            bool sent = false;
            int32_t nextPct = lastPubPct;
            // Strict lock order: gDsiLock -> MdssUse (matches opd2515_dpu_power_save).
            if (gDsiLock) IOLockLock(gDsiLock);
            {
                const MdssUse use;
                if (use.ok && !gPanelAsleep &&
                    !opd2515_buttons_is_screen_off() &&
                    myGen == __atomic_load_n(&gAlsRampGen, __ATOMIC_ACQUIRE)) {
                    sent = dsi0SendDma(dsi, pkt, pktWords, 2u, 8u, "DCS_BL(0x51)", true);
                    if (sent && myGen == __atomic_load_n(&gAlsRampGen, __ATOMIC_ACQUIRE)) {
                        __atomic_store_n(&gBlAppliedDbv, next, __ATOMIC_RELEASE);
                        __atomic_store_n(&gBlTarget, next, __ATOMIC_RELEASE);
                        const uint32_t pctU = opd2515_bl::clampPct(static_cast<int>(
                            (next * 100u + opd2515_bl::kMaxDbv / 2u) / opd2515_bl::kMaxDbv));
                        nextPct = static_cast<int32_t>(pctU);
                        __atomic_store_n(&gBlCurPct, nextPct, __ATOMIC_RELEASE);
                    }
                }
            }
            if (gDsiLock) IOLockUnlock(gDsiLock);
            if (!sent) break;

            // Throttle IORegistry publishes during ramp (~6 Hz max) and always publish final value.
            ++stepCount;
            if (myGen == __atomic_load_n(&gAlsRampGen, __ATOMIC_ACQUIRE) &&
                ((nextPct != lastPubPct && (stepCount % 10u) == 0u) || next == tgt)) {
                opd2515_backlight_publish(nextPct);
                lastPubPct = nextPct;
            }
            if (next == tgt) break;
            IOSleep(16);
        }

        __atomic_store_n(&gAlsRampBusy, 0u, __ATOMIC_SEQ_CST);
        if (opd2515_buttons_is_screen_off() ||
            myGen != __atomic_load_n(&gAlsRampGen, __ATOMIC_ACQUIRE) ||
            mach_absolute_time() < __atomic_load_n(&gManualUntil, __ATOMIC_ACQUIRE)) {
            break;
        }
        if (__atomic_load_n(&gBlAppliedDbv, __ATOMIC_ACQUIRE) ==
            __atomic_load_n(&gBlAlsTargetDbv, __ATOMIC_SEQ_CST)) {
            break;
        }
        if (__atomic_exchange_n(&gAlsRampBusy, 1u, __ATOMIC_SEQ_CST) != 0u) break;
    }

    pktMap->release();
    dsiMap->release();
    thread_terminate(current_thread());
}

void recordDcs(bool sent, uint32_t bit, const char *stage) {
    if (sent) gPanelResult.dcsMask |= bit;
    else gPanelResult.lastFailure = stage;
}

bool runDsiPanelSleep(bool sleepIn, uint64_t epoch, bool onlyAod = false) {
    if (gDsiLock) IOLockLock(gDsiLock);
    if (onlyAod && gAodShown == 0u) {   // the screen was lit meanwhile
        if (gDsiLock) IOLockUnlock(gDsiLock);
        return true;
    }
    // The platform sleep may have taken the display's power between the caller's decision and this lock.
    if (opd2515_dispgate::isClosed(gMdss)) {
        uint32_t bank = 0u;
        const bool back = !sleepIn && powerBackLocked(&bank) >= 0;
        if (!back) {
            if (!sleepIn) gPanelResult.lastFailure = "noPower";
            if (gDsiLock) IOLockUnlock(gDsiLock);
            return sleepIn;   // it rests already
        }
    }
    // Preserve a failed entry across its recovery wake. Retire old diagnostics
    // only after a full five-lane sleep and a clean wake without retries.
    bool cleanCycle = !sleepIn && gPanelResult.valid && gPanelResult.sleepIn &&
        opd_idle::panelSleepComplete(gPanelResult.dcsMask, gPanelResult.enterMask,
                                     __atomic_load_n(&gUlpsActive, __ATOMIC_ACQUIRE));
    gPanelResult.epoch = epoch;
    gPanelResult.dcsMask = 0;
    gPanelResult.sleepIn = sleepIn;
    gPanelResult.valid = true;
    if (sleepIn) gPanelResult.enterMask = 0;
    volatile uint8_t *dsi = nullptr, *pkt = nullptr;
    IOMemoryMap *dsiMap = mapMmio(kDsi0Phys, kDsi0Size, &dsi);
    IOMemoryMap *pktMap = mapMmio(kDsiPktPhys, 0x1000u, &pkt);
    if (!dsiMap || !pktMap) {
        gPanelResult.lastFailure = "map";
        sm8845_usbcon_printf("[dpu] panel_sleep: map failed\r\n");
        if (dsiMap) dsiMap->release();
        if (pktMap) pktMap->release();
        if (gDsiLock) IOLockUnlock(gDsiLock);
        return false;
    }
    if (sleepIn) {
        gPanelAsleep = true;
        __atomic_fetch_add(&gAlsRampGen, 1u, __ATOMIC_ACQ_REL);
        (void)opd2515_disp::vblankSuspendAndDrain(&gVblank);
        const bool deaf = gAodShown != 0u && !aodLinkUpLocked(dsi, pkt) && gUlpsActive != 0u;   // all of the following is sent all the same
        gAodEnding = gAodShown != 0u;
        uint32_t bl0[2]  = { 0xc0390003u, 0x00000051u };
        uint32_t dOff[1] = { 0x80050028u }; // DCS Display Off (0x28)
        uint32_t sIn[1]  = { 0x80050010u }; // DCS Sleep In (0x10)
        recordDcs(dsi0SendDma(dsi, pkt, bl0,  2u, 8u, "DCS_BL(0)"), 1u, "bl0");
        IOSleep(16);
        recordDcs(dsi0SendDma(dsi, pkt, dOff, 1u, 4u, "DCS_DISPOFF(0x28)"), 2u, "displayOff");
        IOSleep(20);
        recordDcs(dsi0SendDma(dsi, pkt, sIn,  1u, 4u, "DCS_SLPIN(0x10)"), 4u, "sleepIn");
        if (gAodShown != 0u && opd2515_aod::isDark(!deaf, gPanelResult.dcsMask)) aodGoneLocked();   // else it is still lit, and Opd2515Aod.cpp tries again
        IOSleep(120);
        if (!__atomic_load_n(&gUlpsEnable, __ATOMIC_ACQUIRE))
            gPanelResult.lastFailure = "ulpsDisabled";
        else if (!dsi0EnterUlpsLocked(dsi, opd2515_disp::kDsiLanesAll5))
            gPanelResult.lastFailure = "ulpsEnter";
        sm8845_usbcon_printf("\r\n[dpu] panel SLEEP IN dma=0x%x (bl=0, 0x28, 0x10, ulps=%u)\r\n",
                             gPanelResult.dcsMask, __atomic_load_n(&gUlpsActive, __ATOMIC_ACQUIRE));
    } else {
        const bool ending = gAodEnding;
        const bool awake = gAodShown != 0u && aodBackLocked(dsi, pkt) && !ending;   // the clock was shown: the panel never slept, it needs neither 0x11 nor 0x29
        if (__atomic_load_n(&gUlpsActive, __ATOMIC_ACQUIRE)) {
            if (!dsi0ExitUlpsLocked(dsi, opd2515_disp::kDsiLanesAll5)) {
                cleanCycle = false;
                IOSleep(5);
                if (!dsi0ExitUlpsLocked(dsi, opd2515_disp::kDsiLanesAll5))
                    gPanelResult.lastFailure = "ulpsExit";
            }
        }
        uint32_t sOut[1] = { 0x80050011u }; // DCS Sleep Out (0x11)
        uint32_t dOn[1]  = { 0x80050029u }; // DCS Display On (0x29)
        if (awake) {
            gPanelResult.dcsMask = 3u;
        } else {
            recordDcs(dsi0SendDma(dsi, pkt, sOut, 1u, 4u, "DCS_SLPOUT(0x11)"), 1u, "sleepOut");
            IOSleep(120);
            if (!aodLeaveLateLocked(dsi, pkt)) gPanelResult.lastFailure = "aodLeave";
            recordDcs(dsi0SendDma(dsi, pkt, dOn,  1u, 4u, "DCS_DISPON(0x29)"), 2u, "displayOn");
            IOSleep(20);
        }
        int32_t pct = __atomic_load_n(&gBlCurPct, __ATOMIC_RELAXED);
        if (pct < 5) pct = 55;
        uint32_t lvl = __atomic_load_n(&gBlAppliedDbv, __ATOMIC_ACQUIRE);
        if (lvl < opd2515_bl::dbv(opd2515_bl::kMinPct) || lvl > opd2515_bl::kMaxDbv) {
            lvl = static_cast<uint32_t>((pct * 0x0dbb) / 100);
        }
        if (lvl < 1u) lvl = 1u;
        uint32_t bl[2] = { 0xc0390003u, 0x51u | (((lvl >> 8) & 0xffu) << 8) | ((lvl & 0xffu) << 16) };
        __atomic_store_n(&gBlAppliedDbv, lvl, __ATOMIC_RELEASE);
        __atomic_store_n(&gBlTarget, lvl, __ATOMIC_RELEASE);
        bool restored = dsi0SendDma(dsi, pkt, bl, 2u, 8u, "DCS_BL(restore)");
        if (!restored) {
            cleanCycle = false;
            gPanelResult.lastFailure = "restore";
            IOSleep(16);
            restored = dsi0SendDma(dsi, pkt, bl, 2u, 8u, "DCS_BL(retry)");
        }
        recordDcs(restored, 4u, "restoreRetry");
        gPanelAsleep = false;
        opd2515_disp::vblankResume(&gVblank);
        sm8845_usbcon_printf("\r\n[dpu] panel WAKE OUT dma=0x%x (0x11, 0x29, bl=%d%%, ulps=%u)\r\n",
                             gPanelResult.dcsMask, pct, __atomic_load_n(&gUlpsActive, __ATOMIC_ACQUIRE));
    }
    const uint32_t active = __atomic_load_n(&gUlpsActive, __ATOMIC_ACQUIRE);
    const bool complete = sleepIn
        ? opd_idle::panelSleepComplete(gPanelResult.dcsMask, gPanelResult.enterMask, active)
        : gPanelResult.dcsMask == 7u && active == 0;
    if (complete && cleanCycle) gPanelResult.lastFailure = "none";
    pktMap->release();
    dsiMap->release();
    if (gDsiLock) IOLockUnlock(gDsiLock);
    return complete;
}

__attribute__((noinline))
void runProbeMask(uint32_t mask) {
    if (mask & kMaskAll) {
        const MdssUse use;
        if (!use.ok) {
            mask &= ~kMaskAll;
            sm8845_usbcon_printf("\r\n[dpu] the display has no power\r\n");
        }
        sm8845_usbcon_printf("\r\n[dpu] === Read-Only DPU/DSI/SMMU Survey (mask=0x%x, ZERO writes) ===\r\n", mask);
        if (mask & (kMaskPipes | kMaskIntf)) {
            volatile uint8_t *mdss = nullptr;
            IOMemoryMap *map = mapMmio(kMdssPhys, kMdssSize, &mdss);
            if (!map) {
                sm8845_usbcon_printf("[dpu] MDSS map failed\r\n");
            } else {
                uint32_t hwVer = mmioRd32(mdss, 0x00000u);
                if (hwVer == 0 || hwVer == 0xffffffffu) {
                    sm8845_usbcon_printf("[dpu] MDSS HW_REV=0x%08x (unclocked? aborting read)\r\n", hwVer);
                } else {
                    if (mask & kMaskPipes) dumpMdssAndPipes(mdss);
                    if (mask & kMaskIntf)  dumpIntf(mdss);
                }
                map->release();
            }
        }
        if (mask & kMaskDsi)  dumpDsi0();
        if (mask & kMaskSmmu) dumpDisplaySmmu();
        sm8845_usbcon_printf("[dpu] === Survey DONE ===\r\n");
    }
    if (mask & kMaskDcsRead) {
        if (gDsiLock) IOLockLock(gDsiLock);
        if (!gPanelAsleep) runDsiDcsRead();
        if (gDsiLock) IOLockUnlock(gDsiLock);
    }
    if (mask & kMaskBlSet) {
        runDsiBacklight(__atomic_load_n(&gBlTarget, __ATOMIC_ACQUIRE), false);
    }
    if (mask & kMaskHbmSet) {
        runDsiBacklight(__atomic_load_n(&gBlTarget, __ATOMIC_ACQUIRE), true);
    }
    if (mask & kMaskFpsSet) {
        (void)runDsiFpsSwitch(__atomic_load_n(&gFpsTarget, __ATOMIC_ACQUIRE), true);
    }
    if (mask & kMaskFpsIdle) {
        const uint32_t user = opd2515_dpu_get_fps();
        uint32_t hz = user;
        if (gProMotionLock) {
            IOLockLock(gProMotionLock);
            hz = opd2515_dispidle::workerTargetHz(gPmCtrl, user);
            IOLockUnlock(gProMotionLock);
        }
        if (hz != 0u && hz != __atomic_load_n(&gFpsCur, __ATOMIC_ACQUIRE)) (void)runDsiFpsSwitch(hz, false, true);
    }
    if (mask & kMaskUlpsTest) {
        runDsiUlpsTest();
    }
}

// Coalesce a native slider drag without dropping its final update when the
// worker is already sending a DSI packet or changing refresh rate.
void dpuProbeWorker(void *, wait_result_t) {
    for (;;) {
        const uint32_t mask = __atomic_exchange_n(&gProbeMask, 0u, __ATOMIC_ACQ_REL);
        if (mask) runProbeMask(mask);
        __atomic_store_n(&gProbeBusy, 0u, __ATOMIC_RELEASE);
        if (!__atomic_load_n(&gProbeMask, __ATOMIC_ACQUIRE) ||
            __atomic_exchange_n(&gProbeBusy, 1u, __ATOMIC_ACQ_REL)) break;
    }
    thread_terminate(current_thread());
}

void launchWorker(uint32_t mask) {
    __atomic_fetch_or(&gProbeMask, mask, __ATOMIC_ACQ_REL);
    if (__atomic_exchange_n(&gProbeBusy, 1u, __ATOMIC_ACQ_REL)) return;
    thread_t th = nullptr;
    if (kernel_thread_start(dpuProbeWorker, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    } else {
        __atomic_store_n(&gProbeBusy, 0u, __ATOMIC_RELEASE);
    }
}

bool parseU32DecOrHex(const char *s, uint32_t &out) {
    while (*s == ' ') ++s;
    if (!*s) return false;
    uint32_t base = 10u;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16u; s += 2; }
    uint32_t v = 0;
    bool any = false;
    while (*s && *s != ' ' && *s != '%') {
        char c = *s++;
        uint32_t d;
        if (c >= '0' && c <= '9') d = static_cast<uint32_t>(c - '0');
        else if (base == 16u && c >= 'a' && c <= 'f') d = static_cast<uint32_t>(10 + c - 'a');
        else if (base == 16u && c >= 'A' && c <= 'F') d = static_cast<uint32_t>(10 + c - 'A');
        else return false;
        v = v * base + d;
        any = true;
    }
    if (!any) return false;
    if (*s == '%' && v <= 100u) {
        v = (v == 0u) ? 1u : (v * 0x0dbbu) / 100u;
    }
    out = v;
    return true;
}

int opd2515DpuUsbconCmd(const char *line) {
    if (strncmp(line, "dpu", 3) != 0 || (line[3] != '\0' && line[3] != ' ')) return 0;
    const char *arg = line + 3;
    while (*arg == ' ') ++arg;

    if (*arg == '\0' || strcmp(arg, "help") == 0) {
        // Split across <=310 B calls to stay below sm8845_usbcon_printf's 384 B stack buffer.
        sm8845_usbcon_printf(
            "\r\n[dpu] commands:\r\n"
            "  dpu probe         - read-only dump (MDSS/CTL/VIG + INTF/TEAR + DSI0 + Display SMMU)\r\n"
            "  dpu pipes|intf|dsi|smmu - individual read-only dumps\r\n"
            "  dpu direct        - show DPU 13.0 direct-scanout status\r\n"
            "  dpu aod           - the clock on the dark screen\r\n");
        sm8845_usbcon_printf(
            "  dpu direct off    - safely roll back DPU direct scanout to GOP 0xfc800000 + CB3 bypass\r\n"
            "  dpu dcs_read      - read BOE XN254 panel power mode (DCS 0x0a, expect 0x9c)\r\n"
            "  dpu bl <1..3515|N%%> - set BOE XN254 OLED brightness via DSI0 DCS 0x51\r\n");
        sm8845_usbcon_printf(
            "  dpu colour [2610..6940|off] - colour temperature of the panel in kelvin\r\n");
        sm8845_usbcon_printf(
            "  dpu hbm <3516..4094> - set BOE XN254 HBM brightness (0xdbe..0xffe)\r\n"
            "  dpu fps [60|90|120|144] - query or switch BOE XN254 hardware refresh rate\r\n"
            "  dpu ulps [on|off|test|status] - DSI0 sleep ULPS hot-switch & self-test\r\n"
            "  dpu vblank [on|off|status] - DPU 13.0 INTF_1 hardware VBlank IRQ status & hot-toggle\r\n");
        sm8845_usbcon_printf(
            "  dpu idle [off|rate <0|60|90>|refresh <0..60>|film <0|1|2>] - slow down while the picture is still; film 1: 60 Hz for a film of 30 too, 2: of 60 as well\r\n");
        return 1;
    }
    if (strcmp(arg, "probe") == 0)    { launchWorker(kMaskAll);     return 1; }
    if (strcmp(arg, "pipes") == 0)    { launchWorker(kMaskPipes);   return 1; }
    if (strcmp(arg, "intf") == 0)     { launchWorker(kMaskIntf);    return 1; }
    if (strcmp(arg, "dsi") == 0)      { launchWorker(kMaskDsi);     return 1; }
    if (strcmp(arg, "smmu") == 0)     { launchWorker(kMaskSmmu);    return 1; }
    if (strcmp(arg, "dcs_read") == 0) { launchWorker(kMaskDcsRead); return 1; }
    if (strcmp(arg, "direct") == 0) {
        uint32_t fsr = (gDir.smmu && gDir.cbOff) ? mmioRd32(gDir.smmu, gDir.cbOff + 0x58u) : 0u;
        const MdssUse use;
        uint32_t fl  = gDir.mdss && use.ok ? mmioRd32(gDir.mdss, kCtl0FlushOff) : 0u;
        sm8845_usbcon_printf(
            "\r\n[dpu] direct: live=%u state=0x%08x bank=CB%u flips=%u faults=%u lastIova=0x%08x stride=%u CTL_FLUSH=0x%08x CB_FSR=0x%08x\r\n",
            gDir.live ? 1u : 0u, native_ufs_dpu_state, gDir.bank,
            gDir.flipCount, gDir.faultCount, gDir.lastIova, gDir.lastStride, fl, fsr);
        return 1;
    }
    if (strcmp(arg, "idle") == 0 || strncmp(arg, "idle ", 5) == 0) {
        const char *p = arg + 4;
        while (*p == ' ') ++p;
        uint32_t v = 0;
        bool bad = false;
        bool doOff = false, doRate = false, doRefresh = false, doFilm = false;
        if (strcmp(p, "off") == 0) {
            doOff = true;
        } else if (strncmp(p, "rate ", 5) == 0) {
            bad = !parseU32DecOrHex(p + 5, v) || (v != 0u && v != 60u && v != 90u);
            doRate = !bad;
        } else if (strncmp(p, "refresh ", 8) == 0) {
            bad = !parseU32DecOrHex(p + 8, v) || v > 60u;
            doRefresh = !bad;
        } else if (strncmp(p, "film ", 5) == 0) {
            bad = !parseU32DecOrHex(p + 5, v) || v > opd2515_dispidle::kFilms60;
            doFilm = !bad;
        } else if (*p != '\0') {
            bad = true;
        }
        if (bad) {
            sm8845_usbcon_printf("\r\n[dpu] usage: dpu idle [off|rate <0|60|90>|refresh <0..60>|film <0|1|2>]\r\n");
            return 1;
        }
        bool needWorker = false;
        uint32_t sRate = 0u, sRefresh = 0u, sLow = 0u, sLowCnt = 0u, sHighCnt = 0u;
        if (gProMotionLock) IOLockLock(gProMotionLock);
        if (doOff) {
            const opd2515_dispidle::ApplyResult ar = opd2515_dispidle::applyPreset(gPmCtrl, opd2515_dispidle::kProMotionOff);
            __atomic_store_n(&gIdleRefreshHz, gPmCtrl.idleRefreshHz, __ATOMIC_RELEASE);
            publishIdlePaceMirrors(gPmCtrl.idlePaceFps, gPmCtrl.idlePaceAfterMs);
            if (ar.clearAutoref) arefSet(false);
            needWorker = ar.launchFpsWorker;
        } else if (doRate) {
            needWorker = opd2515_dispidle::setIdleRate(gPmCtrl, v);
            publishIdlePaceMirrors(gPmCtrl.idlePaceFps, gPmCtrl.idlePaceAfterMs);
        } else if (doRefresh) {
            opd2515_dispidle::setIdleRefresh(gPmCtrl, v);
            __atomic_store_n(&gIdleRefreshHz, v, __ATOMIC_RELEASE);
            if (v == 0u) arefSet(false);
            publishIdlePaceMirrors(gPmCtrl.idlePaceFps, gPmCtrl.idlePaceAfterMs);
        } else if (doFilm) {
            gPmCtrl.films = v;
        }
        const uint32_t films = gPmCtrl.films;
        const opd2515_dispidle::Film film = gPmCtrl.idleState.film;
        sRate = gPmCtrl.idleRateHz;
        sRefresh = gPmCtrl.idleRefreshHz;
        sLow = gPmCtrl.idleLow;
        sLowCnt = gPmCtrl.lowCnt;
        sHighCnt = gPmCtrl.highCnt;
        if (gProMotionLock) IOLockUnlock(gProMotionLock);
        if (needWorker) launchWorker(kMaskFpsIdle);
        uint32_t arefSlow = 0u, arefSlowCnt = 0u;
        if (gArefLock) {
            const IOInterruptState irq = IOSimpleLockLockDisableInterrupt(gArefLock);
            arefSlow = gAref.slow != 0u ? 1u : 0u;
            arefSlowCnt = gArefSlowCnt;
            IOSimpleLockUnlockEnableInterrupt(gArefLock, irq);
        }
        sm8845_usbcon_printf("\r\n[dpu] idle: rate=%u refresh=%u film=%u (%u/s, %u windows, shown %u decoded %u) | panel=%u Hz selected=%u low=%u slow=%u autoref=0x%08x cnt(slow=%u low=%u high=%u)\r\n",
                             sRate, sRefresh, films, film.rate, film.seen, film.shown, film.made, __atomic_load_n(&gFpsCur, __ATOMIC_ACQUIRE), opd2515_dpu_get_fps(),
                             sLow, arefSlow, vblankRdMdss(nullptr, opd2515_disp::kIntf1TearAutoref),
                             arefSlowCnt, sLowCnt, sHighCnt);
        return 1;
    }
    if (strcmp(arg, "direct off") == 0) {
        opd2515_dpu_direct_undo();
        sm8845_usbcon_printf("\r\n[dpu] direct scanout rolled back to 0xfc800000 + CB%u original SCTLR\r\n", gDir.bank);
        return 1;
    }
    if (strcmp(arg, "colour") == 0 || strncmp(arg, "colour ", 7) == 0) {
        if (arg[6] == ' ') {
            uint32_t k = 0u;
            const bool off = strcmp(arg + 7, "off") == 0;
            if (!off && (!parseU32DecOrHex(arg + 7, k) || k < opd2515_colour::kWarmestK || k > opd2515_colour::kNeutralK)) {
                sm8845_usbcon_printf("\r\n[dpu] usage: dpu colour <2610..6940>|off\r\n");
                return 1;
            }
            if (!colourWrite(k)) {
                sm8845_usbcon_printf("\r\n[dpu] colour: direct scanout is not running, or the display is off\r\n");
                return 1;
            }
        }
        const MdssUse use;
        const bool up = gDir.live && gDir.mdss && use.ok;
        for (uint32_t d = 0u; d < 2u && up; ++d) {
            const uint32_t pcc = kPcc0Off + d * kPccStep;
            sm8845_usbcon_printf("\r\n[dpu] colour: %u K, block %u: on=%u r=0x%04x g=0x%04x b=0x%04x\r\n", gColourKelvin, d, mmioRd32(gDir.mdss, pcc),
                                 mmioRd32(gDir.mdss, pcc + kPccRed), mmioRd32(gDir.mdss, pcc + kPccGreen), mmioRd32(gDir.mdss, pcc + kPccBlue));
        }
        return 1;
    }
    if (strncmp(arg, "bl ", 3) == 0) {
        uint32_t lvl = 0;
        if (!parseU32DecOrHex(arg + 3, lvl)) {
            sm8845_usbcon_printf("\r\n[dpu] usage: dpu bl <1..3515 | 0x001..0xdbb | 1%%..100%%>\r\n");
            return 1;
        }
        __atomic_fetch_add(&gAlsRampGen, 1u, __ATOMIC_ACQ_REL);
        __atomic_store_n(&gBlTarget, lvl, __ATOMIC_RELEASE);
        int32_t pct = static_cast<int32_t>((lvl * 100u + 1757u) / 0x0dbbu);
        if (pct > 100) pct = 100;
        __atomic_store_n(&gBlCurPct, pct, __ATOMIC_RELAXED);
        launchWorker(kMaskBlSet);
        return 1;
    }
    if (strncmp(arg, "hbm ", 4) == 0) {
        uint32_t lvl = 0;
        if (!parseU32DecOrHex(arg + 4, lvl) || lvl < 1u || lvl > opd2515_disp::kDsiBlHbmMax) {
            sm8845_usbcon_printf("\r\n[dpu] usage: dpu hbm <1..4094 | 0x001..0xffe>\r\n");
            return 1;
        }
        __atomic_store_n(&gBlTarget, lvl, __ATOMIC_RELEASE);
        launchWorker(kMaskHbmSet);
        return 1;
    }
    if (strcmp(arg, "fps") == 0) {
        sm8845_usbcon_printf("\r\n[dpu] fps=%u Hz (valid: 60 90 120 144)\r\n",
                             __atomic_load_n(&gFpsCur, __ATOMIC_ACQUIRE));
        return 1;
    }
    if (strncmp(arg, "fps ", 4) == 0) {
        uint32_t hz = 0;
        if (!parseU32DecOrHex(arg + 4, hz) || !opd2515_disp::findModeByHz(hz)) {
            sm8845_usbcon_printf("\r\n[dpu] usage: dpu fps <60|90|120|144>\r\n");
            return 1;
        }
        __atomic_store_n(&gFpsTarget, hz, __ATOMIC_RELEASE);
        launchWorker(kMaskFpsSet);
        return 1;
    }
    if (strcmp(arg, "ulps") == 0 || strcmp(arg, "ulps status") == 0) {
        sm8845_usbcon_printf("\r\n[dpu] ulps: enable=%u active_mask=0x%02x enters=%u exits=%u\r\n",
                             __atomic_load_n(&gUlpsEnable, __ATOMIC_ACQUIRE),
                             __atomic_load_n(&gUlpsActive, __ATOMIC_ACQUIRE),
                             __atomic_load_n(&gUlpsEnterCnt, __ATOMIC_RELAXED),
                             __atomic_load_n(&gUlpsExitCnt, __ATOMIC_RELAXED));
        return 1;
    }
    if (strcmp(arg, "ulps on") == 0) {
        __atomic_store_n(&gUlpsEnable, 1u, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("\r\n[dpu] ulps: sleep ULPS enabled\r\n");
        return 1;
    }
    if (strcmp(arg, "ulps off") == 0) {
        __atomic_store_n(&gUlpsEnable, 0u, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("\r\n[dpu] ulps: sleep ULPS disabled\r\n");
        return 1;
    }
    if (strcmp(arg, "ulps test") == 0) {
        launchWorker(kMaskUlpsTest);
        return 1;
    }
    if (strcmp(arg, "vblank") == 0 || strcmp(arg, "vblank status") == 0) {
        printVblankStatus();
        return 1;
    }
    if (strcmp(arg, "vblank on") == 0) {
        opd2515_disp::vblankSetSoftEnable(&gVblank, true);
        printVblankStatus();
        return 1;
    }
    if (strcmp(arg, "vblank off") == 0) {
        opd2515_disp::vblankSetSoftEnable(&gVblank, false);
        printVblankStatus();
        return 1;
    }
    if (strcmp(arg, "dpout") == 0) {
        dpoPrintStatus();
        return 1;
    }
    if (strcmp(arg, "aod") == 0) {
        opd2515_aod_status();
        return 1;
    }
    sm8845_usbcon_printf("\r\n[dpu] unknown subcommand; try 'dpu help'\r\n");
    return 1;
}

} // namespace

extern "C" {

bool opd2515_dpu_direct_start(void) {
    if (gDir.live) return true;
    if (gDir.tried) return false;
    gDir.tried = true;

    unsigned mode = 0;
    if (!PE_parse_boot_argn("dpu-scanout", &mode, sizeof(mode)) || mode < 2u) {
        return false;
    }

    gDir.mdssMap = mapMmio(kMdssPhys, kMdssSize, &gDir.mdss);
    gDir.smmuMap = mapMmio(kAppsSmmuPhys, kAppsSmmuSize, &gDir.smmu);
    if (!gDir.mdssMap || !gDir.smmuMap) {
        sm8845_usbcon_printf("[dpu] direct REFUSED: MMIO map failed\r\n");
        return false;
    }

    // 1. Verify DPU 13.0 VIG0 & VIG1 match UEFI continuous-splash handoff exactly
    uint32_t hwVer = mmioRd32(gDir.mdss, 0x00000u);
    if (hwVer != 0xd0010000u) {
        sm8845_usbcon_printf("[dpu] direct REFUSED: unexpected HW_REV=0x%08x\r\n", hwVer);
        return false;
    }
    const uint32_t wantSz = (kPanelHeight << 16) | (kPanelWidth / 2u);
    for (uint32_t p = 0; p < 2u; ++p) {
        uint32_t b = kVigRec0[p];
        uint32_t adr = mmioRd32(gDir.mdss, b + kRecAddr);
        uint32_t str = mmioRd32(gDir.mdss, b + kRecStride) & 0xffffu;
        uint32_t sz  = mmioRd32(gDir.mdss, b + kRecSize);
        uint32_t xy  = mmioRd32(gDir.mdss, b + kRecXy);
        if (adr != static_cast<uint32_t>(kSplashPhys) || str != kPanelStride ||
            sz != wantSz || xy != p * (kPanelWidth / 2u)) {
            sm8845_usbcon_printf("[dpu] direct REFUSED: VIG%u mismatch (addr=0x%08x stride=%u sz=0x%08x xy=0x%08x)\r\n",
                                 p, adr, str, sz, xy);
            return false;
        }
    }

    // 2. Discover Display SMR -> CB read-only (never assume CB index, never write SMR/S2CR/CBAR)
    uint32_t idr0 = mmioRd32(gDir.smmu, 0x020u);
    uint32_t idr1 = mmioRd32(gDir.smmu, 0x024u);
    uint32_t nSmrg = idr0 & 0xffu;
    uint32_t nCb   = idr1 & 0xffu;
    gDir.pgSz      = (idr1 & (1u << 31)) ? 0x10000u : 0x1000u;
    uint32_t numPg = 1u << (((idr1 >> 28) & 7u) + 1u);
    gDir.cbBaseOff = numPg * gDir.pgSz;

    uint32_t smrIdx = ~0u, s2cr = 0;
    for (uint32_t i = 0; i < nSmrg && i < 128u; ++i) {
        uint32_t smr = mmioRd32(gDir.smmu, 0x800u + i * 4u);
        if ((smr >> 31) && (((kDisplaySid ^ smr) & ~(smr >> 16) & 0x7fffu) == 0u)) {
            if (smrIdx != ~0u) {
                sm8845_usbcon_printf("[dpu] direct REFUSED: multiple SMRs match SID 0x800 (%u, %u)\r\n", smrIdx, i);
                return false;
            }
            smrIdx = i;
            s2cr = mmioRd32(gDir.smmu, 0xc00u + i * 4u);
        }
    }
    if (smrIdx == ~0u || ((s2cr >> 16) & 3u) != 0u || (s2cr & 0xffu) >= nCb) {
        sm8845_usbcon_printf("[dpu] direct REFUSED: no translating SMR for SID 0x800 (smr=%d s2cr=0x%08x)\r\n",
                             static_cast<int>(smrIdx), s2cr);
        return false;
    }
    gDir.bank  = s2cr & 0xffu;
    gDir.cbOff = gDir.cbBaseOff + gDir.bank * gDir.pgSz;
    if (gDir.cbOff + 0x1000u > kAppsSmmuSize) {
        sm8845_usbcon_printf("[dpu] direct REFUSED: CB%u out of mapped SMMU range\r\n", gDir.bank);
        return false;
    }

    // UFS CB0 census (must remain completely untouched!)
    uint32_t ufsS2cr = mmioRd32(gDir.smmu, 0xc00u);
    uint32_t ufsCb   = ufsS2cr & 0xffu;
    gDir.cb0Off      = (ufsCb < nCb && ufsCb != gDir.bank) ? (gDir.cbBaseOff + ufsCb * gDir.pgSz) : 0u;
    gDir.ufsBefore[0] = mmioRd32(gDir.smmu, 0x800u);
    gDir.ufsBefore[1] = ufsS2cr;
    gDir.ufsBefore[2] = gDir.cb0Off ? mmioRd32(gDir.smmu, gDir.cb0Off + 0x00u) : 0u;
    gDir.ufsBefore[3] = gDir.cb0Off ? mmioRd32(gDir.smmu, gDir.cb0Off + 0x20u) : 0u;
    if (gDir.ufsBefore[0] == 0xffffffffu || gDir.ufsBefore[1] == 0xffffffffu) {
        sm8845_usbcon_printf("[dpu] direct REFUSED: UFS SMR0/S2CR0 reads all-ones\r\n");
        return false;
    }

    uint32_t cbar  = mmioRd32(gDir.smmu, gDir.pgSz + gDir.bank * 4u);
    uint32_t cba2r = mmioRd32(gDir.smmu, gDir.pgSz + 0x800u + gDir.bank * 4u);
    gDir.va64      = (cba2r & 1u) != 0u;
    gDir.found[0]  = mmioRd32(gDir.smmu, gDir.cbOff + 0x10u);
    gDir.found[1]  = mmioRd32(gDir.smmu, gDir.cbOff + 0x20u);
    gDir.found[2]  = mmioRd32(gDir.smmu, gDir.cbOff + 0x24u);
    gDir.found[3]  = mmioRd32(gDir.smmu, gDir.cbOff + 0x30u);
    gDir.found[4]  = mmioRd32(gDir.smmu, gDir.cbOff + 0x38u);
    gDir.found[5]  = mmioRd32(gDir.smmu, gDir.cbOff + 0x3cu);
    gDir.found[6]  = mmioRd32(gDir.smmu, gDir.cbOff + 0x00u);
    if (((cbar >> 16) & 3u) != 1u || (gDir.found[6] & 1u) != 0u) {
        sm8845_usbcon_printf("[dpu] direct REFUSED: CB%u CBAR=0x%08x SCTLR=0x%08x (want Stage-1 off)\r\n",
                             gDir.bank, cbar, gDir.found[6]);
        return false;
    }

    // 3. Allocate kTotalTables (185) contiguous 4 KiB page-table pages below 40-bit PA
    if (!gCb3Lock) gCb3Lock = IOLockAlloc();
    gDir.ptBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        static_cast<mach_vm_size_t>(kTotalTables) * 4096u, 0x000000ffffffffffULL);
    if (!gDir.ptBuf || gDir.ptBuf->prepare() != kIOReturnSuccess) {
        sm8845_usbcon_printf("[dpu] direct REFUSED: page-table alloc failed\r\n");
        return false;
    }
    gDir.tablesVa = static_cast<uint8_t *>(gDir.ptBuf->getBytesNoCopy());
    IOByteCount segLen = 0;
    gDir.tablesPa = gDir.ptBuf->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
    if (!gDir.tablesVa || !gDir.tablesPa || segLen < static_cast<IOByteCount>(kTotalTables) * 4096u) {
        sm8845_usbcon_printf("[dpu] direct REFUSED: page-table not contiguous (seg=%llu)\r\n",
                             static_cast<unsigned long long>(segLen));
        return false;
    }
    memset(gDir.tablesVa, 0, static_cast<size_t>(kTotalTables) * 4096u);

    // L1: index 2 (0x80000000..0xbfffffff) -> L2_slots(1); index 3 (0xc0000000..0xffffffff) -> L2_panel(2)
    ptPage(0)[kSlotBase >> 30]   = (gDir.tablesPa + 1ULL * 4096u) | 3ULL;
    ptPage(0)[kSplashPhys >> 30] = (gDir.tablesPa + 2ULL * 4096u) | 3ULL;
    for (uint32_t k = 0; k < kSlotL3Count; ++k) {
        ptPage(1)[((kSlotBase >> 21) & 0x1ffu) + k] = (gDir.tablesPa + static_cast<uint64_t>(3u + k) * 4096u) | 3ULL;
    }
    for (uint32_t k = 0; k < kDpoDirL3Count; ++k) {
        ptPage(1)[((kDpoDirBase >> 21) & 0x1ffu) + k] =
            (gDir.tablesPa + static_cast<uint64_t>(3u + kSlotL3Count + k) * 4096u) | 3ULL;
    }
    for (uint32_t k = 0; k < kDpoL3Count; ++k) {
        ptPage(1)[((kDpoIova >> 21) & 0x1ffu) + k] =
            (gDir.tablesPa + static_cast<uint64_t>(3u + kSlotL3Count + kDpoDirL3Count + k) * 4096u) | 3ULL;
    }
    const uint32_t splashL3First = 3u + kSlotL3Count + kDpoDirL3Count + kDpoL3Count;
    const uint32_t splashL2Base = (static_cast<uint32_t>(kSplashPhys) >> 21) & 0x1ffu;
    for (uint32_t k = 0; k < kSplashL3Count; ++k) {
        ptPage(2)[splashL2Base + k] = (gDir.tablesPa + static_cast<uint64_t>(splashL3First + k) * 4096u) | 3ULL;
    }
    // Identity-map entire 43 MiB cont_splash_region (0xfc800000..0xff2fffff, incl. GOP FB & DSI pkt 0xff2ff000)
    uint64_t *splashL3 = ptPage(splashL3First);
    const uint32_t splashFirst = (static_cast<uint32_t>(kSplashPhys) >> 12) & 0x1ffu;
    for (uint64_t off = 0; off < kSplashSize; off += 4096ULL) {
        splashL3[splashFirst + (off >> 12)] = pteLeafRo(kSplashPhys + off);
    }
    cleanDcacheRange(gDir.tablesVa, static_cast<size_t>(kTotalTables) * 4096u);

    // 4. Program CB3's own context registers ONLY and enable translation
    if (gDir.va64) {
        mmioWr32(gDir.smmu, gDir.cbOff + 0x10u, kTcr2_40Bit);
    }
    mmioWr32(gDir.smmu, gDir.cbOff + 0x20u, static_cast<uint32_t>(gDir.tablesPa));
    mmioWr32(gDir.smmu, gDir.cbOff + 0x24u, static_cast<uint32_t>(gDir.tablesPa >> 32) | (kDispAsid << 16));
    mmioWr32(gDir.smmu, gDir.cbOff + 0x30u, gDir.va64 ? kTcr32Bit : kTcrLpae);
    mmioWr32(gDir.smmu, gDir.cbOff + 0x38u, kMair0);
    mmioWr32(gDir.smmu, gDir.cbOff + 0x3cu, 0u);
    cbTlbAll();
    uint32_t staleFsr = mmioRd32(gDir.smmu, gDir.cbOff + 0x58u);
    if (staleFsr) mmioWr32(gDir.smmu, gDir.cbOff + 0x58u, staleFsr);

    uint32_t fr0 = mmioRd32(gDir.mdss, kIntf1Frame);
    mmioWr32(gDir.smmu, gDir.cbOff + 0x00u, kSctlrOn);
    gDir.live = true;

    // 5. Watch for 100 ms: zero faults AND panel 120 Hz frame counter must advance
    uint32_t fsr = 0;
    for (uint32_t ms = 0; ms < 100u; ++ms) {
        IOSleep(1);
        fsr = mmioRd32(gDir.smmu, gDir.cbOff + 0x58u);
        if (fsr & kFsrFault) break;
    }
    uint32_t fr1 = mmioRd32(gDir.mdss, kIntf1Frame);
    if ((fsr & kFsrFault) || fr1 == fr0) {
        sm8845_usbcon_printf(
            "\r\n[dpu] direct FAULT/STALL after CB%u switch: FSR=0x%08x FAR=0x%08x%08x fr=%u->%u -> ROLLBACK\r\n",
            gDir.bank, fsr, mmioRd32(gDir.smmu, gDir.cbOff + 0x64u), mmioRd32(gDir.smmu, gDir.cbOff + 0x60u), fr0, fr1);
        gDir.live = false;
        restoreBank();
        return false;
    }

    // Verify UFS CB0 untouched
    bool ufsOk = (mmioRd32(gDir.smmu, 0x800u) == gDir.ufsBefore[0]) &&
                 (mmioRd32(gDir.smmu, 0xc00u) == gDir.ufsBefore[1]) &&
                 (!gDir.cb0Off || (mmioRd32(gDir.smmu, gDir.cb0Off + 0x00u) == gDir.ufsBefore[2] &&
                                   mmioRd32(gDir.smmu, gDir.cb0Off + 0x20u) == gDir.ufsBefore[3]));
    __atomic_store_n(&native_ufs_dpu_state, (1u << 31) | gDir.bank, __ATOMIC_RELEASE);
    initPanelMask();
    initDpuHwVblankLocked();
    sm8845_usbcon_printf(
        "\r\n[dpu] DIRECT SCANOUT LIVE! CB%u (SMR%u, VA64=%u) 4x32MiB@0x%08x fr=%u->%u(+%u/100ms) UFS_CB0=%s\r\n",
        gDir.bank, smrIdx, gDir.va64 ? 1u : 0u, kSlotBase, fr0, fr1, fr1 - fr0, ufsOk ? "INTACT" : "CHANGED!");
    return true;
}

uint32_t native_ufs_dpu_map(unsigned slot, const uint64_t *pages, unsigned count) {
    if (!gDir.live || slot >= kSlots || count == 0u || count > (kSlotBytes / 4096u)) {
        return 0u;
    }
    if (gCb3Lock) IOLockLock(gCb3Lock);
    uint64_t *l3 = ptPage(3u + slot * (kSlotBytes >> 21));
    const uint32_t nEntries = kSlotBytes / 4096u;
    for (uint32_t i = 0; i < nEntries; ++i) {
        l3[i] = (i < count) ? pteLeafRo(pages[i]) : 0ULL;
    }
    cleanDcacheRange(l3, static_cast<size_t>(nEntries) * sizeof(uint64_t));
    cbTlbAll();
    if (gCb3Lock) IOLockUnlock(gCb3Lock);
    return kSlotBase + slot * kSlotBytes;
}

static bool flipsHeld(void) { return __atomic_load_n(&gFlipHold, __ATOMIC_SEQ_CST) != 0u; }

// Under gCb3Lock: whether the pipes are free, what they show and which picture is the newest change together. macOS's flips and flipsBack() come from
// two threads. The gate is asked here, too: it may have been opened while this waited for the lock.
static void flipLocked(uint32_t iova, uint32_t stride) {
    const MdssUse use;
    const uint32_t useStride = (stride >= kPanelStride && stride <= 16384u) ? (stride & 0xffffu) : kPanelStride;
    if (use.ok && !flipsHeld()) {   // else the display is off: the picture is remembered and shown when it is back
        for (uint32_t p = 0; p < 2u; ++p) {
            mmioWr32(gDir.mdss, kVigRec0[p] + kRecAddr, iova);
            mmioWr32(gDir.mdss, kVigRec0[p] + kRecStride, useStride);
        }
        arefSet(false); // a new picture: back to one transfer per TE before the flush
        mmioWr32(gDir.mdss, kCtl0FlushOff, kFlushMask);
    }
    gDir.lastIova = iova;
    gDir.lastStride = useStride;
    gDir.flipCount++;
}

bool opd2515_dpu_flip(uint32_t iova, uint32_t stride) {
    const MdssUse use;
    if (!gDir.live) return false;
    const uint32_t fsr = use.ok && !flipsHeld() ? mmioRd32(gDir.smmu, gDir.cbOff + 0x58u) : 0u;
    if (fsr & kFsrFault) {
        gDir.faultCount++;
        sm8845_usbcon_printf(
            "\r\n[dpu] DIRECT FAULT on flip #%u: CB%u FSR=0x%08x FAR=0x%08x%08x -> rolling back to CPU copy\r\n",
            gDir.flipCount, gDir.bank, fsr,
            mmioRd32(gDir.smmu, gDir.cbOff + 0x64u), mmioRd32(gDir.smmu, gDir.cbOff + 0x60u));
        opd2515_dpu_direct_undo();
        return false;
    }
    if (gCb3Lock) IOLockLock(gCb3Lock);
    const bool live = gDir.live;   // opd2515_dpu_direct_undo() may have come while this waited: the pipes are the boot picture's then
    if (live) flipLocked(iova, stride);
    if (gCb3Lock) IOLockUnlock(gCb3Lock);
    return live;
}

// The pipes are macOS's again: the hold ends, and its newest picture goes to them. `seen`: only if one has come since that count.
static void flipsBack(const uint32_t *seen = nullptr) {
    if (gCb3Lock) IOLockLock(gCb3Lock);
    __atomic_store_n(&gFlipHold, 0u, __ATOMIC_RELEASE);
    if (gDir.live && gDir.lastIova && (!seen || gDir.flipCount != *seen)) flipLocked(gDir.lastIova, gDir.lastStride);
    if (gCb3Lock) IOLockUnlock(gCb3Lock);
}

bool opd2515_dpu_flushed(void) {
    const MdssUse use;
    if (!gDir.live || !gDir.mdss || !use.ok) return true;
    // While panel is in DSI ULPS during the initial 3 s lock-transition grace window,
    // DPU scanout is halted (no TE to clear CTL_FLUSH), so retire immediately to let
    // SACSwitchToLoginWindow() + OPDUnlockPlugin render the lock UI before wake.
    if (__atomic_load_n(&gUlpsActive, __ATOMIC_ACQUIRE) != 0u && !opd2515_buttons_is_sleep_paced()) {
        return true;
    }
    return (mmioRd32(gDir.mdss, kCtl0FlushOff) & kFlushMask) == 0u;
}

void dpoEmergencyKill(bool quiet);

void opd2515_dpu_direct_undo(void) {
    (void)opd2515_disp::vblankSuspendAndDrain(&gVblank);
    dpoEmergencyKill(true);
    if (!gDir.live) return;
    __atomic_store_n(&gDir.live, false, __ATOMIC_SEQ_CST);   // before the RC words go back: panelMaskBack() looks at it after its write
    __atomic_store_n(&native_ufs_dpu_state, 0u, __ATOMIC_RELEASE);
    // Also called just before every restart: a store to a display without power would keep it from happening.
    const MdssUse use;
    if (use.ok) arefEnd(); // first: the flush below is only taken over with the next transfer, and the wait for it ends after 30 ms
    if (gDir.mdss && use.ok) pipesToPanel(true);
    if (gDir.smmu && gDir.cbOff && use.ok) restoreBank();
}

int opd2515_dpu_vblank_register(void (*cb)(void *), void *ctx) {
    return opd2515_disp::vblankRegister(&gVblank, cb, ctx);
}

void opd2515_dpu_vblank_arm(bool enable) {
    opd2515_disp::vblankArm(&gVblank, enable);
}

bool opd2515_dpu_vblank_teardown(void) {
    return opd2515_disp::vblankUnregisterAndDrain(&gVblank);
}

uint64_t opd2515_dpu_vblank_last_abs(void) {
    return opd2515_disp::vblankLastAbs(&gVblank);
}

void opd2515_dpu_get_telemetry(Opd2515DpuTelemetry *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->directLive = gDir.live ? 1u : 0u;
    int32_t pct = __atomic_load_n(&gBlCurPct, __ATOMIC_RELAXED);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    out->blPct     = static_cast<uint8_t>(pct);
    out->blLevel   = static_cast<uint16_t>(__atomic_load_n(&gBlTarget, __ATOMIC_RELAXED));
    const MdssUse use;
    out->intfFrame = gDir.mdss && use.ok ? mmioRd32(gDir.mdss, kIntf1Frame) : 0u;
    out->cb3Fsr    = (gDir.smmu && gDir.cbOff) ? mmioRd32(gDir.smmu, gDir.cbOff + 0x58u) : 0u;
    out->flips     = gDir.flipCount;
    out->faults    = gDir.faultCount;
}

static void requestBacklight(int requested, bool manual) {
    if (opd2515_buttons_is_screen_off()) return;
    const uint64_t now = mach_absolute_time();
    if (manual) {
        uint64_t grace = 0;
        nanoseconds_to_absolutetime(30000000000ULL, &grace);
        __atomic_store_n(&gManualUntil, now + grace, __ATOMIC_RELEASE);
        __atomic_fetch_add(&gAlsRampGen, 1u, __ATOMIC_ACQ_REL);
    } else if (now < __atomic_load_n(&gManualUntil, __ATOMIC_ACQUIRE)) return;
    const int pct = static_cast<int>(opd2515_bl::clampPct(requested));
    __atomic_store_n(&gBlCurPct, pct, __ATOMIC_RELEASE);
    __atomic_store_n(&gBlTarget, opd2515_bl::dbv(pct), __ATOMIC_RELEASE);
    launchWorker(kMaskBlSet);
}
void opd2515_dpu_step_backlight(int deltaPct) {
    requestBacklight(__atomic_load_n(&gBlCurPct, __ATOMIC_ACQUIRE) + deltaPct, true);
}
void opd2515_dpu_set_backlight_pct(int pct) { requestBacklight(pct, true); }

void opd2515_dpu_als_backlight_dbv(uint32_t targetDbv) {
    if (opd2515_buttons_is_screen_off()) return;
    if (mach_absolute_time() < __atomic_load_n(&gManualUntil, __ATOMIC_ACQUIRE)) return;
    const uint32_t minDbv = opd2515_bl::dbv(opd2515_bl::kMinPct);
    if (targetDbv < minDbv) targetDbv = minDbv;
    if (targetDbv > opd2515_bl::kMaxDbv) targetDbv = opd2515_bl::kMaxDbv;
    __atomic_store_n(&gBlAlsTargetDbv, targetDbv, __ATOMIC_SEQ_CST);
    if (targetDbv == __atomic_load_n(&gBlAppliedDbv, __ATOMIC_ACQUIRE)) return;
    if (__atomic_exchange_n(&gAlsRampBusy, 1u, __ATOMIC_SEQ_CST) == 0u) {
        thread_t th = nullptr;
        if (kernel_thread_start(alsBlRampWorker, nullptr, &th) == KERN_SUCCESS) {
            thread_deallocate(th);
        } else {
            __atomic_store_n(&gAlsRampBusy, 0u, __ATOMIC_RELEASE);
        }
    }
}

void opd2515_dpu_als_backlight_pct(int pct) {
    opd2515_dpu_als_backlight_dbv(opd2515_bl::dbv(pct));
}

void opd2515_dpu_als_backlight_cancel(void) {
    __atomic_fetch_add(&gAlsRampGen, 1u, __ATOMIC_ACQ_REL);
}

uint32_t opd2515_dpu_get_backlight_dbv(void) {
    uint32_t dbv = __atomic_load_n(&gBlAppliedDbv, __ATOMIC_ACQUIRE);
    const uint32_t minDbv = opd2515_bl::dbv(opd2515_bl::kMinPct);
    if (dbv < minDbv) dbv = minDbv;
    if (dbv > opd2515_bl::kMaxDbv) dbv = opd2515_bl::kMaxDbv;
    return dbv;
}

int opd2515_dpu_get_backlight_pct(void) {
    int32_t pct = __atomic_load_n(&gBlCurPct, __ATOMIC_RELAXED);
    if (pct < 5) pct = 5;
    if (pct > 100) pct = 100;
    return pct;
}

void opd2515_dpu_panel_result(OpdPanelResult *out) {
    *out = {};
    out->lastFailure = "unavailable";
    if (!gDsiLock || !IOLockTryLock(gDsiLock)) return;
    *out = gPanelResult;
    out->activeMask = __atomic_load_n(&gUlpsActive, __ATOMIC_ACQUIRE);
    out->enterCount = __atomic_load_n(&gUlpsEnterCnt, __ATOMIC_RELAXED);
    out->exitCount = __atomic_load_n(&gUlpsExitCnt, __ATOMIC_RELAXED);
    IOLockUnlock(gDsiLock);
}

bool opd2515_dpu_panel_transition(bool sleep, uint64_t epoch) {
    if (sleep && opd2515_aod_begin(epoch)) return true;   // off, as far as everybody else is concerned
    return runDsiPanelSleep(sleep, epoch);
}

void opd2515_dpu_set_panel_sleep(int sleep) {
    if (!sleep && opd2515_dispgate::isClosed(gMdss)) (void)opd2515_dpu_power_back();   // the wake has not done it yet
    runDsiPanelSleep(sleep != 0, 0); // LPM stress test, outside the button state machine
}

// A sleep with the display's rail off: only while the panel sleeps and its lanes rest. 0 = the rail may go.
int opd2515_dpu_power_save(void) {
    __atomic_fetch_add(&gAlsRampGen, 1u, __ATOMIC_ACQ_REL);
    for (uint32_t ms = 0u; __atomic_load_n(&gAlsRampBusy, __ATOMIC_ACQUIRE) != 0u && ms < 100u; ms += 5u) {
        IOSleep(5);
    }
    // "Screen off" only asks the external screen's threads to stop, and a sleep from the menu follows at once.
    for (uint32_t ms = 0u; !externalIdle(); ms += 10u) {
        if (ms >= 2000u) return -5;
        IOSleep(10);
    }
    if (gDsiLock) IOLockLock(gDsiLock);
    int rc = opd2515_dispgate::isClosed(gMdss) ? -4 : -3;   // still off: the last rebuild failed
    if (rc == -3 && gPanelAsleep && gUlpsActive && gDir.live) {
        const uint32_t seen = gDir.flipCount;
        const uint32_t hold = __atomic_exchange_n(&gFlipHold, 1u, __ATOMIC_ACQ_REL);
        opd2515_dispgate::close(gMdss);
        for (uint32_t ms = 0u; ms < 100u && !opd2515_dispgate::isEmpty(gMdss); ++ms) IOSleep(1);   // a flip under way ends
        IODelay(200);
        rc = opd2515_dispgate::isEmpty(gMdss) ? opd2515_dispcold_save() : -6;
        if (rc == -4) {   // half off and not to be brought back: nobody may touch it, the sleep keeps its rail, the wake tries again
            if (gDsiLock) IOLockUnlock(gDsiLock);
            return rc;
        }
        if (rc != 0) {
            opd2515_dispgate::open(gMdss);
            if (rc == -3) {   // switched off part of the way and rebuilt at once: the colour blocks came back bypassed, the RC units empty
                if (gColourKelvin != 0u) (void)colourWrite(gColourKelvin);
                panelMaskBack();
            }
            if (hold == 0u) flipsBack(&seen);   // a picture that came meanwhile was only remembered; the wake does not look after it
        }
    }
    if (gDsiLock) IOLockUnlock(gDsiLock);
    return rc;
}

// The translation setup of the display's own bank. A sleep that switched it off would send the next picture's fetch to untranslated addresses,
// which belong to the firmware: the tablet restarts at once. Returns the number of words that had to be written again.
static uint32_t bankBack(bool alone = false) {   // alone: one core, interrupts masked
    if (!gDir.live || !gDir.smmu || !gDir.cbOff) return 0u;
    const uint32_t want[6][2] = {{0x10u, kTcr2_40Bit}, {0x20u, static_cast<uint32_t>(gDir.tablesPa)},
                                 {0x24u, static_cast<uint32_t>(gDir.tablesPa >> 32) | (kDispAsid << 16)},
                                 {0x30u, gDir.va64 ? kTcr32Bit : kTcrLpae}, {0x38u, kMair0}, {0x3cu, 0u}};
    uint32_t n = 0u;
    for (uint32_t i = gDir.va64 ? 0u : 1u; i < 6u; ++i) {
        const uint32_t known = i == 0u ? 0x38007u : ~0u;   // TCR2 reads back with bits of its own
        if ((mmioRd32(gDir.smmu, gDir.cbOff + want[i][0]) & known) == (want[i][1] & known)) continue;
        mmioWr32(gDir.smmu, gDir.cbOff + want[i][0], want[i][1]);
        ++n;
    }
    cbTlbAll(alone);
    if ((mmioRd32(gDir.smmu, gDir.cbOff + 0x00u) & kSctlrCheck) != (kSctlrOn & kSctlrCheck)) {
        mmioWr32(gDir.smmu, gDir.cbOff + 0x00u, kSctlrOn);
        ++n;
    }
    return n;
}

// For the moment before the cores go off, one core and interrupts masked: bit 0 = the panel sleeps, its lanes rest and nothing is sent,
// bit 1 = the display is stored and off.
uint32_t opd2515_dpu_rest_state(void) {
    const bool rests = gPanelAsleep && __atomic_load_n(&gUlpsActive, __ATOMIC_ACQUIRE) != 0u && !opd2515_dpout_is_hw_on() && opd2515_dp_is_idle();
    return (rests ? 1u : 0u) | (opd2515_dispgate::isClosed(gMdss) ? 2u : 0u);
}

// After it: everything back as before the sleep, with the lanes at rest; the panel's wake goes on from there as always. Under gDsiLock.
static int powerBackLocked(uint32_t *bankWords) {
    const uint32_t bank = bankBack();
    *bankWords = bank;
    int rc = opd2515_dispcold_restore();
    for (uint32_t again = 0u; rc < 0 && again < 3u; ++again) {
        IOSleep(20);
        rc = opd2515_dispcold_restore();
    }
    if (rc >= 0) opd2515_dispgate::open(gMdss);
    if (rc >= 0) {
        if (gColourKelvin != 0u) (void)colourWrite(gColourKelvin);   // the blocks came back bypassed
        if (rc > 0) panelMaskBack();
        flipsBack();   // the newest picture, not the stored one
    }
    return rc;
}

int opd2515_dpu_power_back(void) {
    uint32_t bank = 0u;
    if (gDsiLock) IOLockLock(gDsiLock);
    const int rc = powerBackLocked(&bank);
    if (gDsiLock) IOLockUnlock(gDsiLock);
    if (rc != 0 || bank) sm8845_usbcon_printf("\r\n[dpu] display power back: rc=%d, translation words written again: %u\r\n", rc, bank);
    return rc;
}

// ---- Always-on display ----
// Opd2515Aod.cpp decides and draws, Opd2515AodProto.h has the panel's commands and the order on the link. While our picture is shown everything
// else sees a panel that sleeps with its lanes at rest: the same flags, and macOS's newest picture waiting in the pipes.
constexpr uint32_t kAodIova = 0x94000000u, kAodTables = 9u;   // behind the external display's memory; 18 MiB of addresses, one more page per table
static_assert(kAodIova >= kDpoIova + (kDpoL3Count << 21), "the external display's addresses end before");
static volatile uint8_t *gAodLink = nullptr;                  // the DSI host and its PHY

struct AodIo {
    bool alone = false;   // one core, interrupts masked
    static uint32_t rd(uint32_t off) { return off >= opd2515_aod::kDsi ? mmioRd32(gAodLink, off - opd2515_aod::kDsi) : mmioRd32(gDir.mdss, off); }
    static void wr(uint32_t off, uint32_t v) {
        if (off >= opd2515_aod::kDsi) mmioWr32(gAodLink, off - opd2515_aod::kDsi, v); else mmioWr32(gDir.mdss, off, v);
    }
    static uint64_t now() {   // 19.2 MHz
        uint64_t t = 0;
        __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(t));
        return t * 10u / 192u;
    }
    void us(uint32_t n) const { if (alone) spinUs(n); else IODelay(n); }
    void nap() const { if (alone) us(100u); else IOSleep(1); }
};
static bool aodSend(volatile uint8_t *dsi, volatile uint8_t *pkt, const opd2515_aod::Batch &b, const char *label) {
    bool ok = !b.bad;
    for (uint32_t i = 0u; i < b.count && ok; ++i) ok = dsi0SendDma(dsi, pkt, b.pkt[i].words, b.pkt[i].nWords, b.pkt[i].byteLen, label, true);
    return ok;
}
static bool aodLeave(volatile uint8_t *dsi, volatile uint8_t *pkt, const char *label) {   // out of the low power mode
    return gAodLeave.now([&]() { return aodSend(dsi, pkt, opd2515_aod::leaveBatch(), label); });
}
static bool aodLeaveLateLocked(volatile uint8_t *dsi, volatile uint8_t *pkt) {   // what an earlier way out did not deliver
    return gAodLeave.late([&]() { return aodSend(dsi, pkt, opd2515_aod::leaveBatch(), "AOD leave, late"); });
}

static bool flipsOut(void) {   // nobody is in opd2515_dpu_flip() any more
    for (uint32_t ms = 0u; ms < 100u && !opd2515_dispgate::isEmpty(gMdss); ++ms) IOSleep(1);
    return opd2515_dispgate::isEmpty(gMdss);
}
// From here to aodGive() the pipes are ours, macOS's pictures are only remembered. false = somebody is still at them, or macOS has gone back to its
// other way to the screen: our address means nothing then.
static bool aodTake(opd2515_aod::Picture *theirs) {
    __atomic_store_n(&gFlipHold, 1u, __ATOMIC_SEQ_CST);
    const bool ours = flipsOut() && gDir.live;
    *theirs = {gDir.lastIova, gDir.lastStride};
    return ours;
}
// macOS's newest picture waits in the pipes again, also one that came just now.
static void aodGive(bool ours) {
    AodIo io;
    for (uint32_t i = 0u; i < 4u; ++i) {
        const opd2515_aod::Picture newest = {gDir.lastIova, gDir.lastStride};
        if (ours) opd2515_aod::point(io, newest);
        __atomic_store_n(&gFlipHold, 0u, __ATOMIC_SEQ_CST);
        if (!ours || (flipsOut() && gDir.lastIova == newest.address)) return;
        __atomic_store_n(&gFlipHold, 1u, __ATOMIC_SEQ_CST);
        (void)flipsOut();
    }
    __atomic_store_n(&gFlipHold, 0u, __ATOMIC_SEQ_CST);
}
// One at an address of ours is taken back: macOS's next picture would end the direct way to the screen because of it.
static bool aodFault(void) {
    const uint32_t fsr = mmioRd32(gDir.smmu, gDir.cbOff + 0x58u);
    if ((fsr & kFsrFault) == 0u) return false;
    const uint32_t at = mmioRd32(gDir.smmu, gDir.cbOff + 0x60u);
    if (at >= kAodIova && at < kAodIova + (kAodTables << 21)) mmioWr32(gDir.smmu, gDir.cbOff + 0x58u, fsr);
    return true;
}

static int aodShowLocked(volatile uint8_t *dsi, volatile uint8_t *pkt, uint32_t address, opd2515_aod::Level level) {
    using namespace opd2515_aod;
    AodIo io;
    const uint32_t bl0[2] = {0xc0390003u, 0x00000051u};
    gPanelAsleep = true;   // nobody else sends anything now, also not after a failure: the caller switches the panel off then
    (void)opd2515_disp::vblankSuspendAndDrain(&gVblank);
    int rc = dsi0SendDma(dsi, pkt, bl0, 2u, 8u, "AOD dark", true) ? 0 : -10;
    IOSleep(16);
    arefHold(true);
    const uint32_t every = io.rd(kRepeat);
    if ((every & kRepeatOn) != 0u) __atomic_store_n(&gSavedAutoref, every, __ATOMIC_RELEASE);
    Picture theirs = {};
    const bool ours = aodTake(&theirs);
    if (!ours && rc == 0) rc = -11;
    if (rc == 0 && !sendPicture(io, Picture{address, kPanelStride}, kFrameLimitUs)) rc = -12;
    if (rc == 0 && aodFault()) rc = -13;
    if (rc == 0 && !aodSend(dsi, pkt, enterBatch(level), "AOD enter")) rc = -14;
    if (rc == 0 && !dsi0EnterUlpsLocked(dsi, opd2515_disp::kDsiLanesAll5)) rc = -15;
    if (rc <= -14) (void)aodLeave(dsi, pkt, "AOD undo");
    aodGive(ours);
    if (rc == 0) {
        gAodShown = level;
        opd2515_dispcold_hold_pads(1u);   // should the display be switched off for a sleep under this picture
    } else {   // as it was, for the usual way to switch the panel off
        io.wr(kRepeat, every);
        arefHold(false);
    }
    return rc;
}

// Addresses for the picture: `count` pages of 4 KiB. Tables of their own, made at the first use. 0 = no.
uint32_t opd2515_dpu_aod_map(const uint64_t *pages, uint32_t count) {
    static IOBufferMemoryDescriptor *tables = nullptr;
    if (tables || !gDir.live || !gCb3Lock || !pages || count == 0u || count > kAodTables * 512u) return 0u;
    IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        static_cast<mach_vm_size_t>(kAodTables) * 4096u, 0x000000ffffffffffULL);
    if (!buf) return 0u;
    IOByteCount len = 0;
    uint64_t *l3 = buf->prepare() == kIOReturnSuccess ? static_cast<uint64_t *>(buf->getBytesNoCopy()) : nullptr;
    const uint64_t pa = l3 ? buf->getPhysicalSegment(0, &len, kIOMemoryMapperNone) : 0u;
    if (!pa || (pa & 0xfffu) != 0u || len < static_cast<IOByteCount>(kAodTables) * 4096u) { buf->release(); return 0u; }
    for (uint32_t i = 0u; i < kAodTables * 512u; ++i) l3[i] = i < count ? pteLeafRo(pages[i]) : 0ULL;
    cleanDcacheRange(l3, static_cast<size_t>(kAodTables) * 4096u);
    IOLockLock(gCb3Lock);
    uint64_t *l2 = ptPage(1) + ((kAodIova >> 21) & 0x1ffu);
    for (uint32_t k = 0u; k < kAodTables; ++k) l2[k] = (pa + static_cast<uint64_t>(k) * 4096u) | 3ULL;
    cleanDcacheRange(l2, kAodTables * sizeof(uint64_t));
    cbTlbAll();
    IOLockUnlock(gCb3Lock);
    tables = buf;
    return kAodIova;
}

// 0 = the panel shows the picture at `address` in its low power mode and rests. Below -9 it is dark and has to be switched off the usual way,
// above that nothing was done.
int opd2515_dpu_aod_show(uint32_t address, uint32_t level, uint64_t epoch) {
    if (!gDsiLock || !address || !gDir.live || !externalIdle()) return -1;
    IOLockLock(gDsiLock);
    if (!gAodLink) (void)mapMmio(kDsi0Phys, 0x2000u, &gAodLink);
    int rc = -2;
    volatile uint8_t *pkt = nullptr;
    const bool can = gAodLink && gDir.live && gDir.lastIova != 0u && !opd2515_dispgate::isClosed(gMdss) && !gPanelAsleep && gFlipHold == 0u &&
                     __atomic_load_n(&gUlpsEnable, __ATOMIC_ACQUIRE) != 0u && !aodFault();
    IOMemoryMap *pktMap = can ? mapMmio(kDsiPktPhys, 0x1000u, &pkt) : nullptr;
    if (pktMap) {
        rc = aodShowLocked(gAodLink, pkt, address, static_cast<opd2515_aod::Level>(level));
        pktMap->release();
    }
    if (rc == 0) {
        gPanelResult.epoch = epoch;
        gPanelResult.dcsMask = 7u;
        gPanelResult.sleepIn = gPanelResult.valid = true;
    }
    IOLockUnlock(gDsiLock);
    return rc;
}

static void aodGoneLocked(void) {   // our picture is not shown any more
    gAodShown = 0u;
    gAodEnding = false;
    opd2515_dispcold_hold_pads(0u);
}
// The way out of the low power mode, dark, before any frame. The panel sleeps no longer after this, its lanes are awake.
static bool aodLinkUpLocked(volatile uint8_t *dsi, volatile uint8_t *pkt) {
    AodIo io;
    const uint32_t clock = __atomic_load_n(&gSavedPhyClkLn, __ATOMIC_ACQUIRE);
    uint32_t rest = __atomic_load_n(&gUlpsActive, __ATOMIC_ACQUIRE);
    gAodLeave.owed = true;
    if (rest != 0u) {
        rest = opd2515_aod::lanesWake(io, clock);
        if (rest != 0u) rest = opd2515_aod::lanesWake(io, clock);
        __atomic_store_n(&gUlpsActive, rest, __ATOMIC_RELEASE);
        if (rest == 0u) __atomic_fetch_add(&gUlpsExitCnt, 1u, __ATOMIC_RELAXED);
    }
    return rest == 0u && aodLeave(dsi, pkt, "AOD leave");
}
// The screen is wanted: macOS's newest picture reaches the panel while it is dark, the caller sets the brightness. As long as the usual way takes
// (0x11 and 0x29 with their waits), so that macOS has the same time for a fresh picture. false = the usual way has to follow.
static bool aodBackLocked(volatile uint8_t *dsi, volatile uint8_t *pkt) {
    constexpr uint32_t kDarkUs = 140000u;
    AodIo io;
    const uint64_t t0 = io.now();
    const bool left = aodLinkUpLocked(dsi, pkt);
    aodGoneLocked();
    if (__atomic_load_n(&gUlpsActive, __ATOMIC_ACQUIRE) != 0u) return false;
    const uint32_t every = __atomic_load_n(&gSavedAutoref, __ATOMIC_ACQUIRE);
    io.wr(opd2515_aod::kRepeat, every != 0u ? every : opd2515_aod::kEveryRefresh);
    arefHold(false);
    const bool there = opd2515_aod::arrived(io, kDarkUs);
    while (left && there && io.now() - t0 < kDarkUs) io.nap();
    return left && there;
}

uint32_t opd2515_dpu_aod_shown(void) { return gAodShown; }   // for a look; the functions below ask again under the lock

// The next picture. 0 = shown, 1 = not now (the display is stored for a sleep), -1 = the panel did not take it, -2 = our picture is not shown any more.
int opd2515_dpu_aod_renew(uint32_t address) {
    using namespace opd2515_aod;
    if (!gDsiLock) return -2;
    IOLockLock(gDsiLock);
    int rc = gAodShown != 0u ? -1 : -2;   // -1: the lanes did not come to rest the last time, or the panel is on its way to dark
    if (gAodShown != 0u && gUlpsActive != 0u && !gAodEnding) {
        rc = 1;
        if (!opd2515_dispgate::isClosed(gMdss) && gFlipHold == 0u) {
            AodIo io;
            Picture theirs = {};
            const bool ours = aodTake(&theirs);
            rc = -1;
            if (ours) {
                const Renewed r = renew(io, Picture{address, kPanelStride}, theirs, __atomic_load_n(&gSavedPhyClkLn, __ATOMIC_ACQUIRE), kFrameLimitUs);
                __atomic_store_n(&gUlpsActive, r.rest, __ATOMIC_RELEASE);
                if (!aodFault() && r.sent && r.rest == kLanes) rc = 0;
            }
            aodGive(ours);
        }
    }
    IOLockUnlock(gDsiLock);
    return rc;
}

// The next picture in the middle of a sleep: the boot core alone, interrupts masked. Nobody else can be at the display, and nobody could give back a
// lock. The display comes up from what was stored, sends one frame and goes off again. 0 = shown; else the sleep has to end.
int opd2515_dpu_aod_alone(uint32_t address) {
    using namespace opd2515_aod;
    if (gAodShown == 0u || gAodEnding || !gAodLink || !gDir.live || !gPanelAsleep || gUlpsActive != kLanes) return -2;
    const bool gone = opd2515_dispgate::isClosed(gMdss);
    if (gone) {
        (void)bankBack(true);
        if (opd2515_dispcold_alone(1) != 0) return -3;
    }
    AodIo io;
    io.alone = true;
    const Picture theirs = {io.rd(kPipe[0] + kPipeAddress), io.rd(kPipe[0] + kPipeStride)};
    const Renewed r = renew(io, Picture{address, kPanelStride}, theirs, __atomic_load_n(&gSavedPhyClkLn, __ATOMIC_ACQUIRE), kFrameLimitUs);
    const bool fault = aodFault();
    __atomic_store_n(&gUlpsActive, restAfter(gone, r.rest), __ATOMIC_RELEASE);
    if (r.rest != kLanes) return -4;   // it stays on: its power must not go now
    if (gone && opd2515_dispcold_alone(0) != 0) return -5;
    return !r.sent ? -6 : fault ? -7 : 0;
}

// Our picture goes, the panel sleeps for real. 0 = dark, 1 = it is still lit.
int opd2515_dpu_aod_dark(void) {
    if (gAodShown == 0u) return 0;
    (void)runDsiPanelSleep(true, gPanelResult.epoch, true);
    return gAodShown == 0u ? 0 : 1;
}

bool opd2515_dpu_in_fps_switch_guard(void) {
    const uint64_t until = __atomic_load_n(&gFpsSwitchBlGuardUntil, __ATOMIC_ACQUIRE);
    return opd2515_bl::inFpsSwitchGuard(mach_absolute_time(), until);
}

bool opd2515_dpu_set_fps(uint32_t hz) {
    if (!opd2515_disp::findModeByHz(hz)) return false;
    uint64_t guard = 0ULL;
    nanoseconds_to_absolutetime(opd2515_bl::kFpsSwitchGuardNs, &guard);
    __atomic_store_n(&gFpsSwitchBlGuardUntil, mach_absolute_time() + guard, __ATOMIC_RELEASE);
    if (gProMotionLock) {
        IOLockLock(gProMotionLock);
        gPmCtrl.idleLow = 0u;
        IOLockUnlock(gProMotionLock);
    }
    if (__atomic_load_n(&gFpsCur, __ATOMIC_ACQUIRE) == hz) {
        __atomic_store_n(&gFpsUser, hz, __ATOMIC_RELEASE);
        return true;
    }
    const bool ok = runDsiFpsSwitch(hz, false);
    if (ok) {
        __atomic_store_n(&gFpsSwitchBlGuardUntil, mach_absolute_time() + guard, __ATOMIC_RELEASE);
    }
    return ok;
}

// macOS paces its frames with this: the selected rate, also while a still picture runs at the low one.
uint32_t opd2515_dpu_get_fps(void) {
    uint32_t hz = __atomic_load_n(&gFpsUser, __ATOMIC_ACQUIRE);
    return hz ? hz : 120u;
}

uint32_t opd2515_dpu_get_cur_fps(void) {
    uint32_t hz = __atomic_load_n(&gFpsCur, __ATOMIC_ACQUIRE);
    return hz ? hz : opd2515_dpu_get_fps();
}

void opd2515_dpu_sync_idle_pace(uint32_t fps) {
    if (!gProMotionLock) {
        publishIdlePaceMirrors(fps, fps ? opd2515_dispidle::kPaceAfterDefaultMs : 0u);
        return;
    }
    IOLockLock(gProMotionLock);
    opd2515_dispidle::syncIdlePace(gPmCtrl, fps);
    publishIdlePaceMirrors(gPmCtrl.idlePaceFps, gPmCtrl.idlePaceAfterMs);
    IOLockUnlock(gProMotionLock);
}

uint32_t opd2515_dpu_get_promotion_mode(void) {
    if (!gProMotionLock) return 0u;
    IOLockLock(gProMotionLock);
    const uint32_t mode = gPmCtrl.mode;
    IOLockUnlock(gProMotionLock);
    return mode;
}

bool opd2515_dpu_set_promotion_mode(uint32_t mode) {
    if (!gProMotionLock) return false;
    IOLockLock(gProMotionLock);
    const opd2515_dispidle::ApplyResult ar = opd2515_dispidle::applyPreset(gPmCtrl, mode);
    if (ar.ok) {
        __atomic_store_n(&gIdleRefreshHz, gPmCtrl.idleRefreshHz, __ATOMIC_RELEASE);
        publishIdlePaceMirrors(gPmCtrl.idlePaceFps, gPmCtrl.idlePaceAfterMs);
        if (ar.clearAutoref) arefSet(false);
    }
    IOLockUnlock(gProMotionLock);
    if (ar.ok && ar.launchFpsWorker) {
        launchWorker(kMaskFpsIdle);
    }
    return ar.ok;
}

// s6 tune screen.film, dpu idle film: the low rate is for films too.
void opd2515_dpu_set_film(uint32_t films) {
    if (!gProMotionLock || films > opd2515_dispidle::kFilms60) return;
    IOLockLock(gProMotionLock);
    gPmCtrl.films = films;
    IOLockUnlock(gProMotionLock);
}

void opd2515_dpu_format_promotion_status(char *buf, uint32_t size) {
    if (!buf || size == 0u) return;
    opd2515_dispidle::Controller snap{};
    if (gProMotionLock) {
        IOLockLock(gProMotionLock);
        snap = gPmCtrl;
        IOLockUnlock(gProMotionLock);
    }
    uint32_t arefSlow = 0u, arefSlowCnt = 0u;
    if (gArefLock) {
        const IOInterruptState irq = IOSimpleLockLockDisableInterrupt(gArefLock);
        arefSlow = gAref.slow != 0u ? 1u : 0u;
        arefSlowCnt = gArefSlowCnt;
        IOSimpleLockUnlockEnableInterrupt(gArefLock, irq);
    }
    snprintf(buf, size,
             "mode=%u user_hz=%u panel_hz=%u idle_rate=%u idle_refresh=%u idle_pace=%u idle_after=%u low=%u slow=%u cnt_slow=%u cnt_low=%u cnt_high=%u",
             snap.mode, opd2515_dpu_get_fps(), opd2515_dpu_get_cur_fps(),
             snap.idleRateHz, snap.idleRefreshHz, snap.idlePaceFps, snap.idlePaceAfterMs,
             snap.idleLow, arefSlow, arefSlowCnt, snap.lowCnt, snap.highCnt);
}

// Governor thread, every tick. At most one register write or a worker start.
void opd2515_dpu_idle_tick(uint32_t nowMs, uint32_t inputAgoMs, int off) {
    if (!gProMotionLock) return;
    const uint32_t user = opd2515_dpu_get_fps();
    const uint32_t cur  = __atomic_load_n(&gFpsCur, __ATOMIC_ACQUIRE);
    const bool hwVblank = (__atomic_load_n(&gVblankOptIn, __ATOMIC_ACQUIRE) != 0u);
    IOLockLock(gProMotionLock);
    const opd2515_dispidle::TickAction act = opd2515_dispidle::tickController(
        gPmCtrl, nowMs, gDir.flipCount, inputAgoMs, off != 0 || !gDir.live, user, cur, hwVblank,
        __atomic_load_n(&vt_host_frames_decoded, __ATOMIC_RELAXED));
    if (act.active) {
        arefSet(act.wantSlowAutoref);
    }
    IOLockUnlock(gProMotionLock);
    if (act.launchFpsWorker) {
        launchWorker(kMaskFpsIdle);
    }
}

// The DisplayPort watcher calls this about every 100 ms. Without the governor's thread nobody else would end the slow refresh or the low rate.
static void idleGuard(void) {
    if (!gProMotionLock) return;
    uint32_t arefSlow = 0u;
    if (gArefLock) {
        const IOInterruptState irq = IOSimpleLockLockDisableInterrupt(gArefLock);
        arefSlow = gAref.slow;
        IOSimpleLockUnlockEnableInterrupt(gArefLock, irq);
    }
    const uint32_t cur  = __atomic_load_n(&gFpsCur, __ATOMIC_ACQUIRE);
    const uint32_t user = opd2515_dpu_get_fps();
    if (arefSlow == 0u && cur == user) return;
    bool launch = false;
    IOLockLock(gProMotionLock);
    // Sample clock AFTER taking gProMotionLock so nowMs >= gPmCtrl.lastTickMs (Opd2515DispIdle.h:22-23).
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    const uint32_t nowMs = static_cast<uint32_t>(ns / NSEC_PER_MSEC);
    if (opd2515_dispidle::stale(nowMs, gPmCtrl.lastTickMs)) {
        arefSet(false);
        const bool turn = (gPmCtrl.idleLow != 0u);
        gPmCtrl.idleLow = 0u;
        if (turn) gPmCtrl.highCnt++;
        if (cur != user && (turn || (nowMs - gPmCtrl.lastTryMs) >= 2000u)) {
            gPmCtrl.lastTryMs = nowMs;
            launch = true;
        }
    }
    IOLockUnlock(gProMotionLock);
    if (launch) launchWorker(kMaskFpsIdle);
}

void opd2515_dpu_probe_init(void) {
    if (!gDsiLock) gDsiLock = IOLockAlloc();
    if (!gCb3Lock) gCb3Lock = IOLockAlloc();
    if (!gProMotionLock) gProMotionLock = IOLockAlloc();
    if (!gVblankSpinLock) gVblankSpinLock = IOSimpleLockAlloc();
    if (!gArefLock) gArefLock = IOSimpleLockAlloc();
    unsigned bootHz = 120u;
    if (PE_parse_boot_argn("vsync", &bootHz, sizeof(bootHz)) && opd2515_disp::findModeByHz(bootHz)) {
        __atomic_store_n(&gFpsCur, bootHz, __ATOMIC_RELEASE);
        __atomic_store_n(&gFpsUser, bootHz, __ATOMIC_RELEASE);
    }
    unsigned dispIdle = 0u;   // opd-dispidle=1, as in KeyStoreProbe.cpp: panel at 60 Hz and 10 transfers a second for a still picture
    const bool bootDispIdle = (PE_parse_boot_argn("opd-dispidle", &dispIdle, sizeof(dispIdle)) && dispIdle == 1u);
    if (gProMotionLock) IOLockLock(gProMotionLock);
    opd2515_dispidle::initController(gPmCtrl, bootDispIdle);
    __atomic_store_n(&gIdleRefreshHz, gPmCtrl.idleRefreshHz, __ATOMIC_RELEASE);
    publishIdlePaceMirrors(gPmCtrl.idlePaceFps, gPmCtrl.idlePaceAfterMs);
    if (gProMotionLock) IOLockUnlock(gProMotionLock);
    opd2515_aod_init();
    sm8845_usbcon_register_cmd(opd2515DpuUsbconCmd);
    sm8845_usbcon_register_reset_hook(opd2515_dpu_direct_undo);
    uint32_t level = 0;
    if (PE_parse_boot_argn("dpuprobe", &level, sizeof(level)) && level >= 1) {
        launchWorker(kMaskAll);
    }
}

// ===========================================================================
// DPU 13.0 Second Display Pipeline for DP Alt-Mode (`CTL_1` / `DMA_0` / `LM_4` / `INTF_0`)
// With `dp wide` on, a mode that one mixer cannot carry also takes `DMA_1` / `LM_5` / `MERGE_3D_2` (Opd2515DpWide.h).
// Uses CB3 `kDpoIova = 0x88000000` (2 x 32 MiB halves, zero SMR/S2CR writes).
// ===========================================================================
namespace {

struct DpoState {
    bool                 inited;
    IOLock              *lock;
    IOLock              *flipLock;   // leaf lock: ONLY opd2515_dpout_flip & hwOn=0 transition (strict DAG)
    volatile uint32_t    wantMode;   // 0=off, 1=macOS desktop, 2=RAM 8-bar test pattern
    volatile uint32_t    hwOn;
    volatile uint32_t    killed;
    bool                 plugged;
    uint32_t             activeHalf;
    uint32_t             seq;
    uint32_t             failedSeq;
    uint32_t             failedWant;
    uint32_t             underCnt;
    uint32_t             mixers;     // 1, or 2 joined for a mode one cannot carry (Opd2515DpWide.h)
    uint32_t             wideStarts, notCut;
    uint32_t             lastFrame;
    uint32_t             directFlips;
    uint32_t             directFaults;
    uint32_t             lastIova;
    uint32_t             lastStride;
    uint32_t             lastDstX, lastDstY, lastDstW, lastDstH;
    uint32_t             jn;
    uint32_t             jo[kDpoJournalCap];
    uint32_t             jv[kDpoJournalCap];
    IOBufferMemoryDescriptor *testBuf;
    IOMemoryMap         *testMap;
    uint64_t            *pages;      // kDpoPagesMax entries (allocated lazily on start)
    Opd2515DpLink        curLink;
    Opd2515DpLink        newLink;
    void                *dispCtx;
    opd2515_dpo_prep_t   dispPrep;
    opd2515_dpo_plug_t   dispPlug;
};

static DpoState gDpo = {};

__attribute__((noinline))
uint32_t dpoMapHalf(uint32_t half, const uint64_t *pages, uint32_t count) {
    if (!gDir.live || half > 1u || count > kDpoPagesMax) return 0u;
    if (gCb3Lock) IOLockLock(gCb3Lock);
    uint64_t *l3 = ptPage(3u + kSlotL3Count + kDpoDirL3Count) + static_cast<size_t>(half) * kDpoPagesMax;
    for (uint32_t i = 0u; i < kDpoPagesMax; ++i) {
        l3[i] = (pages && i < count) ? pteLeafRo(pages[i]) : 0ULL;
    }
    cleanDcacheRange(l3, static_cast<size_t>(kDpoPagesMax) * sizeof(uint64_t));
    cbTlbAll();
    if (gCb3Lock) IOLockUnlock(gCb3Lock);
    return kDpoIova + half * kDpoHalfBytes;
}

__attribute__((noinline))
void dpoJournalWrite(uint32_t off, uint32_t val) {
    const uint32_t was = mmioRd32(gDir.mdss, off);
    uint32_t i = 0u;
    for (; i < gDpo.jn && gDpo.jo[i] != off; ++i) {}
    if (i == gDpo.jn) {
        if (gDpo.jn >= kDpoJournalCap) {
            sm8845_usbcon_printf("[dpout] journal full at +0x%05x\r\n", off);
            return;
        }
        gDpo.jo[i] = off;
        gDpo.jv[i] = was;
        gDpo.jn++;
    }
    mmioWr32(gDir.mdss, off, val);
}

// The display registers for the sequences in Opd2515DpWide.h.
struct DpoIo {
    uint32_t rd(uint32_t off) const { return mmioRd32(gDir.mdss, off); }
    void wr(uint32_t off, uint32_t val) const { dpoJournalWrite(off, val); }
    void raw(uint32_t off, uint32_t val) const { mmioWr32(gDir.mdss, off, val); }
};

__attribute__((noinline))
void dpoUndoJournal(bool quiet) {
    const uint32_t n = gDpo.jn;
    for (uint32_t i = gDpo.jn; i-- > 0u; ) {
        mmioWr32(gDir.mdss, gDpo.jo[i], gDpo.jv[i]);
    }
    gDpo.jn = 0u;
    DpoIo io;
    opd2515_dpwide::commit(io, gDpo.mixers == 2u ? 2u : 1u);
    if (!quiet) {
        sm8845_usbcon_printf("[dpout] undo: %u regs restored, CTL_1 flushed\r\n", n);
    }
}

__attribute__((noinline))
bool dpoCheckBusy(uint32_t mixers) {
    for (uint32_t c = 0u; c < 6u; ++c) {
        const uint32_t b     = 0x20000u + c * 0x1000u;
        const uint32_t intf  = mmioRd32(gDir.mdss, b + 0xf4u);
        const uint32_t layer = mmioRd32(gDir.mdss, b + 0x130u);
        const uint32_t pipe  = mmioRd32(gDir.mdss, b + 0x12cu);
        const uint32_t fetch = mmioRd32(gDir.mdss, b + 0xfcu);
        const uint32_t merge = (mixers == 2u) ? mmioRd32(gDir.mdss, b + 0xe4u) : 0u;
        if (opd2515_dpwide::controllerBusy(c, intf, layer, pipe, fetch, merge, mixers)) {
            sm8845_usbcon_printf("[dpout] REFUSED: CTL%u busy (intf=0x%x layer=0x%x pipe=0x%x fetch=0x%x)\r\n",
                                 c, intf, layer, pipe, fetch);
            return true;
        }
    }
    if (mmioRd32(gDir.mdss, kDpoIntf0Off) & 1u) {
        sm8845_usbcon_printf("[dpout] REFUSED: INTF_0 already enabled\r\n");
        return true;
    }
    return false;
}

__attribute__((noinline))
void dpoFreeTestBuf() {
    if (gDpo.testMap) { gDpo.testMap->release(); gDpo.testMap = nullptr; }
    if (gDpo.testBuf) { gDpo.testBuf->release(); gDpo.testBuf = nullptr; }
    if (gDir.live) (void)dpoMapHalf(0u, nullptr, 0u);
}

__attribute__((noinline))
uint32_t dpoBuildColorBars(uint32_t w, uint32_t h) {
    static constexpr uint32_t kBars[8] = {
        0xffffffffu, 0xffffff00u, 0xff00ffffu, 0xff00ff00u,
        0xffff00ffu, 0xffff0000u, 0xff0000ffu, 0xff000000u,
    };
    dpoFreeTestBuf();
    const uint64_t bytes = static_cast<uint64_t>(w) * static_cast<uint64_t>(h) * 4ULL;
    if (bytes == 0ULL || bytes > kDpoHalfBytes || !gDpo.pages) return 0u;
    gDpo.testBuf = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut, static_cast<vm_size_t>(bytes), PAGE_SIZE);
    if (!gDpo.testBuf) return 0u;
    gDpo.testMap = gDpo.testBuf->map();
    if (!gDpo.testMap || !gDpo.testMap->getVirtualAddress() || gDpo.testMap->getLength() < bytes) {
        dpoFreeTestBuf();
        return 0u;
    }
    uint32_t *px = reinterpret_cast<uint32_t *>(gDpo.testMap->getVirtualAddress());
    for (uint32_t y = 0u; y < h; ++y) {
        for (uint32_t x = 0u; x < w; ++x) {
            const uint32_t g = (w > 1u) ? (x * 255u / (w - 1u)) : 0u;
            px[static_cast<uint64_t>(y) * w + x] =
                (x < 8u || y < 8u || x >= w - 8u || y >= h - 8u) ? 0xffffffffu
                : (y < (h * 3u) / 4u) ? kBars[(x * 8u) / w]
                : (0xff000000u | (g << 16) | (g << 8) | g);
        }
    }
    cleanDcacheRange(px, static_cast<size_t>(bytes));
    uint32_t n = 0u;
    for (IOByteCount off = 0u; off < bytes; ) {
        IOByteCount segLen = 0u;
        const addr64_t pa = gDpo.testMap->getPhysicalSegment(off, &segLen, kIOMemoryMapperNone);
        if (!pa || (pa & 0xfffu) || !segLen) { dpoFreeTestBuf(); return 0u; }
        for (IOByteCount at = 0u; at < segLen && off + at < bytes; at += 4096u) {
            if (n >= kDpoPagesMax) { dpoFreeTestBuf(); return 0u; }
            gDpo.pages[n++] = pa + at;
        }
        off += segLen;
    }
    return n;
}

__attribute__((noinline))
bool dpoStartPipeLocked(uint32_t half, uint32_t pageCount) {
    if (!gDir.live || !gDir.mdss || !gDpo.pages) {
        sm8845_usbcon_printf("[dpout] REFUSED: CB3 direct scanout not live\r\n");
        return false;
    }
    const Opd2515DpMode &m = gDpo.curLink.modes[gDpo.curLink.chosen];
    const uint32_t w = m.hdisplay, h = m.vdisplay;
    const uint32_t mixers = (gDpo.curLink.mixers == 2u) ? 2u : 1u;
    if (w == 0u || h == 0u || w > opd2515_dpwide::kMixerWidth * mixers || m.interlaced ||
        static_cast<uint64_t>(w) * h * 4ULL > kDpoHalfBytes ||
        pageCount < (static_cast<uint64_t>(w) * h * 4ULL) / 4096ULL) {
        sm8845_usbcon_printf("[dpout] REFUSED: invalid mode %ux%u pages=%u\r\n", w, h, pageCount);
        return false;
    }
    if (dpoCheckBusy(mixers)) return false;

    const uint32_t iova = dpoMapHalf(half, gDpo.pages, pageCount);
    if (iova == 0u) return false;

    const opd2515_dp::DpoIntfTiming t = opd2515_dp::computeDpoIntfTiming(
        m.hdisplay, m.hfp, m.hsync, m.hbp,
        m.vdisplay, m.vfp, m.vsync, m.vbp,
        m.hsyncNeg, m.vsyncNeg, gDpo.curLink.wideBus != 0u);

    // Pipe(s), mixer(s), INTF_0 timing engine (still disabled), CTL_1; then flush, enable INTF_0 and switch DP off its test picture.
    const uint32_t c1 = kDpoCtl1Off, in = kDpoIntf0Off;
    DpoIo io;
    gDpo.mixers = mixers;
    if (mixers == 2u) gDpo.wideStarts++;
    if (!opd2515_dpwide::setScreen(io, mixers, w, h, iova, t)) return false;
    opd2515_dpwide::commit(io, mixers);

    const uint32_t f0 = mmioRd32(gDir.mdss, in + 0xacu);
    mmioWr32(gDir.mdss, kDpoTopClear, kDpoUnderBit);
    mmioWr32(gDir.mdss, in, 1u);
    __atomic_store_n(&gDpo.hwOn, 1u, __ATOMIC_RELEASE);
    gDpo.activeHalf = half;

    opd2515_dp_stream(true);

    uint32_t ms = 0u;
    for (; ms < 100u && (mmioRd32(gDir.mdss, c1 + 0x018u) & opd2515_dpwide::kFlushAll[mixers]); ++ms) {
        IOSleep(1);
    }
    const uint32_t f1  = mmioRd32(gDir.mdss, in + 0xacu);
    const uint32_t fsr = (gDir.smmu && gDir.cbOff) ? mmioRd32(gDir.smmu, gDir.cbOff + 0x58u) : 0u;
    gDpo.lastFrame = f1;
    sm8845_usbcon_printf("[dpout] START %ux%u@%u half=%u iova=0x%08x flush=0x%08x(%ums) fr=%u->%u top=0x%08x cb3_fsr=0x%08x\r\n",
                         w, h, (m.vrefreshMhz + 500u) / 1000u, half, iova,
                         mmioRd32(gDir.mdss, c1 + 0x018u), ms, f0, f1,
                         mmioRd32(gDir.mdss, kDpoTopStatus), fsr);
    if (mixers == 2u || gDpo.curLink.wideBus) {
        sm8845_usbcon_printf("[dpout] wide: mixers=%u bus=%u\r\n", mixers, gDpo.curLink.wideBus);
    }
    return true;
}

__attribute__((noinline))
bool dpoFlipHalfLocked(uint32_t half, uint32_t pageCount) {
    if (!gDir.live || !gDir.mdss || !gDpo.pages) return false;
    const uint32_t iova = dpoMapHalf(half, gDpo.pages, pageCount);
    if (iova == 0u) return false;
    const Opd2515DpMode &m = gDpo.curLink.modes[gDpo.curLink.chosen];
    const uint32_t w = m.hdisplay, h = m.vdisplay;
    const uint32_t mixers = (gDpo.mixers == 2u) ? 2u : 1u;
    const uint32_t dmaBit = opd2515_dpwide::kFlushPipe[mixers];
    const opd2515_dpwide::Rect all = { 0u, 0u, w, h };
    opd2515_dpwide::Part part[2] = {};
    if (!opd2515_dpwide::cutPicture(all, all, mixers, part)) return false;
    DpoIo io;
    if (gDpo.flipLock) IOLockLock(gDpo.flipLock);
    opd2515_dpwide::showPicture(io, mixers, part, iova, w * 4u);
    if (gDpo.flipLock) IOLockUnlock(gDpo.flipLock);
    uint32_t ms = 0u;
    for (; ms < 100u && (mmioRd32(gDir.mdss, kDpoCtl1Off + 0x018u) & dmaBit); ++ms) {
        IOSleep(1);
    }
    gDpo.activeHalf = half;
    sm8845_usbcon_printf("[dpout] flip half=%u iova=0x%08x (%s in %ums)\r\n",
                         half, iova, (mmioRd32(gDir.mdss, kDpoCtl1Off + 0x018u) & dmaBit) ? "pending" : "latched", ms);
    return true;
}

__attribute__((noinline))
void dpoOffLocked(bool quiet) {
    if (__atomic_load_n(&gDpo.hwOn, __ATOMIC_ACQUIRE) == 0u) return;
    if (!quiet && gDpo.flipLock) IOLockLock(gDpo.flipLock);
    __atomic_store_n(&gDpo.hwOn, 0u, __ATOMIC_RELEASE);
    if (!quiet && gDpo.flipLock) IOLockUnlock(gDpo.flipLock);
    if (!gDir.mdss) return;
    if (!quiet) opd2515_dp_stream(false);
    const uint32_t f0 = mmioRd32(gDir.mdss, kDpoIntf0Off + 0xacu);
    mmioWr32(gDir.mdss, kDpoIntf0Off, 0u);
    for (uint32_t i = 0u; i < 60u && mmioRd32(gDir.mdss, kDpoIntf0Off + 0xacu) == f0; ++i) {
        IODelay(1000);
    }
    dpoUndoJournal(quiet);
    IODelay(2000); // let any final DMA_0 / DMA_1 AXI bursts drain before clearing CB3 PTEs
    if (gDir.live) {
        for (uint32_t s = 0u; s < kDpoDirSlots; ++s) {
            (void)opd2515_dpout_map_slot(s, nullptr, 0u);
        }
        (void)dpoMapHalf(0u, nullptr, 0u);
        (void)dpoMapHalf(1u, nullptr, 0u);
    }
}

__attribute__((noinline))
bool dpoActivateDesktopLocked(bool startPipe) {
    if (!gDpo.dispPrep || !gDpo.dispPlug || !gDpo.pages) return false;
    uint32_t count = 0u;
    if (gDpo.dispPrep(gDpo.dispCtx, &gDpo.curLink, gDpo.pages, kDpoPagesMax, &count) != 0 || count == 0u) {
        sm8845_usbcon_printf("[dpout] second display prep refused mode %u\r\n", gDpo.curLink.chosen);
        return false;
    }
    const bool ok = startPipe ? dpoStartPipeLocked(1u, count) : dpoFlipHalfLocked(1u, count);
    if (!ok) return false;
    gDpo.dispPlug(gDpo.dispCtx, 1);
    gDpo.plugged = true;
    sm8845_usbcon_printf("[dpout] macOS second display hot-plug 1\r\n");
    return true;
}

void dpoWatchThread(void *, wait_result_t) {
    for (;;) {
        const uint32_t quietMs = opd2515_quiet_delay_ms(16u);
        IOSleep(quietMs != 0u ? quietMs : 100u);
        idleGuard();
        const bool haveLink = opd2515_dp_get_link(&gDpo.newLink);
        const uint32_t want = __atomic_load_n(&gDpo.wantMode, __ATOMIC_ACQUIRE);
        const bool linkValid = haveLink && gDpo.newLink.up && gDpo.newLink.nModes > 0u &&
                               gDpo.newLink.nModes <= OPD2515_DP_LINK_MODES &&
                               gDpo.newLink.chosen < gDpo.newLink.nModes;

        IOLockLock(gDpo.lock);
        if (__atomic_load_n(&gDpo.killed, __ATOMIC_ACQUIRE) != 0u) {
            const bool wasPlugged = gDpo.plugged;
            if (wasPlugged && gDpo.dispPlug) { gDpo.dispPlug(gDpo.dispCtx, 0); gDpo.plugged = false; }
            dpoOffLocked(false);
            if (wasPlugged && gDpo.dispPlug) { gDpo.dispPlug(gDpo.dispCtx, -1); }
            dpoFreeTestBuf();
            IOLockUnlock(gDpo.lock);
            thread_terminate(current_thread());
            return;
        }

        const bool hw = (__atomic_load_n(&gDpo.hwOn, __ATOMIC_ACQUIRE) != 0u);
        if (hw && (want == 0u || !linkValid || gDpo.newLink.seq != gDpo.seq || !gDir.live)) {
            const bool wasPlugged = gDpo.plugged;
            if (wasPlugged && gDpo.dispPlug) { gDpo.dispPlug(gDpo.dispCtx, 0); gDpo.plugged = false; }
            dpoOffLocked(false);
            if (wasPlugged && gDpo.dispPlug) { gDpo.dispPlug(gDpo.dispCtx, -1); }
            dpoFreeTestBuf();
        }

        const bool hwAfter = (__atomic_load_n(&gDpo.hwOn, __ATOMIC_ACQUIRE) != 0u);
        if (want != 0u && linkValid && gDir.live) {
            if (!hwAfter && (gDpo.newLink.seq != gDpo.failedSeq || want != gDpo.failedWant)) {
                memcpy(&gDpo.curLink, &gDpo.newLink, sizeof(gDpo.curLink));
                gDpo.seq = gDpo.curLink.seq;
                bool ok = false;
                if (want == 2u) {
                    const Opd2515DpMode &m = gDpo.curLink.modes[gDpo.curLink.chosen];
                    const uint32_t n = dpoBuildColorBars(m.hdisplay, m.vdisplay);
                    ok = (n > 0u) && dpoStartPipeLocked(0u, n);
                } else if (want == 1u && gDpo.dispPrep) {
                    ok = dpoActivateDesktopLocked(true);
                }
                if (!ok && (want == 2u || gDpo.dispPrep != nullptr)) {
                    dpoFreeTestBuf();
                    gDpo.failedSeq = gDpo.seq;
                    gDpo.failedWant = want;
                }
            } else if (hwAfter && want == 1u && gDpo.activeHalf == 0u && gDpo.dispPrep) {
                // Seamless upgrade from S2b RAM color bars -> S3 macOS dual display
                if (dpoActivateDesktopLocked(false)) {
                    dpoFreeTestBuf();
                } else {
                    gDpo.failedSeq = gDpo.seq;
                    gDpo.failedWant = want;
                }
            } else if (hwAfter && want == 2u && gDpo.activeHalf == 1u) {
                // Downgrade from S3 macOS dual display -> S2b RAM color bars
                const bool wasPlugged = gDpo.plugged;
                if (wasPlugged && gDpo.dispPlug) { gDpo.dispPlug(gDpo.dispCtx, 0); gDpo.plugged = false; }
                const Opd2515DpMode &m = gDpo.curLink.modes[gDpo.curLink.chosen];
                const uint32_t n = dpoBuildColorBars(m.hdisplay, m.vdisplay);
                if (n > 0u) (void)dpoFlipHalfLocked(0u, n);
                if (gDir.live) {
                    for (uint32_t s = 0u; s < kDpoDirSlots; ++s) {
                        (void)opd2515_dpout_map_slot(s, nullptr, 0u);
                    }
                }
                if (wasPlugged && gDpo.dispPlug) { gDpo.dispPlug(gDpo.dispCtx, -1); }
            }
        }

        // Clear any INTF_0 underrun status bit while running
        if (__atomic_load_n(&gDpo.hwOn, __ATOMIC_ACQUIRE) != 0u && gDir.mdss) {
            const uint32_t top = mmioRd32(gDir.mdss, kDpoTopStatus);
            if (top & kDpoUnderBit) {
                mmioWr32(gDir.mdss, kDpoTopClear, kDpoUnderBit);
                gDpo.underCnt++;
            }
        }
        IOLockUnlock(gDpo.lock);
    }
}

} // namespace

void dpoEmergencyKill(bool quiet) {
    if (!gDpo.inited) return;
    __atomic_store_n(&gDpo.killed, 1u, __ATOMIC_RELEASE);
    if (__atomic_load_n(&gDpo.hwOn, __ATOMIC_ACQUIRE) != 0u && gDir.mdss) {
        dpoOffLocked(quiet);
    }
}

void dpoPrintStatus(void) {
    if (!gDpo.inited) {
        sm8845_usbcon_printf("\r\n[dpout] not started\r\n");
        return;
    }
    const uint32_t hw = __atomic_load_n(&gDpo.hwOn, __ATOMIC_ACQUIRE);
    const uint32_t fr = (hw && gDir.mdss) ? mmioRd32(gDir.mdss, kDpoIntf0Off + 0xacu) : 0u;
    const uint32_t ln = (hw && gDir.mdss) ? mmioRd32(gDir.mdss, kDpoIntf0Off + 0xb0u) : 0u;
    const uint32_t fl = (hw && gDir.mdss) ? mmioRd32(gDir.mdss, kDpoCtl1Off + 0x018u) : 0u;
    const uint32_t fsr = (gDir.smmu && gDir.cbOff) ? mmioRd32(gDir.smmu, gDir.cbOff + 0x58u) : 0u;
    sm8845_usbcon_printf(
        "\r\n[dpout] want=%u hw=%u plugged=%u half=%u seq=%u fr=%u ln=%u ctl1_fl=0x%08x under=%u cb3_fsr=0x%08x reg=%u\r\n"
        "[dpout] direct: flips=%u faults=%u lastIova=0x%08x stride=%u dst=%ux%u@(%u,%u)\r\n",
        __atomic_load_n(&gDpo.wantMode, __ATOMIC_ACQUIRE), hw, gDpo.plugged ? 1u : 0u,
        gDpo.activeHalf, gDpo.seq, fr, ln, fl, gDpo.underCnt, fsr, gDpo.dispPrep ? 1u : 0u,
        gDpo.directFlips, gDpo.directFaults, gDpo.lastIova, gDpo.lastStride,
        gDpo.lastDstW, gDpo.lastDstH, gDpo.lastDstX, gDpo.lastDstY);
    sm8845_usbcon_printf("[dpout] wide: mixers=%u bus=%u starts=%u notcut=%u dry=%u\r\n",
                         hw ? gDpo.mixers : 0u, hw ? gDpo.curLink.wideBus : 0u, gDpo.wideStarts, gDpo.notCut,
                         (hw && gDir.mdss) ? mmioRd32(gDir.mdss, kDpoIntf0Off + kDpoUnderrunCount) : 0u);
}

uint32_t opd2515_dpout_max_width(void) {
    return opd2515_dp_get_wide() != 0u ? opd2515_dpwide::kMaxWidth : opd2515_dpwide::kMixerWidth;
}

void opd2515_dpout_start(void) {
    if (gDpo.inited) return;
    gDpo.lock = IOLockAlloc();
    gDpo.flipLock = IOLockAlloc();
    gDpo.pages = static_cast<uint64_t *>(IOMallocData(static_cast<size_t>(kDpoPagesMax) * sizeof(uint64_t)));
    if (!gDpo.lock || !gDpo.flipLock || !gDpo.pages) return;
    gDpo.inited = true;
    thread_t th = nullptr;
    if (kernel_thread_start(dpoWatchThread, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    }
}

uint32_t opd2515_dpout_map_slot(unsigned slot, const uint64_t *pages, unsigned count) {
    if (!gDir.live || slot >= kDpoDirSlots || count > kDpoPagesMax) {
        return 0u;
    }
    if (gCb3Lock) IOLockLock(gCb3Lock);
    uint64_t *l3 = ptPage(3u + kSlotL3Count + slot * (kSlotBytes >> 21));
    for (uint32_t i = 0u; i < kDpoPagesMax; ++i) {
        l3[i] = (pages && i < count) ? pteLeafRo(pages[i]) : 0ULL;
    }
    cleanDcacheRange(l3, static_cast<size_t>(kDpoPagesMax) * sizeof(uint64_t));
    cbTlbAll();
    if (gCb3Lock) IOLockUnlock(gCb3Lock);
    return (pages && count > 0u) ? (kDpoDirBase + slot * kSlotBytes) : 0u;
}

bool opd2515_dpout_flip(uint32_t iova, uint32_t stride,
                        uint32_t srcX, uint32_t srcY, uint32_t srcW, uint32_t srcH,
                        uint32_t dstX, uint32_t dstY, uint32_t dstW, uint32_t dstH) {
    if (!gDpo.inited || !gDir.live || !gDir.mdss) return false;
    if (stride == 0u || stride > 0xffffu || srcW == 0u || srcH == 0u || dstW == 0u || dstH == 0u) return false;
    if (gDpo.flipLock) IOLockLock(gDpo.flipLock);
    if (__atomic_load_n(&gDpo.hwOn, __ATOMIC_ACQUIRE) == 0u) {
        if (gDpo.flipLock) IOLockUnlock(gDpo.flipLock);
        return false;
    }
    const uint32_t fsr = (gDir.smmu && gDir.cbOff) ? mmioRd32(gDir.smmu, gDir.cbOff + 0x58u) : 0u;
    if (fsr & kFsrFault) {
        gDpo.directFaults++;
        const uint32_t farHi = mmioRd32(gDir.smmu, gDir.cbOff + 0x64u);
        const uint32_t farLo = mmioRd32(gDir.smmu, gDir.cbOff + 0x60u);
        if (gDpo.flipLock) IOLockUnlock(gDpo.flipLock);
        sm8845_usbcon_printf("[dpout] DIRECT FAULT on flip #%u: CB%u FSR=0x%08x FAR=0x%08x%08x\r\n",
                             gDpo.directFlips, gDir.bank, fsr, farHi, farLo);
        return false;
    }
    const uint32_t mixers = (gDpo.mixers == 2u) ? 2u : 1u;
    opd2515_dpwide::Part part[2] = {};
    if (!opd2515_dpwide::cutPicture({ srcX, srcY, srcW, srcH }, { dstX, dstY, dstW, dstH }, mixers, part)) {
        gDpo.notCut++;      // two pipes do not scale, and share no strip this narrow
        if (gDpo.flipLock) IOLockUnlock(gDpo.flipLock);
        return false;
    }
    DpoIo io;
    opd2515_dpwide::showPicture(io, mixers, part, iova, stride);
    gDpo.directFlips++;
    gDpo.lastIova   = iova;
    gDpo.lastStride = stride;
    gDpo.lastDstX   = dstX;
    gDpo.lastDstY   = dstY;
    gDpo.lastDstW   = dstW;
    gDpo.lastDstH   = dstH;
    if (gDpo.flipLock) IOLockUnlock(gDpo.flipLock);
    return true;
}

bool opd2515_dpout_flushed(void) {
    if (!gDpo.inited || !gDir.live || !gDir.mdss ||
        __atomic_load_n(&gDpo.hwOn, __ATOMIC_ACQUIRE) == 0u) {
        return true;
    }
    return (mmioRd32(gDir.mdss, kDpoCtl1Off + 0x018u) & opd2515_dpwide::kFlushPipe[gDpo.mixers == 2u ? 2u : 1u]) == 0u;
}

uint32_t opd2515_dpout_boot_iova(void) {
    return kDpoIova + kDpoHalfBytes;
}

int opd2515_dpout_register(void *ctx, opd2515_dpo_prep_t prep, opd2515_dpo_plug_t plug) {
    if (!gDpo.inited) opd2515_dpout_start();
    if (!gDpo.inited || !gDpo.lock) return -1;
    IOLockLock(gDpo.lock);
    gDpo.dispCtx  = ctx;
    gDpo.dispPrep = prep;
    gDpo.dispPlug = plug;
    IOLockUnlock(gDpo.lock);
    return 0;
}

int opd2515_dpout_set_mode(uint32_t index) {
    return opd2515_dp_set_mode(index);
}

void opd2515_dpout_set_want(uint32_t wantMode) {
    if (wantMode > 2u) wantMode = 0u;
    if (wantMode != 0u && !gDpo.inited) opd2515_dpout_start();
    __atomic_store_n(&gDpo.wantMode, wantMode, __ATOMIC_RELEASE);
}

int opd2515_dpout_is_hw_on(void) {
    return (__atomic_load_n(&gDpo.hwOn, __ATOMIC_ACQUIRE) != 0u) ? 1 : 0;
}

// Nothing uses the display hardware for an external screen: no stream, no link, nobody inside the code that ends one.
static bool externalIdle(void) {
    if (!opd2515_dp_rest() || opd2515_dpout_is_hw_on()) return false;
    if (!gDpo.lock) return true;
    IOLockLock(gDpo.lock);   // the end of a stream is announced before its last accesses
    const bool idle = opd2515_dpout_is_hw_on() == 0;
    IOLockUnlock(gDpo.lock);
    return idle;
}

} // extern "C"
