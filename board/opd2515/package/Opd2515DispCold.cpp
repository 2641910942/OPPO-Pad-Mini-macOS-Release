// SPDX-License-Identifier: BSD-2-Clause-Patent
// The display controller (MDSS / DPU 13.0), its clock controller and the DSI link to the panel, kept over a sleep in which their power
// rail (MMCX) is off. Before the sleep the configuration words are read; after it the clocks, the PHY and its PLL, the DSI host and the
// DPU get them back, and one frame is sent. Values are the boot chain's and this driver's own, never computed here.
//
// Order and register meaning: yzddmr6/onepluspad-2pro-macos Sm8750Dpu/DpuCold.h (BSD-2-Clause-Patent) for the SM8750's video mode pair;
// here one DSI link in command mode. Clock offsets: the published dispcc-canoe.c ("qcom,alor-dispcc"). Block offsets: the device tree.
//
// Every load and store is a plain ldr/str (the hypervisor emulates part of this window and accepts no other form).
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
int opd2515_dispcold_save(void);                  // 0 = stored; the panel is asleep and its lanes rest. -4 = refused and half off
int opd2515_dispcold_restore(void);               // 1 = rebuilt, 0 = nothing was lost, negative = failed
int opd2515_dispcold_line(char *out, size_t cap);
}

namespace {

constexpr uint64_t kPhys = 0x09800000ULL;
constexpr uint32_t kSpan = 0x003b5000u;
constexpr uint32_t kDsi = 0x2c0000u, kPhy = 0x2c1000u, kPll = 0x2c1500u, kCc = 0x3a2000u, kVbif = 0x316000u, kTop = 0x1000u, kCtl0 = 0x20000u,
                   kIntf1 = 0x18f000u;

// Only words a published driver knows (dispcc-canoe.c; Linux dpu_13_0_kaanapali.h and dpu_hw_catalog.c, +0x1000 here): the gaps between
// the blocks answer to nobody, and a read of one restarts the tablet.
enum Kind : uint8_t { kCc_, kPhy_, kPll_, kDsi_, kMdss_, kVbif_, kTop_, kUidle_, kPlain_, kIntf_, kCtl_ };
struct Block { const char *name; uint32_t off; uint16_t words; Kind kind; };
constexpr Block kBlocks[] = {
    {"pll0", kCc, 13, kCc_}, {"pll1", kCc + 0x1000u, 13, kCc_},
    {"cc", kCc + 0x8004u, 1, kCc_}, {"cc", kCc + 0x8010u, 1, kCc_}, {"cc", kCc + 0x8020u, 1, kCc_}, {"cc", kCc + 0x8030u, 1, kCc_},
    {"cc", kCc + 0x8040u, 3, kCc_}, {"cc", kCc + 0x8054u, 1, kCc_}, {"cc", kCc + 0x80c0u, 4, kCc_}, {"cc", kCc + 0x80d4u, 5, kCc_},
    {"cc", kCc + 0x8104u, 5, kCc_}, {"cc", kCc + 0x811cu, 5, kCc_}, {"cc", kCc + 0x8164u, 5, kCc_}, {"cc", kCc + 0x817cu, 5, kCc_},
    {"cc", kCc + 0x8194u, 5, kCc_}, {"cc", kCc + 0x81acu, 1, kCc_}, {"cc", kCc + 0x81ccu, 5, kCc_}, {"cc", kCc + 0x8374u, 1, kCc_},
    {"cc", kCc + 0x8378u, 5, kCc_}, {"gdsc", kCc + 0x9000u, 2, kCc_}, {"cc", kCc + 0xa004u, 1, kCc_}, {"cc", kCc + 0xa014u, 1, kCc_},
    {"cc", kCc + 0xa024u, 2, kCc_}, {"gdsc2", kCc + 0xb000u, 2, kCc_}, {"cc", kCc + 0xc004u, 3, kCc_}, {"cc", kCc + 0xe05cu, 3, kCc_},
    {"cc", kCc + 0xf000u, 1, kCc_},
    {"phy", kPhy, 0x200 / 4, kPhy_}, {"lanes", kPhy + 0x200u, 0x280 / 4, kPhy_}, {"phypll", kPll, 0x280 / 4, kPll_}, {"dsi", kDsi, 0x3a0 / 4, kDsi_},
    {"mdss", 0x144u, 1, kMdss_}, {"mdss", 0x150u, 2, kMdss_}, {"vbif", kVbif, 0x600 / 4, kVbif_}, {"top", kTop, 0x490 / 4, kTop_},
    {"uidle", 0x6000u, 0x80 / 4, kUidle_},
    {"vig0", 0x2c000u, 0x84 / 4, kPlain_}, {"vig0r", 0x2d000u, 0x180 / 4, kPlain_}, {"vig0c", 0x2d800u, 0x100 / 4, kPlain_}, {"vig0s", 0x2e000u, 0xec / 4, kPlain_},
    {"vig1", 0x35000u, 0x84 / 4, kPlain_}, {"vig1r", 0x36000u, 0x180 / 4, kPlain_}, {"vig1c", 0x36800u, 0x100 / 4, kPlain_}, {"vig1s", 0x37000u, 0xec / 4, kPlain_},
    {"lm0", 0x104000u, 0x400 / 4, kPlain_}, {"lm1", 0x10c000u, 0x400 / 4, kPlain_}, {"dspp0", 0x106000u, 0x1800 / 4, kPlain_}, {"dspp1", 0x10e000u, 0x1800 / 4, kPlain_},
    {"pp0", 0x109000u, 16, kPlain_}, {"pp0d", 0x1090a0u, 4, kPlain_}, {"pp0t", 0x1090c0u, 16, kPlain_},
    {"pp1", 0x111000u, 16, kPlain_}, {"pp1d", 0x1110a0u, 4, kPlain_}, {"pp1t", 0x1110c0u, 16, kPlain_},
    {"merge", 0x164000u, 7, kPlain_}, {"dsc", 0x182000u, 2, kPlain_}, {"dsce0", 0x182100u, 64, kPlain_}, {"dsce1", 0x182200u, 64, kPlain_},
    {"dscc0", 0x182f00u, 9, kPlain_}, {"dscc1", 0x182f80u, 9, kPlain_}, {"intf", kIntf1, 0x4bc / 4, kIntf_}, {"ctl", kCtl0, 0x400 / 4, kCtl_}};

constexpr uint32_t totalWords() { uint32_t n = 0; for (const Block &b : kBlocks) n += b.words; return n; }
constexpr uint32_t kTotal = totalWords();

IOLock *gLock;
IOMemoryMap *gMap;
volatile uint8_t *gVa, *gGcc;
uint32_t *gSnap;
uint32_t gPending;   // switched off in order: every register behind the domains is out of reach
uint32_t gHoldPads;   // the panel still shows something: its lanes keep their level while the PHY is off
uint32_t gHave, gSaves, gRebuilds, gFails, gLastUs, gStores;
const char *gStep = "", *gFailed = "";

__attribute__((noinline)) uint32_t rd(uint32_t off) {
    uint32_t v;
    volatile uint8_t *p = gVa + off;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(p) : "memory");
    return v;
}
__attribute__((noinline)) void wr(uint32_t off, uint32_t v) {
    volatile uint8_t *p = gVa + off;
    ++gStores;
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" : : "r"(v), "r"(p) : "memory");
}

bool ready(void) {
    if (!gLock) gLock = IOLockAlloc();
    if (!gMap) {
        IODeviceMemory *mem = IODeviceMemory::withRange(kPhys, kSpan);
        if (mem) { gMap = mem->map(kIOMapInhibitCache); mem->release(); }
        if (gMap) gVa = reinterpret_cast<volatile uint8_t *>(gMap->getVirtualAddress());
    }
    if (!gGcc) {
        static IOMemoryMap *map;
        IODeviceMemory *mem = IODeviceMemory::withRange(0x00127000ULL, 0x1000u);
        if (mem) { map = mem->map(kIOMapInhibitCache); mem->release(); }
        if (map) gGcc = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
    }
    if (!gSnap) gSnap = static_cast<uint32_t *>(IOMallocZeroData(kTotal * 4u));
    return gLock && gVa && gSnap;
}

// The stored word of an offset, 0 when it is in no block.
uint32_t *slot(uint32_t off) {
    uint32_t *s = gSnap;
    for (const Block &b : kBlocks) {
        if (off >= b.off && off < b.off + 4u * b.words) return s + (off - b.off) / 4u;
        s += b.words;
    }
    return nullptr;
}
uint32_t was(uint32_t off) {
    const uint32_t *s = slot(off);
    return s ? *s : 0u;
}

uint32_t gAlone;   // one core, interrupts masked: nothing may wait for the kernel's clock or for another thread
void delayUs(uint32_t us) {
    if (!gAlone) { IODelay(us); return; }
    uint64_t t0 = 0, t = 0;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(t0));
    do { __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(t)); } while ((t - t0) * 10u < us * 192ull);   // 19.2 MHz
}
bool fail(const char *what) { if (!gFailed[0]) gFailed = what; return false; }
bool poll(uint32_t off, uint32_t mask, uint32_t want, uint32_t stepUs, uint32_t limitUs, const char *what) {
    for (uint32_t t = 0;; t += stepUs) {
        if ((rd(off) & mask) == want) return true;
        if (t >= limitUs) return fail(what);
        delayUs(stepUs);
    }
}
void back(uint32_t off) { wr(off, was(off)); }

// ---- 1. the clock controller -------------------------------------------------------------------------------------------------------
constexpr uint32_t kGccHfAxi = 0x1cu;   // gcc_disp_hf_axi_clk, 0x12701c
uint32_t gccRd(uint32_t off) { uint32_t v; volatile uint8_t *p = gGcc + off; __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(p) : "memory"); return v; }
void gccWr(uint32_t off, uint32_t v) { volatile uint8_t *p = gGcc + off; __asm__ volatile("str %w0, [%1]\n\tdsb sy" : : "r"(v), "r"(p) : "memory"); }
constexpr uint32_t kPllLock = 1u << 31, kPllReset = 1u << 2, kPllOut = 1u << 0, kPllPcal = 1u << 8;
constexpr uint32_t kRcgMdp = 0x8164u, kRcgAhb = 0x8378u, kRcgEsc0 = 0x81ccu, kRcgVsync = 0x817cu, kRcgByte0 = 0x8194u, kRcgPclk0 = 0x811cu,
                   kRcgOsc = 0x8104u, kRcgEsync0 = 0x80d4u;
bool pllUsed(unsigned p) {   // by the MDP or the bus clock: 0 crystal, 1 PLL0, 4/6 PLL1
    const uint32_t a = (was(kCc + kRcgMdp + 4u) >> 8) & 7u, b = (was(kCc + kRcgAhb + 4u) >> 8) & 7u;
    return p == 0u ? a == 1u : (a == 4u || a == 6u || b == 4u || b == 6u);
}
bool pllRuns(uint32_t b) { return (rd(b + 4u) & 1u) != 0u && (rd(b) & (kPllLock | kPllOut)) == (kPllLock | kPllOut); }
bool pllEnable(uint32_t b) {
    wr(b, rd(b) | kPllReset);
    wr(b + 4u, 1u);
    if (!poll(b, kPllLock, kPllLock, 1, 1500, "a display PLL did not lock")) return false;
    wr(b + 0x18u, rd(b + 0x18u) | 7u);
    wr(b, rd(b) | kPllOut);
    return true;
}
bool pllOn(unsigned p) {
    static const uint8_t words[] = {0x10, 0x14, 0x20, 0x24, 0x28, 0x18, 0x1c, 0x2c, 0x30};
    const uint32_t b = kCc + 0x1000u * p;
    if (pllRuns(b)) return true;
    for (uint8_t w : words) wr(b + w, w == 0x18u ? was(b + w) & ~7u : was(b + w));
    wr(b, rd(b) & ~kPllOut);
    wr(b + 4u, 0u);
    wr(b, rd(b) | kPllReset);
    if (rd(b) & kPllPcal) {   // never calibrated since its power came: once up and down
        if (!pllEnable(b)) return false;
        wr(b, rd(b) & ~kPllOut);
        wr(b + 0x18u, rd(b + 0x18u) & ~7u);
        wr(b + 4u, 0u);
    }
    return pllEnable(b);
}
bool branchOn(uint32_t cbcr) {   // only when it was on
    if (!(was(kCc + cbcr) & 1u)) return true;
    wr(kCc + cbcr, was(kCc + cbcr) & 0x7fffffffu);
    return poll(kCc + cbcr, 1u << 31, 0u, 1, 500, "a display clock did not start");
}
bool rcgBack(uint32_t cmd, bool mnd) {
    const uint32_t c = kCc + cmd;
    if (rd(c + 4u) == was(c + 4u) && (!mnd || (rd(c + 8u) == was(c + 8u) && rd(c + 0xcu) == was(c + 0xcu) && rd(c + 0x10u) == was(c + 0x10u)))) return true;
    if (mnd) for (uint32_t k = 8u; k <= 0x10u; k += 4u) back(c + k);
    back(c + 4u);
    wr(c, rd(c) | 1u);
    return poll(c, 1u, 0u, 1, 1000, "a display clock source did not switch");
}
bool clocksOn(void) {
    gStep = "clocks";
    if (gGcc) gccWr(kGccHfAxi, gccRd(kGccHfAxi) | 1u);   // the way to the memory
    static const uint32_t list1[] = {0xe05cu, 0xe064u, 0xc008u, 0xc00cu, 0xf000u};
    for (uint32_t o : list1) back(kCc + o);
    for (unsigned p = 0; p < 2u; ++p) if (pllUsed(p) && !pllOn(p)) return false;
    static const uint32_t list2[] = {0x9000u, 0xb000u};
    for (uint32_t g : list2) {
        if (was(kCc + g) & 1u) continue;   // it was off
        wr(kCc + g, was(kCc + g) & 0x7ffffffeu);
        if (!poll(kCc + g + 4u, 1u << 16, 1u << 16, 1, 3000, "the display power domain did not come up")) return false;
    }
    if (!rcgBack(kRcgAhb, false)) return false;
    back(kCc + 0x8374u);
    static const uint32_t list3[] = {0x80c4u, 0x80c0u, 0xa028u, 0xc004u};
    for (uint32_t c : list3) if (!branchOn(c)) return false;
    if (!rcgBack(kRcgMdp, false)) return false;
    static const uint32_t list4[] = {0x8010u, 0xa004u, 0x8020u, 0xa014u, 0x8030u};
    for (uint32_t c : list4) if (!branchOn(c)) return false;
    if (!rcgBack(kRcgVsync, false)) return false;
    static const uint32_t list5[] = {0x8040u, 0xa024u};
    for (uint32_t c : list5) if (!branchOn(c)) return false;
    return rcgBack(kRcgEsc0, false);
}

// ---- 2. the PHY, its PLL and the link clocks -----------------------------------------------------------------------------------------
// PHY v7.2 (the 3 nm one): the words between CTRL_0 = 0x60 and its full value, then the rest; the PLL in the order Linux writes it.
constexpr uint16_t kPhyEarly[] = {0x114, 0x034, 0x038, 0x018, 0x020, 0x110, 0x030, 0x10c, 0x0ec, 0x0f0, 0x104, 0x108, 0x0f4, 0x0f8, 0x0fc, 0x100};
constexpr uint16_t kPhyLate[] = {0x0a0, 0x0b0, 0x028, 0x02c, 0x1b0, 0x040, 0x0b4, 0x0b8, 0x0bc, 0x0c0, 0x0c4, 0x0c8, 0x0cc, 0x0d0, 0x0d4, 0x0d8, 0x0dc,
                                 0x0e0, 0x0e4, 0x0e8};   // without the ULPS request, exit and clear words 0xa4..0xac
constexpr uint16_t kPllOrder[] = {0x0bc, 0x0e0, 0x0e4, 0x0e8, 0x0ec, 0x158, 0x194, 0x250, 0x248, 0x258, 0x240, 0x018, 0x004, 0x010, 0x020, 0x024, 0x044,
                                  0x068, 0x078, 0x0a8, 0x0b8, 0x0c8, 0x160, 0x168, 0x170, 0x178, 0x190, 0x090, 0x094, 0x260, 0x150, 0x154,
                                  0x0ac, 0x198, 0x230, 0x27c};   // the last four only the boot chain sets
bool phyOn(void) {
    gStep = "PHY";
    wr(kPhy + 0x1acu, 1u);   // the reference
    delayUs(500);
    if (!poll(kPhy + 0x140u, 1u, 1u, 5, 1000, "the PHY's reference did not come up")) return false;
    wr(kPhy + 0x024u, 0x60u);
    wr(kPhy + 0x03cu, 0u);
    wr(kPhy + 0x01cu, 0u);
    for (uint16_t w : kPhyEarly) back(kPhy + w);
    back(kPhy + 0x024u);
    for (uint16_t w : kPhyLate) back(kPhy + w);
    wr(kPhy + 0x0a8u, 0u);
    wr(kPhy + 0x0acu, 0u);
    back(kPhy + 0x0a4u);   // the lanes rested before the sleep and rest again: the panel's wake ends that the usual way
    for (uint32_t lane = 0; lane < 5u; ++lane) for (uint32_t w = 0; w < 0x1cu; w += 4u) back(kPhy + 0x200u + 0x80u * lane + w);
    gStep = "PLL";
    wr(kPll + 0x028u, 0xc0u);
    delayUs(1);
    for (uint16_t w : kPllOrder) back(kPll + w);
    back(kPhy + 0x010u);
    wr(kPhy + 0x03cu, 1u);
    if (!poll(kPll + 0x1b0u, 1u, 1u, 100, 5000, "the panel link's PLL did not lock")) { wr(kPhy + 0x03cu, 0u); return false; }
    wr(kPhy + 0x128u, 1u);
    wr(kPhy + 0x128u, 0u);
    back(kPhy + 0x030u);
    back(kPhy + 0x014u);
    wr(kPhy + 0x01cu, 1u);
    gStep = "link clocks";
    if (!rcgBack(kRcgByte0, false) || !rcgBack(kRcgPclk0, true)) return false;
    back(kCc + 0x81acu);
    static const uint32_t list7[] = {0x8054u, 0x8044u, 0x8004u, 0x8048u};
    for (uint32_t c : list7) if (!branchOn(c)) return false;
    if ((was(kCc + 0x80c8u) & 1u) && (!rcgBack(kRcgOsc, false) || !branchOn(0x80c8u))) return false;
    if ((was(kCc + 0x80ccu) & 1u) && (!rcgBack(kRcgEsync0, true) || !branchOn(0x80ccu))) return false;
    return true;
}

// ---- 3. the DSI host -------------------------------------------------------------------------------------------------------------------
constexpr uint32_t kDsiCtrl = kDsi + 0x004u, kDsiIntr = kDsi + 0x110u, kDsiClk = kDsi + 0x11cu, kDsiReset = kDsi + 0x118u;
constexpr uint16_t kDsiWords[] = {0x010, 0x014, 0x018, 0x01c, 0x020, 0x024, 0x028, 0x02c, 0x030, 0x034, 0x038, 0x03c, 0x040, 0x044, 0x050, 0x054, 0x058, 0x05c,
                                  0x060, 0x064, 0x084, 0x088, 0x08c, 0x0a0, 0x0a4, 0x0ac, 0x0b0, 0x0b8, 0x0bc, 0x0c4, 0x0c8, 0x0cc, 0x10c, 0x124, 0x130, 0x144,
                                  0x160, 0x164, 0x168, 0x16c, 0x170, 0x174, 0x178, 0x194, 0x19c, 0x1a0, 0x1a4, 0x1a8, 0x1ac, 0x1b0, 0x1b4, 0x1b8, 0x1bc, 0x1c0,
                                  0x1cc, 0x1d0, 0x1d4, 0x1e8, 0x1f0, 0x1f8, 0x1fc, 0x200, 0x2a0, 0x2a4, 0x2a8, 0x2ac, 0x2b0, 0x2b4, 0x2bc, 0x2c0, 0x2c8, 0x2d0,
                                  0x2d4, 0x2d8, 0x310, 0x330, 0x390};
bool dsiOn(void) {
    gStep = "DSI host";
    wr(kDsiCtrl, 0u);
    for (uint16_t w : kDsiWords) back(kDsi + w);
    wr(kDsi + 0x15cu, 0u);   // no test pattern
    wr(kDsiClk, 0x23fu);
    wr(kDsiReset, was(kDsiReset) | 1u);
    if (gAlone) delayUs(1000u); else IOSleep(1);
    wr(kDsiReset, was(kDsiReset) & ~1u);   // 0x1c00: without it the panel took eleven lines of a picture and no more
    back(kDsiClk);
    wr(kDsiIntr, was(kDsiIntr) & 0xaaaaaaaau);
    wr(kDsiCtrl, was(kDsiCtrl));
    wr(kPhy + 0x01cu, 0u);   // the retime FIFO starts anew with the host's clock
    wr(kPhy + 0x01cu, 1u);
    return true;
}

// ---- 4. MDSS, VBIF and the DPU ---------------------------------------------------------------------------------------------------------
// Configuration that reads otherwise than stored is written back. Never a trigger, a status or an interrupt word.
bool skip(Kind k, uint32_t o) {
    switch (k) {
    case kTop_: return !(o == 0x004u || o == 0x028u || (o >= 0x2f4u && o <= 0x2f8u) || o == 0x3f0u || (o >= 0x410u && o < 0x490u) || o == 0x124u ||
                        (o >= 0x060u && o < 0x070u));
    case kVbif_: return !((o >= 0x004u && o < 0x190u) || o >= 0x550u);   // not the error and halt words
    case kIntf_:   // on/off, counters, status, the old interrupt words; auto refresh is the driver's
        return o == 0x000u || o == 0x0acu || o == 0x0b0u || (o >= 0x1c0u && o <= 0x1c8u) || o == 0x26cu || o == 0x278u || o == 0x298u ||
               (o >= 0x2acu && o <= 0x2b4u);
    case kCtl_: return !(o == 0x000u || o == 0x004u || o == 0x008u || o == 0x00cu || o == 0x010u || o == 0x014u || (o >= 0x040u && o < 0x0c0u) ||
                        (o >= 0x0e4u && o <= 0x0fcu) || (o >= 0x12cu && o <= 0x134u));
    default: return false;
    }
}
bool dpuOn(void) {
    gStep = "DPU";
    wr(kVbif + 0x208u, 0u);
    const uint32_t *s = gSnap;
    for (const Block &b : kBlocks) {
        const bool colour = (b.off & ~0x8000u) == 0x106000u;   // bypassed after the power came
        for (uint32_t i = 0; b.kind >= kMdss_ && i < (colour ? 0u : b.words); ++i) {
            const uint32_t o = b.off + 4u * i;
            if (!skip(b.kind, 4u * i) && rd(o) != s[i]) wr(o, s[i]);
        }
        s += b.words;
    }
    return true;
}

// ---- 5. one frame ----------------------------------------------------------------------------------------------------------------------
bool frame(void) {
    gStep = "frame";
    const uint32_t dsc = was(kCtl0 + 0x0e8u), merge = was(kCtl0 + 0x0e4u), intf = was(kCtl0 + 0x0f4u);
    uint32_t flush = 0x3u | (1u << 6) | (1u << 7) | (1u << 17) | (1u << 31);   // both pipes, both mixers, the controller, the interface
    if (dsc) { wr(kCtl0 + 0x104u, dsc); flush |= 1u << 22; }
    if (merge) { wr(kCtl0 + 0x100u, merge); flush |= 1u << 23; }
    wr(kCtl0 + 0x110u, intf ? intf : 2u);
    wr(kCtl0 + 0x018u, flush);   // taken with the first frame after the panel woke; no start here, the panel sleeps
    return true;
}

// ---- 0. before the rail goes ---------------------------------------------------------------------------------------------------------------
// The order of dpu_runtime_suspend, msm_mdss_disable and gdsc_disable: the port to the memory is halted, the clocks stop, then both power
// domains go off, which also parts the display from the bus and its translation unit. The rail taken from under a running display left that
// side in a state in which the first fetch after the wake restarted the tablet. Nobody may touch the display from here to the rebuild.
bool branchOff(uint32_t cbcr) {
    if (!(rd(kCc + cbcr) & 1u)) return true;
    wr(kCc + cbcr, rd(kCc + cbcr) & ~1u);
    return poll(kCc + cbcr, 1u << 31, 1u << 31, 1, 500, "a display clock did not stop");
}
bool rcgPark(uint32_t cmd) {   // on the crystal
    const uint32_t c = kCc + cmd;
    if ((rd(c + 4u) & 0x71fu) == 0u) return true;
    wr(c, rd(c) | 2u);
    if (!poll(c, 1u << 31, 0u, 1, 500, "a display clock source did not start")) return false;
    wr(c + 4u, rd(c + 4u) & ~0x71fu);
    wr(c, rd(c) | 1u);
    const bool ok = poll(c, 1u, 0u, 1, 1000, "a display clock source did not park");
    wr(c, rd(c) & ~2u);
    return ok;
}
bool allOff(void) {
    gStep = "halt the port";
    wr(kVbif + 0x004u, rd(kVbif + 0x004u) | 1u);
    wr(kVbif + 0x208u, 1u);
    if (!poll(kVbif + 0x20cu, 1u, 1u, 100, 4000, "the display's memory port did not halt")) return false;
    gStep = "link off";
    wr(kDsiCtrl, 0u);
    wr(kDsiClk, 0u);
    static const uint32_t link[] = {0x8004u, 0x8044u, 0x8048u, 0x80c8u, 0x80ccu, 0x8054u};
    for (uint32_t c : link) if (!branchOff(c)) return false;
    if (!rcgPark(kRcgPclk0) || !rcgPark(kRcgByte0)) return false;
    wr(kPhy + 0x01cu, 0u);
    wr(kPhy + 0x03cu, 0u);   // the link's PLL
    if (gHoldPads) {   // dsi_phy_hw_v7_2_phy_idle_off, as the stock system does it under its always-on picture; phyOn() writes all four words back
        wr(kPhy + 0x114u, 1u);
        wr(kPhy + 0x030u, 0u);
        wr(kPhy + 0x214u, 0u);
        wr(kPhy + 0x1acu, 0u);
        delayUs(2);
    }
    gStep = "clocks off";
    static const uint32_t mdp[] = {0xa024u, 0x8040u, 0x8030u, 0xa014u, 0x8020u, 0xa004u, 0x8010u};
    for (uint32_t c : mdp) if (!branchOff(c)) return false;
    if (!rcgPark(kRcgMdp) || !rcgPark(kRcgEsc0)) return false;
    if (gGcc) gccWr(kGccHfAxi, gccRd(kGccHfAxi) & ~1u);
    static const uint32_t ahb[] = {0xa028u, 0x80c4u, 0x80c0u};
    for (uint32_t c : ahb) if (!branchOff(c)) return false;
    if (!rcgPark(kRcgAhb)) return false;
    gStep = "domains off";
    static const uint32_t dom[] = {0xb000u, 0x9000u};
    for (uint32_t g : dom) {
        if (was(kCc + g) & 1u) continue;
        if (rd(kCc + g) & 2u) { wr(kCc + g, rd(kCc + g) & ~2u); delayUs(1); }
        wr(kCc + g, rd(kCc + g) | 1u);
        if (!poll(kCc + g + 4u, 1u << 15, 1u << 15, 1, 3000, "a display power domain did not go off")) return false;
    }
    for (unsigned p = 0; p < 2u; ++p) {
        if (!pllUsed(p)) continue;
        const uint32_t b = kCc + 0x1000u * p;
        wr(b, rd(b) & ~kPllOut);
        wr(b + 0x18u, rd(b + 0x18u) & ~7u);
        wr(b + 4u, 0u);
    }
    return true;
}

bool rebuild(void) {
    const uint64_t t0 = mach_absolute_time();
    gStores = 0u;
    gFailed = "";
    const bool ok = clocksOn() && phyOn() && dsiOn() && dpuOn() && frame();
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
    gLastUs = static_cast<uint32_t>(ns / 1000u);
    if (ok) ++gRebuilds; else ++gFails;
    return ok;
}

void store(void) {
    uint32_t *s = gSnap;
    for (const Block &b : kBlocks)
        for (uint32_t i = 0; i < b.words; ++i) *s++ = rd(b.off + 4u * i);
    gHave = 1u;
    ++gSaves;
}

}  // namespace

extern "C" int opd2515_dispcold_line(char *out, size_t cap) {
    return snprintf(out, cap, "stored=%u saves=%u rebuilds=%u fails=%u last=%u us stores=%u step=%s%s%s", gHave, gSaves, gRebuilds, gFails, gLastUs, gStores, gStep,
                    gFailed[0] ? " FAILED: " : "", gFailed);
}

extern "C" int opd2515_dispcold_save(void) {
    if (!ready()) return -1;
    IOLockLock(gLock);
    int rc = -2;
    // Everything the rebuild starts must run now, or the stored words are not a working setting.
    if (!gPending && (rd(kCc + 0x9000u) & 1u) == 0u && (rd(kDsiCtrl) & 5u) == 5u) {
        store();
        gFailed = "";
        rc = 0;
        gPending = 1u;
        if (!allOff()) {   // put back at once, no rail loss this time
            const char *why = gFailed;
            const bool back = rebuild();
            gFailed = why;
            if (back) gPending = 0u;
            rc = back ? -3 : -4;   // -4: still pending, opd2515_dispcold_restore() tries again
        }
    }
    IOLockUnlock(gLock);
    return rc;
}

extern "C" int opd2515_dispcold_restore(void) {
    if (!gLock || !gHave) return 0;
    IOLockLock(gLock);
    int rc = 0;
    if (gPending) {
        rc = rebuild() ? 1 : -1;
        if (rc >= 0) gPending = 0u;
    }
    IOLockUnlock(gLock);
    return rc;
}

extern "C" void opd2515_dispcold_hold_pads(uint32_t on) { gHoldPads = on; }

// In the middle of a sleep: the stored display runs (1) and is off again (0), 0 = done. What is stored stays stored, and the wake rebuilds the display
// as if this had not been. After a failure the wake has to come at once: the rail must not go from under a display that did not switch off.
extern "C" int opd2515_dispcold_alone(int on) {
    if (!gHave || !gPending) return -1;
    gAlone = 1u;
    if (!on) gFailed = "";
    const bool ok = on ? rebuild() : allOff();
    gAlone = 0u;
    return ok ? 0 : -2;
}
