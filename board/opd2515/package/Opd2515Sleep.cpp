// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): macOS platform sleep. Only with the boot argument platform-sleep=1, which is built in (KeyStoreProbe.cpp).
//
// XNU's own sleep path ends in ArmCpu's platform sleep (patches/xnu/0050): the secondary cores go off through PSCI, the boot core waits with
// interrupts masked. This file gives it the board's side:
//   - before a sleep every part goes to rest in order: display, charging, Wi-Fi, sound, Bluetooth, GPU, the console's USB device; after it back;
//   - how deep the boot core waits (kern.opd2515.sleep_depth, boot-arg opd-sleep-depth): 0 WFI, 1 C4, 2 CL5, 3 SS3 through PSCI CPU_SUSPEND
//     in OS-initiated mode, the states and numbers of the live device tree; all of them keep the core's context;
//   - with depth 3 the sleep and wake votes for the power controller go out as well (Opd2515SleepVotes.h);
//   - what ends a sleep: the power key, a charger, a time limit, the PMIC's clock alarm, with `slp cover 1` the cover, and with
//     a double tap (controlled by `s6 tune touch.wake`, default 1);
//   - a guard (kern.opd2515.sleep_guard): a watchdog of 30 s, from prepare() until the parts are back in comeUp(), pinged on the way. A hang there
//     ends in a restart, not in the memory dump, which is switched off at the start (Opd2515SleepGuard.h). 1 = the hypervisor's (Gunyah), 2 = the
//     SoC's own. The hypervisor's does not count while the SoC is in its deepest states, and nothing watches over goDown();
//   - `slp` shows what the always-on processor (AOP) counted: the SoC's low power modes and the other processors' own sleep.
// Modelled on UniXNU-sheng's ShengSleep.cpp (BSD-2-Clause-Patent).
#ifndef OPD2515_SLEEP_PLAN_HOST_TEST
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <IOKit/IODeviceMemory.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <string.h>
#include <pexpert/pexpert.h>
#include "Opd2515Sleep.h"
#include "Opd2515SleepGuard.h"
#include "Opd2515AodProto.h"
#include "Opd2515SleepPlan.h"
#include "Opd2515PmicIrq.h"
#include "Opd2515PowerProto.h"
#include "Opd2515UfsParkProto.h"

// drivers/ArmCpu/ArmCpuSleep.h's layout, declared here: the board does not build against the driver's headers.
struct armcpu_sleep_board {
    void (*prepare)(void);
    int (*should_wake)(uint32_t intid);
    void (*restore)(void);
    const uint32_t *wake_spis;
    uint32_t wake_spi_count;
    void (*tick)(void);
    uint32_t tick_s;
};
struct armcpu_sleep_stats {
    uint32_t phase, entries, spurious, last_intid, last_reason, cpu_off_failures;
    uint64_t asleep_ticks;
    uint32_t masked, ticks, unarmed;
};
static_assert(sizeof(armcpu_sleep_board) == 56, "armcpu_sleep_board differs from ArmCpuSleep.h");
static_assert(sizeof(armcpu_sleep_stats) == 48, "armcpu_sleep_stats differs from ArmCpuSleep.h");

extern "C" void opd2515_wall_apply(void);
extern "C" {
#ifdef OPD_ARMCPU_SLEEP_POLL   // set by build-opd2515-drivers.py when ArmCpu has these three
int armcpu_sleep_register(const struct armcpu_sleep_board *);
int armcpu_sleep_register_poll(int (*poll)(void), uint32_t ms);   // the board looks around every so often while asleep
int armcpu_sleep_register_wait(int (*wait)(void));                // the board's own wait in place of one WFI
uint32_t armcpu_sleep_wake_after(int set, uint32_t seconds);
extern volatile struct armcpu_sleep_stats armcpu_sleep_stats;
extern volatile uint32_t armcpu_sleep_polls;
extern volatile int32_t armcpu_sleep_last_cpu_off_rc;
#endif

void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
void sm8845_usbcon_register_cmd(int (*fn)(const char *line));
int reboot_kernel(int howto, char *message);   // bsd/kern/kern_shutdown.c: files written, volumes unmounted, then the restart
int64_t opd2515_scm_plain(uint32_t service, uint32_t command, uint32_t count, uint64_t a, uint64_t b, uint64_t *answer);
int opd2515_qmp_send(const char *msg);
int opd2515_pcie_idle(void);
void opd2515_wifi_net_sleep(int sleeping);
int opd2515_audio_sleep(int sleeping);
int opd2515_bt_sleep(int sleeping);
int opd2515_video_sleep(int rest);            // Opd2515VideoProbe.cpp
int opd2515_video_powered(void);
void opd2515_video_slept(void);
void opd2515_bt_get_hwmon(uint8_t *up, uint8_t *open, uint8_t *failed, uint8_t *ibsOn, uint32_t *ibsPct, uint32_t *cmds, uint32_t *evts, uint32_t *drops,
                          uint32_t *scoTx, uint32_t *scoRx);
int opd2515_usb_console_sleep(int rest);
void opd2515_battery_get_telemetry(Opd2515BatteryTelemetry *out);
void opd2515_battery_refresh_now(void);
int opd2515_fastchg_sleep(int on);
int opd2515_fastchg_plug_out(void);
void opd2515_dpu_set_panel_sleep(int sleep);
int opd2515_dpu_power_save(void);
int opd2515_dpu_power_back(void);
uint32_t opd2515_dpu_rest_state(void);        // bit 0 the panel sleeps, bit 1 the display is stored and off
void opd2515_aod_before_sleep(void);          // Opd2515Aod.cpp
void opd2515_aod_after_sleep(void);
uint64_t opd2515_aod_next(void);              // the counter's value at the clock's next minute, ~0 = no clock in this sleep
void opd2515_aod_minute(void);
void opd2515_aod_stands(void);
uint32_t opd2515_dpu_aod_shown(void);
int opd2515_aod_sleep_over(void);
int opd2515_dispcold_line(char *out, size_t cap);
int opd2515_gpu_sleep_vote(void);
int opd2515_gpu_park(int on, uint32_t ms);
void opd2515_gpu_park_line(char *out, uint32_t size);
int opd2515_smem_peek(uint16_t remote, uint16_t item, uint32_t *words, uint32_t count);
int opd2515_rpmh_sleep_vote_add(const char *name, uint32_t off, uint32_t sleep, uint32_t wake);
void opd2515_rpmh_sleep_votes_clear(void);
uint32_t opd2515_rpmh_sleep_vote_get(uint32_t i, uint32_t *addr, uint32_t *sleep, uint32_t *wake);
uint32_t opd2515_rpmh_sleep_vote_seen(uint32_t i);
uint32_t opd2515_rpmh_sleep_votes_wake_as_before(void);
int opd2515_rpmh_sleep_votes_write(void);
void opd2515_rpmh_sleep_votes_drop(void);
void opd2515_rpmh_next_wake(uint64_t ticks);
void opd2515_buttons_screen_off_for_sleep(void);
void opd2515_fb_notify_blank_suppressed(void);
int opd2515_buttons_is_screen_off(void);
void opd2515_buttons_sleep_begin(void);
int opd2515_buttons_sleep_poll(void);
int opd2515_buttons_sleep_pending(void);
void opd2515_buttons_wake_by_power(void);
int opd2515_sleep_screen_later(void);
int opd2515_touch_tap_pending(void);
void sm8845_ufs_coherent_check(void);              // kernel patch 0081
extern unsigned int opd2515_sleep_ready;           // kernel patch 0050: macOS is refused every sleep until this is 1
}

#ifdef OPD_ARMCPU_SLEEP_POLL
constexpr bool kArmCpuCan = true;
#else   // everything compiles, opd2515_sleep_init() leaves at once and the status says why
constexpr bool kArmCpuCan = false;
static int armcpu_sleep_register(const struct armcpu_sleep_board *) { return -1; }
static int armcpu_sleep_register_poll(int (*)(void), uint32_t) { return -1; }
static int armcpu_sleep_register_wait(int (*)(void)) { return -1; }
static uint32_t armcpu_sleep_wake_after(int, uint32_t) { return 0u; }
static volatile struct armcpu_sleep_stats armcpu_sleep_stats;
static volatile uint32_t armcpu_sleep_polls;
static volatile int32_t armcpu_sleep_last_cpu_off_rc;
#endif

namespace {

constexpr uint32_t kPollMs = 100u;       // the key is looked at this often while its interrupt is not there,
constexpr uint32_t kPollLazyMs = 10000u; // and this often when it is: then only a key that is held down for long (together with the watchdog's ping)
constexpr uint32_t kReasonSource = 1u, kReasonTimer = 2u;   // enum armcpu_wake_reason
constexpr IOOptionBits kWakeEventSource = 0x1;              // kIOPMWakeEventSource (IOPMPrivate.h)

volatile int32_t  gStage;        // 0 off, 1 waiting for ArmCpu, 2 ready, negative: the step that failed
volatile uint32_t gWillSleep, gPoweredOn;   // notifications seen
volatile uint32_t gSleeping;     // between will-sleep and has-powered-on
volatile uint32_t gEntriesBefore;
volatile int32_t  gPollSays;     // what ended the wait: OpdPmic..., 2 = the key could not be read, kSaysAgain
constexpr int32_t kSaysAgain = 6;      // nobody: this sleep saves little, the system goes down once more
static_assert(kSaysAgain != OpdPmicTap, "both are answers in gPollSays");
volatile uint32_t gDown;               // the parts are put to rest: from the system's message to its end
volatile uint32_t gWaking;             // comeUp() is at work
volatile uint32_t gScreenWanted;       // the power key, the cover, a charger or a double tap asked for the screen meanwhile
volatile int32_t gPinWaits;            // a wake pin fired while the last cores went off
volatile uint32_t gCut;                // enum Cut of Opd2515SleepPlan.h: what is left of the plan when the cores go off
volatile uint32_t gCutRow;             // so many shallow sleeps one after the other: each lasts longer than the one before
volatile uint32_t gPollMs = kPollMs, gPollFixed;   // now, and set by hand (0 = automatic)
volatile uint32_t gAlarmS;             // slp alarm: wake by the PMIC's clock alarm after so many seconds
volatile int32_t  gAlarmRc = 1;
volatile uint32_t gLongestS = 7200u;   // no sleep is longer: the tablet looks after its battery and its mail, then sleeps again (0 = no limit)
volatile uint32_t gLongestOurs, gLongestWas;   // the time was set here; what was planned before
uint32_t gEntriesSeen;                 // the last sleep whose end comeUp() has dealt with

// What each part answered in the last sleep, and which of them take part.
int gDispRc[2] = {1, 1};               // the display: stored before, rebuilt after
int gParkRc = 1;                       // the GPU's switch-off
volatile int32_t gGpuRc = 1;           // the GPU's vote for memory bandwidth: 0 given back, 1 was gone already
volatile int32_t gAudioRc, gBtRc;      // 0 = rested
volatile int32_t gUfsRc[2] = {1, 1};
volatile int32_t gUsbRc[2];
int gPlugRc[2];                        // the pump watched for a charger; it saw one
int gPcieRc = 1;
volatile uint32_t gUfsLink;
volatile uint32_t gUfsGroups = kUfsParkAll & ~kUfsParkPhyAux;   // slp ufs: what is stopped in the storage controller
uint32_t gDispOff = 1u, gGpuPark = 1u, gUsbRest = 1u;           // slp disp, slp gpu, slp usb
uint32_t gVideoRest = 1u;             // slp video: 0 = left alone, and the supplies go whatever it does; 2 = not asked to rest, but looked at (a test: as if it were at work)
int gVideoRc = 1;
uint32_t gCoverWake = 0u;              // slp cover, boot-arg opd-sleep-cover=1: off until somebody has tried it with a real cover

// ---- How deep the boot core waits ----
constexpr uint32_t kStates[4] = {0u, 0x00000004u, 0x01000054u, 0x0200b354u};   // idle-states of the live device tree
constexpr uint32_t kDepthMax = 3u;
volatile uint32_t gDepth = kDepthMax;
volatile uint64_t gAnnouncedAbs;       // macOS has told its programs that it is going to sleep, 0 = no
volatile uint32_t gBlankHeld;          // meanwhile the screen was blanked, and nobody has woken it
volatile uint32_t gCharging;           // a fast charging session did not end before this sleep
volatile uint32_t gDepthNow;           // what goDown() took of it: the plan of a sleep is made and carried out for the same depth
volatile uint32_t gDeepWaits, gDeepRefused;
volatile int32_t  gDeepLastErr, gVotesRc;
opd2515_sleep::SuspendMode gSuspendMode;
volatile uint32_t gCaps;         // last capability change: from << 16 | to << 8 | flags

int32_t smcCall(uint32_t fn, uint64_t a1, uint64_t a2, uint64_t *r1, uint64_t *r2) {
    register uint64_t x0 __asm__("x0") = fn;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x3 __asm__("x3") = 0;
    __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) :
                     : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "cc", "memory");
    if (r1) *r1 = x1;
    if (r2) *r2 = x2;
    return static_cast<int32_t>(x0);
}
int32_t psci(uint32_t fn, uint64_t a1) { return smcCall(fn, a1, 0, nullptr, nullptr); }
constexpr uint32_t kPsciSuspend = 0xc4000001u, kPsciSetMode = 0x8400000fu, kPsciReset = 0x84000009u;

uint64_t nowTicks(void) {
    uint64_t t = 0;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(t));
    return t;
}

// ---- Guard: a watchdog around the sleep ----
namespace guard = opd2515_sleep_dog;
constexpr uint64_t kWdtPhys = 0x17600000ULL;                       // qcom,wdt@17600000, Linux qcom_soc_wdt.c
constexpr uint32_t kWdtRst = 0x04u, kWdtEn = 0x08u, kWdtSts = 0x0cu, kWdtBark = 0x10u, kWdtBite = 0x14u, kWdtHz = 32765u;
volatile uint32_t gGuard = 1u, gGuardArmed;
volatile uint32_t gHang;          // slp hang, a test of the guard: 1 = sleeps are never pinged, 2 = it was started awake and is never pinged
bool gDumpOff;                    // a bite restarts the tablet; without this no watchdog is started
volatile int32_t gGuardRc;
volatile uint8_t *gWdtVa;

uint32_t rd32(volatile uint8_t *base, uint32_t off) {
    uint32_t v = 0;
    __asm__ volatile("ldr %w0, [%1]\n\tdsb ld" : "=r"(v) : "r"(base + off) : "memory");
    return v;
}
void wdtWr(uint32_t off, uint32_t v) {
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" : : "r"(v), "r"(gWdtVa + off) : "memory");
}
guard::Answer smc(uint32_t fn, uint64_t a1, uint64_t a2) {
    guard::Answer a = {};
    a.rc = smcCall(fn, a1, a2, &a.r1, &a.r2);
    return a;
}
guard::Secure scm(uint32_t service, uint32_t command, uint32_t count, uint64_t a, uint64_t b) {
    guard::Secure s = {};
    s.x0 = opd2515_scm_plain(service, command, count, a, b, &s.x1);
    return s;
}
void guardPing(void) {
    if (gHang == 2u || (gHang != 0u && gSleeping)) return;
    if (gGuardArmed == 1u) (void)smc(guard::kPing, 0u, 0u);
    else if (gGuardArmed == 2u) wdtWr(kWdtRst, 1u);
}
bool guardStop(void) {   // the state is read back: false = it runs on
    if (gGuardArmed == 1u && !guard::stop(smc)) return false;
    if (gGuardArmed == 2u) {
        wdtWr(kWdtEn, 0u);
        if ((rd32(gWdtVa, kWdtEn) & 1u) != 0u) return false;
    }
    gGuardArmed = 0u;
    return true;
}
void guardArm(void) {
    if (gGuard != 1u || !gDumpOff) (void)guard::stop(smc);   // the one of Opd2515Dog.cpp: nobody would feed it now
    gGuardRc = gGuard == 0u ? 0 : guard::kNotAllowed;
    if (gGuard == 0u || !gDumpOff) return;
    if (gGuard == 1u) {
        gGuardRc = guard::arm(smc);
        gGuardArmed = gGuardRc == 0 ? 1u : 0u;
    } else if (gWdtVa) {
        const uint32_t ticks = guard::kBiteMs / 1000u * kWdtHz;
        wdtWr(kWdtEn, 0u);
        wdtWr(kWdtBark, ticks);
        wdtWr(kWdtBite, ticks);
        wdtWr(kWdtRst, 1u);
        wdtWr(kWdtEn, 1u);
        gGuardArmed = 2u;
        gGuardRc = (rd32(gWdtVa, kWdtEn) & 1u) != 0u ? 0 : guard::kDoesNotRun;
        if (gGuardRc != 0) (void)guardStop();
    }
}
volatile uint32_t gGuardFed;
void guardFeeder(void *, wait_result_t) {   // it could not be switched off: fed until that works, or it would restart a healthy tablet
    do {
        guardPing();
        IOSleep(guard::kPingS * 1000u);
    } while (!guardStop());
    __atomic_store_n(&gGuardFed, 0u, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}
void guardOff(void) {
    if (guardStop()) return;
    gGuardRc = guard::kStillRuns;
    const bool fed = guard::feedWith(gGuardFed, [] {
        thread_t t = nullptr;
        if (kernel_thread_start(guardFeeder, nullptr, &t) != KERN_SUCCESS) return false;
        thread_deallocate(t);
        return true;
    });
    IOLog("opd2515 sleep: the watchdog cannot be switched off, %s\n", fed ? "it is fed" : "and no thread to feed it: the tablet restarts within 30 s");
}

// ---- What the AOP counted (rpmh-stats, read only) ----
constexpr uint64_t kStatsPhys = 0x0c3f0000ULL, kVxPhys = 0x0c320000ULL;
constexpr uint32_t kWindow = 0x400u;
volatile uint8_t *gStatsVa, *gVxVa;
struct SocMode { uint32_t count; uint64_t accum; };
SocMode gModeBefore[3], gModeAfter[3];

void readModes(SocMode out[3]) {   // 'aosd', 'cxsd', 'ddr ' at +0x48, 0x20 apart: name, count, entered, left, accumulated
    if (!gStatsVa) return;
    for (uint32_t i = 0; i < 3u; ++i) {
        const uint32_t at = 0x48u + 0x20u * i;
        out[i].count = rd32(gStatsVa, at + 4u);
        out[i].accum = static_cast<uint64_t>(rd32(gStatsVa, at + 0x18u)) | (static_cast<uint64_t>(rd32(gStatsVa, at + 0x1cu)) << 32);
    }
}
volatile uint8_t *mapWindow(uint64_t phys, IOOptionBits access = kIOMapReadOnly) {
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, kWindow);
    IOMemoryMap *map = mem ? mem->map(static_cast<IOOptionBits>(kIOMapAnywhere) | access | kIOMapInhibitCache) : nullptr;
    if (mem) mem->release();
    return map ? reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress()) : nullptr;   // kept for good
}

// ---- Do the other processors rest? ----
struct SubProcessor { const char *name; uint16_t host, item; };
constexpr SubProcessor kSubs[] = {{"wpss", 13, 605}, {"adsp", 2, 606}, {"soccp", 19, 607}, {"adsp-isl", 2, 613}, {"apss", 0xffff, 631}};
constexpr uint32_t kSubWpss = 1u, kSubAdsp = 2u;
uint32_t subsAwake(uint32_t which) {   // their own sleep statistics (struct sleep_stats: type, count, entered, left, accumulated)
    uint32_t awake = 0u;
    for (uint32_t i = 0; i < 3u; ++i) {
        uint32_t w[6] = {};
        if ((which & (1u << i)) == 0u || opd2515_smem_peek(kSubs[i].host, kSubs[i].item, w, 6u) <= 0) continue;
        const uint64_t in = w[2] | (static_cast<uint64_t>(w[3]) << 32), out = w[4] | (static_cast<uint64_t>(w[5]) << 32);
        if (in <= out) awake |= 1u << i;
    }
    return awake;
}
// The audio processor hung for good when the bus votes went away under it while it still worked. So they only go away when it rests.
constexpr uint32_t kRestTicks = 19200u * 1500u;
volatile uint32_t gRestMs, gRestAwake;
bool othersRest(void) {
    const uint64_t t0 = nowTicks();
    do { gRestAwake = subsAwake(kSubWpss | kSubAdsp); } while ((gRestAwake & kSubAdsp) != 0u && nowTicks() - t0 < kRestTicks);
    gRestMs = static_cast<uint32_t>((nowTicks() - t0) / 19200u);
    return (gRestAwake & kSubAdsp) == 0u;
}

// The battery's current while asleep, as the gauge measured it by itself. The first seconds still belong to the way down.
struct Drain { int64_t sum[3]; int32_t min[3], max[3], last[3]; uint32_t n, changes, uv; int32_t rc; };
Drain gDrain;
volatile uint32_t gPollNo;
constexpr uint32_t kDrainFromMs = 6000u;
void drainSample(void) {
    if (gPollNo * gPollMs < kDrainFromMs) return;
    int32_t now[3] = {};
    gDrain.rc = opd2515_pmic_battery(now, &gDrain.uv);
    if (gDrain.rc != 0) return;
    if (gDrain.n == 0u || now[0] != gDrain.last[0] || now[1] != gDrain.last[1] || now[2] != gDrain.last[2]) gDrain.changes++;
    for (uint32_t k = 0; k < 3u; ++k) {
        if (gDrain.n == 0u || now[k] < gDrain.min[k]) gDrain.min[k] = now[k];
        if (gDrain.n == 0u || now[k] > gDrain.max[k]) gDrain.max[k] = now[k];
        gDrain.last[k] = now[k];
        gDrain.sum[k] += now[k];
    }
    gDrain.n++;
}
int drainAverage(uint32_t k) { return gDrain.n ? static_cast<int>(gDrain.sum[k] * 100 / static_cast<int64_t>(gDrain.n)) : 0; }   // 1/100 step

#endif // OPD2515_SLEEP_PLAN_HOST_TEST

// ---- The last core, interrupts masked: called by ArmCpu ----
bool tapPending() {
    return opd2515_tap_should_wake() && (opd2515_touch_tap_pending() || opd2515_tap_line_low());
}

bool tapNeedsThread() {
    // Read ownership first. A completed disarm can still have a GEST
    // recheck in flight, including one with no IRQ or resume notification.
    return opd2515_tap_cleanup_pending() || opd2515_tap_read_pending();
}

int poll(void);
void prepare(void) {
    guardArm();
    gPollSays = 0;
    gPollNo = 0u;
    gDrain = Drain();
    gGpuRc = opd2515_gpu_sleep_vote();
    gAlarmRc = gAlarmS ? opd2515_pmic_alarm(gAlarmS) : 1;
    const bool rest = othersRest();
    opd2515_buttons_sleep_begin();
    if (opd2515_buttons_sleep_pending() != 0) gScreenWanted = 1u;
    readModes(gModeBefore);
    opd2515_tap_sleep_snapshot(0);
    gPinWaits = opd2515_plug_or_cover_pending();
    if (!gPinWaits && tapPending()) gPinWaits = OpdPmicTap;
    // Cut the plan before parking storage or issuing votes, without fabricating a user wake.
    const bool waiting = gScreenWanted != 0u || gPinWaits != 0 || tapNeedsThread();
    gCut = opd2515_sleep::cutOf(gDown != 0u && gWaking == 0u, waiting, opd2515_dpu_rest_state(), gDispRc[0], gCharging != 0u);
    if (gCut == opd2515_sleep::kSomebodyWaits) {   // ArmCpu reads the interval after this
        gPollMs = kPollMs;
        (void)armcpu_sleep_register_poll(poll, kPollMs);
    }
    gUfsRc[0] = gUfsGroups && gCut == 0u ? opd2515_ufs_park(gUfsGroups) : 1;
    gVotesRc = 0;
    gSuspendMode.begin();
    if (gDepthNow < 2u || gCut != 0u) return;
    gSuspendMode.enter([](uint32_t mode) { return psci(kPsciSetMode, mode); },
                        [] { const uint64_t t0 = nowTicks(); while (nowTicks() - t0 < 1920u) {} });   // 100 us
    // Never under a storage controller that still works: with the main rail gone it lost its link, and the disk with it.
    // Nor under a video core that is on: goDown() could not switch it off, or somebody has switched it on since.
    if (opd2515_sleep::votesMayGo(gSuspendMode.ours(), gDepthNow, rest, gUfsRc[0], gVideoRest != 0u && opd2515_video_powered() != 0)) gVotesRc = opd2515_rpmh_sleep_votes_write();
    if (gDepthNow == 3u && (gVotesRc <= 0 || gParkRc < 0 || gDispRc[0] < 0)) gCut = opd2515_sleep::kPartRefused;
}
#ifndef OPD2515_SLEEP_PLAN_HOST_TEST
// The next wake for the power controller: the virtual timer's own deadline, or "not planned" while the timer is off.
void tellNextWake(void) {
    uint64_t ctl = 0, cval = 0;
    __asm__ volatile("isb\n\tmrs %0, cntv_ctl_el0\n\tmrs %1, cntv_cval_el0" : "=r"(ctl), "=r"(cval));
    opd2515_rpmh_next_wake((ctl & 3u) == 1u ? cval : ~0ULL);
}
// The clock on the dark screen (Opd2515Aod.cpp). Between two waits the display comes up for one picture; the other cores and macOS stay off. Then the
// timer is set to the next minute if that comes first: ArmCpu takes such an interrupt for an early one, sets the timer to its own time again and
// comes back here.
void clockMinute(void) {
    using opd2515_aod::Night;
    if (opd2515_aod_sleep_over() != 0) return;
    const Night n = opd2515_aod::nightOf(opd2515_dpu_aod_shown() != 0u, gCut == opd2515_sleep::kSomebodyWaits, opd2515_aod_next() != opd2515_aod::kNever,
                                         gDispRc[0] != -4 && gCut != opd2515_sleep::kDisplayRestless);
    if (n == Night::kEnd) opd2515_aod_stands();
    if (n != Night::kDraw) return;
    opd2515_aod_minute();
    const uint64_t next = opd2515_aod_next();
    uint64_t ctl = 0, cval = 0;
    __asm__ volatile("isb\n\tmrs %0, cntv_ctl_el0\n\tmrs %1, cntv_cval_el0" : "=r"(ctl), "=r"(cval));
    if ((ctl & 3u) == 1u && next < cval) __asm__ volatile("msr cntv_cval_el0, %0\n\tisb" :: "r"(next) : "memory");
}
#endif // OPD2515_SLEEP_PLAN_HOST_TEST

// Instead of one WFI; 0 = not done, the caller waits with WFI.
int deepWait(void) {
    const uint32_t depth = gDepthNow;
    clockMinute();
    if (opd2515_aod_sleep_over() != 0) return 0;   // until poll() ends the sleep, 10 s at most
    if (gCut == opd2515_sleep::kSomebodyWaits || tapNeedsThread()) return 0;
    if (depth == 0u || depth > kDepthMax || (depth >= 2u && !gSuspendMode.ours()) || gDeepRefused >= 64u) return 0;
    if (depth == 3u) tellNextWake();
    const int32_t rc = psci(kPsciSuspend, kStates[depth]);
    if (rc == 0) { gDeepWaits = gDeepWaits + 1u; return 1; }
    gDeepLastErr = rc;
    gDeepRefused = gDeepRefused + 1u;
    return 0;
}
#ifndef OPD2515_SLEEP_PLAN_HOST_TEST
bool diskLost(void) { return opd2515_ufs_park_proto::lost(gUfsRc[1], gUfsLink); }
void restore(void) {
    opd2515_tap_sleep_snapshot(1);
    if (gAlarmRc != 1) (void)opd2515_pmic_alarm(0u);
    if (gVotesRc > 0) opd2515_rpmh_sleep_votes_drop();
    opd2515_video_slept();   // here, with the other cores off: afterwards somebody may switch it on at any time
    gUfsRc[1] = opd2515_ufs_unpark();
    const uint64_t t0 = nowTicks();
    do { gUfsLink = opd2515_ufs_link(); } while (diskLost() && gUfsRc[1] >= 0 && nowTicks() - t0 < 19200u * 50u);   // 50 ms
    if (diskLost()) (void)psci(kPsciReset, 0u);   // without a disk nothing can be written any more: the restart macOS would end in anyway
    readModes(gModeAfter);
    guardPing();   // it stays on until the drivers are up again
}
const uint32_t kWakeLines[] = {OPD_PMIC_INTID, OPD_COVER_INTID, OPD_PLUG_INTID, OPD_TAP_INTID};
int shouldWake(uint32_t intid) {
    const int says = intid == OPD_PMIC_INTID ? opd2515_pmic_irq_should_wake() : intid == OPD_COVER_INTID ? opd2515_cover_should_wake() :
                     intid == OPD_PLUG_INTID ? opd2515_plug_should_wake() : intid == OPD_TAP_INTID ? opd2515_tap_should_wake() : 0;
    if (says != 0) gPollSays = says;
    return says;
}
#endif // OPD2515_SLEEP_PLAN_HOST_TEST

int poll(void) {
    gPollNo = gPollNo + 1u;
    drainSample();
    int says = opd2515_buttons_sleep_poll();
    // The cover may have closed again since prepare() saw the opening.
    if (gPinWaits == OpdPmicCover && !opd2515_cover_should_wake()) gPinWaits = OpdPmicNone;
    if (says == 0 && gCut == opd2515_sleep::kSomebodyWaits) says = gScreenWanted != 0u ? OpdPmicPowerKey : gPinWaits;
    if (says == 0 && tapPending()) says = OpdPmicTap;
    // No valid wake source remains. Return to the threads with the screen dark.
    if (says == 0 && (gCut == opd2515_sleep::kSomebodyWaits || tapNeedsThread())) says = kSaysAgain;
    if (says == 0 && opd2515_aod_sleep_over() != 0) says = kSaysAgain;
    if (says == 0 && opd2515_sleep::again(gCut, gCutRow, gPollNo * gPollMs)) says = kSaysAgain;
    if (says != 0) gPollSays = says;
    return says;
}

// Thread context only. A masked SPI need never reach onWakePin, and a
// second source can win even though the controller still holds INT low.
void resumeTap(bool touch) {
    if (opd2515_tap_should_wake() && (touch || opd2515_tap_line_low())) opd2515_tap_resume_pulse();
}
#ifndef OPD2515_SLEEP_PLAN_HOST_TEST
const armcpu_sleep_board gBoard = {prepare, shouldWake, restore, kWakeLines, sizeof(kWakeLines) / sizeof(kWakeLines[0]), guardPing, guard::kPingS};

uint64_t counterMs(uint64_t ticks) {   // counter ticks (CNTFRQ), not the Mach timebase
    uint64_t hz = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
    return hz >= 1000u ? ticks / (hz / 1000u) : 0u;
}
const char *wokeBy(uint32_t reason) {
    if (reason == kReasonTimer) return "timer";
    if (reason != kReasonSource) return reason == 3u ? "interrupt storm" : "nothing";
    switch (gPollSays) {
    case OpdPmicPowerKey: return "power key";
    case OpdPmicAlarm: return "clock alarm";
    case OpdPmicCover: return "cover";
    case OpdPmicPlug: return "charger";
    case OpdPmicTap: return "touch controller";
    case kSaysAgain: return "itself, to try again";
    default: return "key read errors";
    }
}
bool wokeByPerson(void) { return armcpu_sleep_stats.last_reason == kReasonSource && gPollSays != OpdPmicAlarm && gPollSays != kSaysAgain; }
const char *personName(void) {
    return gPollSays == OpdPmicPlug ? "opd2515 charger" : gPollSays == OpdPmicTap ? "opd2515 double tap" : "opd2515 power key";
}

// ---- The votes of a deep sleep ----
// Everything the main processor asks of the buses is given back while it sleeps, and asked for again by the power controller itself as it
// wakes. Left out, one vote alone keeps the memory running. After the wake: what was asked for before (opd2515_rpmh_sleep_votes_wake_as_before),
// or, where that is not known, the value here. No vote at all after the wake crashed on SN4/MM1/IP0/CO0.
constexpr uint32_t kVoteNone = 0x40000000u, kVoteLow = 0x60004001u, kVoteHigh = 0x675edd7bu;
struct BusVote { const char *name; uint32_t wake; };
constexpr BusVote kBusVotes[] = {
    {"MC0", 0x63fd4ff5u}, {"SH0", 0x63e80fa0u}, {"SN4", kVoteLow}, {"MM1", kVoteLow}, {"IP0", kVoteLow}, {"CO0", kVoteLow}, {"MM0", kVoteHigh},
    {"QUP0", kVoteLow}, {"QUP1", kVoteLow}, {"QUP2", kVoteLow}, {"QUP3", kVoteLow}, {"SN2", kVoteHigh}, {"SN3", kVoteHigh}, {"SN0", kVoteHigh},
    {"CN1", kVoteLow}, {"CN0", kVoteLow}, {"SH1", kVoteLow}, {"ACV", kVoteNone}};
// With the bus nodes alone the SoC never reached its deepest state; with every rail at 0 as well, each wait does. mmcx.lvl and cx.lvl decide.
struct RailVote { const char *name; uint32_t off, sleep, wake; };
constexpr RailVote kRailVotes[] = {
    {"SN1", 0u, kVoteNone, kVoteLow}, {"SN5", 0u, kVoteNone, kVoteLow}, {"CE0", 0u, kVoteNone, kVoteNone}, {"LP0", 0u, kVoteNone, kVoteNone},
    {"C1A_E0", 4u, 0u, 1u}, {"C8A_E0", 4u, 0u, 1u}, {"C11A_E0", 4u, 0u, 1u},   // clock buffers
    {"xo.lvl", 0u, 0u, 3u}, {"mx.lvl", 0u, 0u, 7u}, {"mxc.lvl", 0u, 0u, 7u}, {"cx.lvl", 0u, 0u, 6u}, {"mmcx.lvl", 0u, 0u, 6u}};
bool btUp(void) {
    uint8_t up = 0u;
    opd2515_bt_get_hwmon(&up, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    return up != 0u;
}
void fillVotes(void) {
    if (gDepthNow != 3u) return;
    opd2515_rpmh_sleep_votes_clear();
    for (const BusVote &v : kBusVotes) {
        if (opd2515_rpmh_sleep_vote_add(v.name, 0u, kVoteNone, v.wake) >= 0) continue;
        opd2515_rpmh_sleep_votes_clear();   // all or nothing
        IOLog("opd2515 sleep: no bus vote for %s, the memory stays on\n", v.name);
        return;
    }
    for (const RailVote &v : kRailVotes) {
        // The display controller, its clocks and the link to the panel are on the mmcx rail: at 0 all their registers are lost. So the display
        // is switched off in order before (Opd2515DispCold.cpp); when that is refused the rail keeps its level.
        if (strcmp(v.name, "mmcx.lvl") == 0 && gDispRc[0] != 0) continue;
        // C1A_E0 is rfclka1, the reference clock of the Bluetooth and Wi-Fi chip. Without it for a minute the Bluetooth controller never
        // answers again, so it stays when that controller is in use.
        if (strcmp(v.name, "C1A_E0") == 0 && btUp()) continue;
        if (opd2515_rpmh_sleep_vote_add(v.name, v.off, v.sleep, v.wake) < 0) IOLog("opd2515 sleep: no vote for %s\n", v.name);
    }
}

// ---- Before and after a sleep ----
// The root domain tells its priority clients about every change of what the system can do. "CPU" goes away for a real sleep and comes
// back with any wake, also with one that leaves the screen dark and sends no "has powered on"; the older messages miss those.
thread_call_t gLateCall;
constexpr uint32_t kLateMs = 60000u;   // writing the disk's cache alone may take 20 s

bool wakingTake(uint32_t ms) {   // one at a time: the messages come from the root domain's thread, the late check from another
    for (uint32_t t = 0u; __atomic_exchange_n(&gWaking, 1u, __ATOMIC_SEQ_CST) != 0u; t += 10u) {
        if (t >= ms) return false;
        guardPing();
        IOSleep(10);
    }
    return true;
}
void wakingGive(void) { __atomic_store_n(&gWaking, 0u, __ATOMIC_SEQ_CST); }
void goDown(void) {
    if (wakingTake(10000u)) wakingGive();   // the end of a late check
    if (__atomic_load_n(&gDown, __ATOMIC_ACQUIRE) != 0u) return;
    __atomic_store_n(&gScreenWanted, 0u, __ATOMIC_SEQ_CST);
    if (__atomic_exchange_n(&gDown, 1u, __ATOMIC_SEQ_CST) != 0u) return;
    __atomic_fetch_add(&gWillSleep, 1u, __ATOMIC_RELAXED);
    gCut = 0u;
    gDepthNow = gDepth;
    gEntriesBefore = armcpu_sleep_stats.entries;
    gVideoRc = gVideoRest == 0u ? 1 : gVideoRest == 2u ? -1 : opd2515_video_sleep(1);
    opd2515_aod_before_sleep();
    gDispRc[0] = gDispOff && gDepthNow == 3u ? opd2515_dpu_power_save() : 1;
    if (opd2515_buttons_is_screen_off() == 0) __atomic_store_n(&gScreenWanted, 1u, __ATOMIC_SEQ_CST);   // a key press lit it just before this
    // Charging while everything still works: nobody follows a fast charging session in the sleep. With a charger the sleep is short, so that
    // somebody looks at the battery.
    gCharging = opd2515_fastchg_sleep(1) != 0 ? 1u : 0u;
    Opd2515BatteryTelemetry battery = {};
    opd2515_battery_get_telemetry(&battery);
    const bool charger = battery.up && (battery.usbOnline != 0u || opd2515_fastchg_plug_out() == 0);   // VBUS may be away only since the session ended
    const uint32_t was = armcpu_sleep_wake_after(0, 0u), after = opd2515_sleep::secondsOf(was, gLongestS, charger);
    if (after != was) { gLongestWas = was; gLongestOurs = 1u; (void)armcpu_sleep_wake_after(1, after); }
    if (gCharging != 0u) IOLog("opd2515 sleep: a charging session did not end, a shallow sleep only\n");
    if (gVideoRest == 1u && gVideoRc < 0) gVideoRc = opd2515_video_sleep(1);   // the display and the charger took a while: it may be done by now
    fillVotes();
    gPollMs = gPollFixed ? gPollFixed : (opd2515_pmic_irq_armed() ? kPollLazyMs : kPollMs);
    if (gScreenWanted != 0u) gPollMs = kPollMs;
    (void)armcpu_sleep_register_poll(poll, gPollMs);
    gDeepWaits = 0u;
    gDeepRefused = 0u;
    gDeepLastErr = 0;
    __atomic_store_n(&gSleeping, 1u, __ATOMIC_RELEASE);
    opd2515_wifi_net_sleep(1);   // the access point is told, so it accepts a new join at once after the wake
    gAudioRc = opd2515_audio_sleep(1);
    gBtRc = opd2515_bt_sleep(1);
    IOLog("opd2515 sleep: going to sleep, for %u s at most%s\n", after, charger ? " (charger)" : "");
    gParkRc = gGpuPark && gDepthNow == 3u ? opd2515_gpu_park(1, 600u) : 1;
    if (gDepthNow == 3u) (void)opd2515_rpmh_sleep_votes_wake_as_before();   // after everybody above has changed its votes
    gUsbRc[0] = gUsbRest ? opd2515_usb_console_sleep(1) : 1;
    gPlugRc[0] = opd2515_plug_wake_set(1);
    if (gCoverWake) (void)opd2515_cover_set(1);
    if (gLateCall) {
        uint64_t when = 0;
        clock_interval_to_deadline(kLateMs, kMillisecondScale, &when);
        thread_call_enter_delayed(gLateCall, when);
    }
}

// The display cannot be brought back. The system runs, but nobody could use or switch it off: files are written, then it restarts.
void displayLost(void *, wait_result_t) {
    IOPMrootDomain *root = IOService::getPMRootDomain();
    const IOPMDriverAssertionID awake = root ? root->createPMAssertion(kIOPMDriverAssertionCPUBit, kIOPMDriverAssertionLevelOn, root,
                                                                       "opd2515 display lost") : 0;
    IOSleep(5000);   // the rest of the wake
    const bool gone = (opd2515_dpu_rest_state() & 2u) != 0u;
    if (opd2515_dpu_power_back() >= 0) {
        if (gone && opd2515_buttons_is_screen_off() == 0) opd2515_dpu_set_panel_sleep(0);   // the key's own try found no display
        if (root) root->releasePMAssertion(awake);
        thread_terminate(current_thread());
        return;
    }
    IOLog("opd2515 sleep: the display did not come back, restarting\n");
    static char why[] = "display lost after a sleep";
    (void)reboot_kernel(0, why);
    thread_terminate(current_thread());
}
void comeUp(const char *how) {
    __atomic_store_n(&gAnnouncedAbs, 0ULL, __ATOMIC_RELEASE);
    if (!wakingTake(20000u)) return;
    if (gDepthNow == 3u) opd2515_wall_apply();   // the deepest sleep clears the limiter
    IOPMrootDomain *root = IOService::getPMRootDomain();
    if (__atomic_load_n(&gDown, __ATOMIC_ACQUIRE) == 0u) {   // the second message of a wake, or lateCheck() was here before the cores went off
        guardOff();
        const uint32_t entries = armcpu_sleep_stats.entries;
        const bool missed = entries != gEntriesSeen && wokeByPerson() && gPollSays != OpdPmicTap;   // a double tap: see Reason::kTouch
        if (entries != gEntriesSeen) resumeTap(wokeByPerson() && gPollSays == OpdPmicTap);
        gEntriesSeen = entries;
        if (missed && root) root->requestUserActive(root, personName());
        if (missed) opd2515_buttons_wake_by_power();
        wakingGive();
        return;
    }
    guardPing();   // it watches over the display's return as well
    if (gLateCall) (void)thread_call_cancel(gLateCall);
    __atomic_store_n(&gSleeping, 0u, __ATOMIC_RELEASE);
    __atomic_fetch_add(&gPoweredOn, 1u, __ATOMIC_RELAXED);
    gPlugRc[1] = opd2515_plug_wake_set(0);
    (void)opd2515_cover_set(0);
    const bool ours = gLongestOurs != 0u;
    if (ours) { gLongestOurs = 0u; (void)armcpu_sleep_wake_after(1, gLongestWas); }
    opd2515_battery_refresh_now();   // no charging by what was read before the sleep
    (void)opd2515_fastchg_sleep(0);
    gDispRc[1] = gDispRc[0] == 0 || gDispRc[0] == -4 ? opd2515_dpu_power_back() : 1;
    opd2515_aod_after_sleep();
    gUsbRc[1] = opd2515_usb_console_sleep(0);
    (void)opd2515_gpu_park(0, 0u);   // the first frame brings it back
    guardOff();
    if (gDispRc[1] < 0) {
        thread_t t;
        if (kernel_thread_start(displayLost, nullptr, &t) == KERN_SUCCESS) thread_deallocate(t);
    }
    // From here on a request for the screen is carried out at once again; one that came meanwhile follows below.
    __atomic_store_n(&gDown, 0u, __ATOMIC_SEQ_CST);
    gEntriesSeen = armcpu_sleep_stats.entries;
    const bool wanted = __atomic_exchange_n(&gScreenWanted, 0u, __ATOMIC_SEQ_CST) != 0u;
    const uint32_t reason = armcpu_sleep_stats.last_reason;
    const bool slept = armcpu_sleep_stats.entries != gEntriesBefore;
    using opd2515_sleep::Reason;
    const Reason who = reason == kReasonTimer ? (ours ? Reason::kTimerLongest : Reason::kTimerTest) : reason != kReasonSource ? Reason::kNone :
                       gPollSays == OpdPmicAlarm ? Reason::kAlarm : gPollSays == kSaysAgain ? Reason::kAgain :
                       gPollSays == OpdPmicTap ? Reason::kTouch : Reason::kKey;
    const opd2515_sleep::Wake wake = opd2515_sleep::wakeOf(slept, wanted, who);
    resumeTap(slept && who == Reason::kTouch);
    if (slept) gCutRow = opd2515_sleep::nextRow(gCutRow, gCut, who);
    // Whoever woke it is a person at the tablet (or a test): ask for a full wake, or the system goes back to sleep in the dark.
    if (wake.active && root) root->requestUserActive(root, who == Reason::kKey || who == Reason::kTouch ? personName() : "opd2515 wake timer");
    if (wake.screen) opd2515_buttons_wake_by_power();   // the timer wake exists for tests: the panel stays off then
    (void)opd2515_video_sleep(0);   // before the radios: whoever has pictures for it waits until here, and Wi-Fi may take seconds
    (void)opd2515_bt_sleep(0);
    (void)opd2515_audio_sleep(0);
    opd2515_wifi_net_sleep(0);
    IOLog("opd2515 sleep: woke by %s after %llu ms (slept=%d, %s)\n", wokeBy(reason), counterMs(armcpu_sleep_stats.asleep_ticks), slept, how);
    sm8845_usbcon_printf("\r\n[slp] woke by %s after %llu ms (slept=%d, %s, charger watched %d seen %d)\r\n", wokeBy(reason),
                         counterMs(armcpu_sleep_stats.asleep_ticks), slept, how, gPlugRc[0], gPlugRc[1]);
    wakingGive();
}

void calledOff(void) {
    __atomic_store_n(&gAnnouncedAbs, 0ULL, __ATOMIC_RELEASE);
    if (__atomic_exchange_n(&gBlankHeld, 0u, __ATOMIC_ACQ_REL) != 0u) opd2515_fb_notify_blank_suppressed();   // now it is due
}
// With the programs, long before sleepWake() hears of it: WindowServer blanks the screen some 80 ms after this.
IOReturn announced(void *, void *, natural_t message, IOService *, void *, vm_size_t) {
    if (message == kIOMessageSystemWillSleep) {
        __atomic_store_n(&gBlankHeld, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gAnnouncedAbs, mach_absolute_time() | 1u, __ATOMIC_RELEASE);
    } else if (message == kIOMessageSystemWillNotSleep) {
        calledOff();
    }
    return kIOReturnSuccess;
}

// The sleep did not happen, or its end was not announced. Should the system still be on its way down, prepare() sees that the parts are awake.
void lateCheck(thread_call_param_t, thread_call_param_t) { comeUp("late"); }

IOReturn sleepWake(void *, void *, natural_t message, IOService *, void *arg, vm_size_t) {
    IOPMrootDomain *root = IOService::getPMRootDomain();
    switch (message) {
    case kIOMessageSystemCapabilityChange: {
        const IOPMSystemCapabilityChangeParameters *p = static_cast<const IOPMSystemCapabilityChangeParameters *>(arg);
        if (!p) break;
        const bool had = (p->fromCapabilities & kIOPMSystemCapabilityCPU) != 0u, has = (p->toCapabilities & kIOPMSystemCapabilityCPU) != 0u;
        const bool lit = (p->fromCapabilities & kIOPMSystemCapabilityGraphics) != 0u, stays = (p->toCapabilities & kIOPMSystemCapabilityGraphics) != 0u;
        gCaps = (p->fromCapabilities << 16) | (p->toCapabilities << 8) | p->changeFlags;
        if (p->changeFlags & kIOPMSystemCapabilityWillChange) {
            if (lit && !stays && !opd2515_buttons_is_screen_off()) opd2515_buttons_screen_off_for_sleep();
            if (had && !has) goDown();
            if (!had && has && root && armcpu_sleep_stats.entries != gEntriesBefore && wokeByPerson())
                root->claimSystemWakeEvent(root, kWakeEventSource, personName());
        } else if ((p->changeFlags & kIOPMSystemCapabilityDidChange) && !had && has) {
            comeUp(stays ? "full wake" : "dark wake");
        }
        break;
    }
    case kIOMessageSystemWillNotSleep:
        comeUp("sleep cancelled");
        calledOff();
        break;
    case kIOMessageSystemHasPoweredOn:
        comeUp("powered on");
        break;
    default:
        break;
    }
    return kIOReturnSuccess;
}

// ArmCpu turns platform sleep on when its boot core starts, which may be after the board's start.
void sleepThread(void *, wait_result_t) {
    int rc = -1;
    for (unsigned tries = 0; tries <= 240u; ++tries) {
        rc = armcpu_sleep_register(&gBoard);
        if (rc == 0) break;
        IOSleep(250);
    }
    if (rc == 0) rc = armcpu_sleep_register_poll(poll, kPollMs);
    if (rc == 0) rc = armcpu_sleep_register_wait(deepWait);
    if (rc != 0) {
        gStage = -2;
        IOLog("opd2515 sleep: ArmCpu refused (%d)\n", rc);
        thread_terminate(current_thread());
        return;
    }
    gLateCall = thread_call_allocate(lateCheck, nullptr);
    IONotifier *notifier = nullptr;
    for (unsigned tries = 0; tries <= 240u && !notifier; ++tries) {
        if (IOService::getPMRootDomain()) notifier = registerPrioritySleepWakeInterest(sleepWake, nullptr, nullptr);
        if (!notifier) IOSleep(250);
    }
    if (notifier && !registerSleepWakeInterest(announced, nullptr, nullptr)) IOLog("opd2515 sleep: no early notice, a sleep with the screen on may be undone\n");
    gStage = notifier ? 2 : -3;
    if (notifier) opd2515_sleep_ready = 1u;
    IOLog("opd2515 sleep: %s\n", notifier ? "ready (power key, charger, touch, timer)" : "no sleep/wake interest");
    thread_terminate(current_thread());
}

// ---- Console: slp ----
char gCmd[64];
volatile uint32_t gCmdBusy;
thread_call_t gCmdCall;

uint64_t ticksMs(uint64_t t) { return t / 19200u; }

void showModes() {
    static const char *const kNames[3] = {"aosd", "cxsd", "ddr"};
    SocMode now[3] = {};
    readModes(now);
    for (uint32_t i = 0; i < 3u; ++i) {
        sm8845_usbcon_printf("[slp] soc %-4s total=%u %llums | last sleep +%u %llums\r\n", kNames[i], now[i].count, ticksMs(now[i].accum),
                             gModeAfter[i].count - gModeBefore[i].count, ticksMs(gModeAfter[i].accum - gModeBefore[i].accum));
    }
    for (const auto &s : kSubs) {
        uint32_t w[8] = {};   // struct sleep_stats: type, count, entered, left, accumulated
        const int n = opd2515_smem_peek(s.host, s.item, w, 8u);
        if (n <= 0) { sm8845_usbcon_printf("[slp] sub %-8s not there (%d)\r\n", s.name, n); continue; }
        const uint64_t in = w[2] | (static_cast<uint64_t>(w[3]) << 32), out = w[4] | (static_cast<uint64_t>(w[5]) << 32);
        const uint64_t acc = w[6] | (static_cast<uint64_t>(w[7]) << 32);
        sm8845_usbcon_printf("[slp] sub %-8s count=%u slept=%llums %s\r\n", s.name, w[1], ticksMs(acc), in > out ? "asleep now" : "awake now");
    }
}

// Who keeps the SoC up (sys-pm-violators): one line per second, a count per requester that wanted something in it. `slp mon` starts it.
constexpr const char *kDrvNames[28] = {"TZ", "L3", "HLOS", "HYP", "WPSS", "AUDIO", "AUDIO-C", "AOP", "DEBUG", "GPU", "DCP", "DISP-C", "CDSP",
    "TME-HW", "TME-SW", "MDM-SW", "MDM-HW", "MDM-C", "WLAN-RF", "WLAN-BB", "CAM0", "CAM1", "CAM2", "PCIE-C", "MM-C", "SOCCP", "DDR-AUX", "ARC-CPRF"};
void showBlockers() {
    if (!gVxVa) { sm8845_usbcon_printf("[slp] no violator window\r\n"); return; }
    const uint32_t h = rd32(gVxVa, 0u), f = rd32(gVxVa, 4u), type = h & 0xffu, lines = (h >> 8) & 0xffu, n = 28u;   // TZ, L3 and HYP always count
    sm8845_usbcon_printf("\r\n[slp] blockers: header=0x%08x flags=0x%08x lines=%u\r\n", h, f, lines);
    if ((type != 0xaau && type != 0xccu && type != 0xddu) || lines == 0u) return;
    uint32_t at = 8u;
    for (uint32_t i = 0; i < lines && at + 4u + n <= kWindow; ++i, at += 4u + n) {
        const uint32_t ts = rd32(gVxVa, at);
        if (ts == 0u) break;
        static char line[220];   // one command at a time (gCmdBusy)
        size_t used = static_cast<size_t>(snprintf(line, sizeof(line), "%x:", ts));
        for (uint32_t j = 0; j < n; ++j) {
            const uint32_t v = (rd32(gVxVa, at + 4u + (j & ~3u)) >> (8u * (j & 3u))) & 0xffu;
            if (v != 0u && used + 16u < sizeof(line)) used += static_cast<size_t>(snprintf(line + used, sizeof(line) - used, " %s=%u", kDrvNames[j], v));
        }
        sm8845_usbcon_printf("[slp] %s\r\n", line);
    }
}

const char *word(const char *s, char *out, size_t cap) {   // next word, the rest returned
    while (*s == ' ') ++s;
    size_t n = 0;
    while (*s && *s != ' ') { if (n + 1u < cap) out[n++] = *s; ++s; }
    out[n] = '\0';
    return s;
}

void runCmd(thread_call_param_t, thread_call_param_t) {
    static char what[12], a[16], b[16];   // one command at a time (gCmdBusy)
    static char line[768];
    const char *r = word(gCmd, what, sizeof(what));
    r = word(r, a, sizeof(a));
    (void)word(r, b, sizeof(b));
    const uint32_t num = static_cast<uint32_t>(strtoul(a, nullptr, 0));
    const bool set = a[0] != '\0';
    if (what[0] == '\0') {
        opd2515_sleep_format_status(line, sizeof(line));
        sm8845_usbcon_printf("\r\n[slp] %s\r\n", line);
        showModes();
    } else if (strcmp(what, "disp") == 0) {   // the display's rail goes off in a deep sleep and the display is rebuilt after it
        if (set) gDispOff = num & 1u;
        (void)opd2515_dispcold_line(line, sizeof(line));
        sm8845_usbcon_printf("\r\n[slp] disp: off in sleep=%u last save=%d back=%d %s\r\n", gDispOff, gDispRc[0], gDispRc[1], line);
    } else if (strcmp(what, "gpu") == 0) {   // 0/1 = with each deep sleep; off/on = now, by hand
        int rc = 0;
        if (strcmp(a, "off") == 0) rc = opd2515_gpu_park(1, 1000u);
        else if (strcmp(a, "on") == 0) rc = opd2515_gpu_park(0, 0u);
        else if (set) gGpuPark = num & 1u;
        opd2515_gpu_park_line(line, sizeof(line));
        sm8845_usbcon_printf("\r\n[slp] gpu: with sleep=%u last=%d now=%d %s\r\n", gGpuPark, gParkRc, rc, line);
    } else if (strcmp(what, "ufs") == 0) {
        if (set) gUfsGroups = num & kUfsParkAll;
        sm8845_usbcon_printf("\r\n[slp] ufs groups=0x%x last park=%d unpark=%d link=0x%x now=0x%x\r\n", gUfsGroups, gUfsRc[0], gUfsRc[1], gUfsLink,
                             opd2515_ufs_link());
    } else if (strcmp(what, "video") == 0) {   // the video core is powered off before a sleep
        if (set) gVideoRest = num <= 2u ? num : 1u;
        sm8845_usbcon_printf("\r\n[slp] video: off before a sleep=%u last rc=%d\r\n", gVideoRest, gVideoRc);
    } else if (strcmp(what, "usb") == 0) {
        if (set) gUsbRest = num & 1u;
        sm8845_usbcon_printf("\r\n[slp] usb console rests in sleep: %u, last stop=%d start=%d\r\n", gUsbRest, gUsbRc[0], gUsbRc[1]);
    } else if (strcmp(what, "cover") == 0) {
        if (set) gCoverWake = num & 1u;
        sm8845_usbcon_printf("\r\n[slp] opening the cover ends a sleep: %u\r\n", gCoverWake);
    } else if (strcmp(what, "longest") == 0) {   // every sleep ends after this time at the latest, 0 = no limit
        if (set) gLongestS = num;
        sm8845_usbcon_printf("\r\n[slp] longest sleep: %u s\r\n", gLongestS);
    } else if (strcmp(what, "alarm") == 0) {   // the PMIC's clock ends the next sleeps, 0 = off
        if (set) gAlarmS = num;
        sm8845_usbcon_printf("\r\n[slp] alarm: %u s, last rc=%d\r\n", gAlarmS, gAlarmRc);
    } else if (strcmp(what, "poll") == 0) {    // how often the key is looked at while asleep, 0 = automatic
        if (set) gPollFixed = num >= 10u && num <= 10000u ? num : 0u;
        sm8845_usbcon_printf("\r\n[slp] poll: last sleep %u ms, fixed %u, key interrupt %s\r\n", gPollMs, gPollFixed,
                             opd2515_pmic_irq_armed() ? "on" : "off");
    } else if (strcmp(what, "drain") == 0) {   // the battery in the last sleep, one step is about 1 mA
        sm8845_usbcon_printf("\r\n[slp] drain: %u readings, %u different, %u uV, rc=%d\r\n", gDrain.n, gDrain.changes, gDrain.uv, gDrain.rc);
        for (uint32_t k = 0; k < 3u; ++k)
            sm8845_usbcon_printf("[slp] drain %u: average %d/100 steps (%d..%d)\r\n", k, drainAverage(k), gDrain.min[k], gDrain.max[k]);
    } else if (strcmp(what, "votes") == 0) {
        uint32_t addr = 0, s = 0, w = 0;
        const uint32_t n = opd2515_rpmh_sleep_vote_get(~0u, &addr, &s, &w);
        for (uint32_t i = 0; i < n; ++i) {
            (void)opd2515_rpmh_sleep_vote_get(i, &addr, &s, &w);
            sm8845_usbcon_printf("[slp] vote %u: 0x%05x sleep=0x%08x wake=0x%08x seen=0x%02x\r\n", i, addr, s, w,
                                 opd2515_rpmh_sleep_vote_seen(i));
        }
        sm8845_usbcon_printf("[slp] %u votes\r\n", n);
    } else if (strcmp(what, "vx") == 0) {
        showBlockers();
    } else if (strcmp(what, "mon") == 0) {   // slp mon <cxpc|aoss|off> [seconds per line, 1..60]
        const uint32_t per = b[0] ? static_cast<uint32_t>(strtoul(b, nullptr, 0)) : 5u;
        const bool on = strcmp(a, "cxpc") == 0 || strcmp(a, "aoss") == 0;
        if (on) snprintf(line, sizeof(line), "{class: lpm_mon, type: %s, dur: 1000, flush: %u, ts_adj: 1}", strcmp(a, "aoss") == 0 ? "rbsc" : "cxpc",
                         per >= 1u && per <= 60u ? per : 5u);
        else strlcpy(line, "{class: lpm_mon, type: cxpc, dur: 1000, flush: 1, log_once: 1}", sizeof(line));
        sm8845_usbcon_printf("\r\n[slp] mon %s rc=%d\r\n", a, opd2515_qmp_send(line));
    } else if (strcmp(what, "wdt") == 0) {   // both watchdogs as they are now, nothing changed
        uint64_t r1 = 0, r2 = 0;
        const int32_t rc = smcCall(guard::kStatus, 0, 0, &r1, &r2);
        sm8845_usbcon_printf("\r\n[slp] guard=%u armed=%u rc=%d memory dump %s | hypervisor watchdog: rc=%d ctl=0x%llx since-ping=%llu ms\r\n", gGuard,
                             gGuardArmed, gGuardRc, gDumpOff ? "off" : "NOT OFF, no guard", rc, r1, r2);
        if (gWdtVa) sm8845_usbcon_printf("[slp] soc watchdog: en=0x%x sts=0x%x bark=0x%x bite=0x%x\r\n", rd32(gWdtVa, kWdtEn), rd32(gWdtVa, kWdtSts),
                                         rd32(gWdtVa, kWdtBark), rd32(gWdtVa, kWdtBite));
    } else if (strcmp(what, "hang") == 0) {
        if (set) {
            gHang = 0u;
            guardOff();
            if (num == 2u) guardArm();   // now, awake
            gHang = num <= 2u ? num : 0u;
        }
        sm8845_usbcon_printf("\r\n[slp] hang=%u guard=%u armed=%u rc=%d: %s\r\n", gHang, gGuard, gGuardArmed, gGuardRc,
                             gHang == 2u && gGuardArmed != 0u ? "the tablet restarts within 30 s, slp hang 0 stops it" :
                             gHang == 1u && gGuard != 0u ? "a sleep that is awake for 30 s in all ends in a restart; the deep part does not count" : "normal");
    } else {
        sm8845_usbcon_printf("\r\n[slp] usage: slp [disp|gpu|usb|video|cover [0|1] | ufs [groups] | longest|alarm [s] | poll [ms] | drain | "
                             "votes | mon cxpc|aoss|off | vx | wdt | hang [0|1|2]]\r\n");
    }
    __atomic_store_n(&gCmdBusy, 0u, __ATOMIC_RELEASE);
}

int cmdSlp(const char *line) {
    if (!line || strncmp(line, "slp", 3) != 0 || (line[3] != '\0' && line[3] != ' ')) return 0;
    if (!gCmdCall || __atomic_exchange_n(&gCmdBusy, 1u, __ATOMIC_ACQ_REL) != 0u) {
        sm8845_usbcon_printf("\r\n[slp] busy\r\n");
        return 1;
    }
    strlcpy(gCmd, line + 3, sizeof(gCmd));
    thread_call_enter(gCmdCall);
    return 1;
}

}  // namespace

// From the screen's switch (Opd2515Buttons.cpp): 1 = not now, the tablet is going to sleep. It is remembered, the system wakes as soon as it can.
extern "C" int opd2515_sleep_screen_later(void) {
    if (__atomic_load_n(&gDown, __ATOMIC_SEQ_CST) == 0u) return 0;
    __atomic_store_n(&gScreenWanted, 1u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&gDown, __ATOMIC_SEQ_CST) == 0u) return 0;   // awake again meanwhile (twice "on" does no harm)
    if (gPollFixed == 0u) {   // the sleep looks at once, not after 10 s
        gPollMs = kPollMs;
        (void)armcpu_sleep_register_poll(poll, kPollMs);
    }
    return 1;
}

extern "C" void opd2515_sleep_init(void) {
    uint32_t v = 0u;
    if (gStage != 0 || !PE_parse_boot_argn("platform-sleep", &v, sizeof(v)) || v != 1u) return;   // nothing is read, written or started without it
    if (!kArmCpuCan) {
        gStage = -4;
        IOLog("opd2515 sleep: OFF, this kernel's ArmCpu has no armcpu_sleep_register_poll\n");
        return;
    }
    gStage = 1;
    gStatsVa = mapWindow(kStatsPhys);
    gVxVa = mapWindow(kVxPhys);
    gWdtVa = mapWindow(kWdtPhys, 0);
    if (PE_parse_boot_argn("opd-sleep-gpu", &v, sizeof(v))) gGpuPark = v & 1u;
    if (PE_parse_boot_argn("opd-sleep-disp", &v, sizeof(v))) gDispOff = v & 1u;
    if (PE_parse_boot_argn("opd-sleep-cover", &v, sizeof(v))) gCoverWake = v & 1u;
    if (PE_parse_boot_argn("opd-sleep-longest", &v, sizeof(v))) gLongestS = v;
    if (PE_parse_boot_argn("opd-sleep-depth", &v, sizeof(v)) && v <= kDepthMax) gDepth = v;
    if (opd2515_ufs_park_init() != 0) gUfsGroups = 0u;
    opd2515_ufs_park_before_wake(sm8845_ufs_coherent_check);
    gDumpOff = guard::dumpOff(scm);
    if (!gDumpOff) IOLog("opd2515 sleep: the memory dump could not be switched off, no watchdog during a sleep\n");
    gPcieRc = opd2515_pcie_idle();
    gCmdCall = thread_call_allocate(runCmd, nullptr);
    if (gCmdCall) sm8845_usbcon_register_cmd(cmdSlp);
    thread_t th = nullptr;
    if (kernel_thread_start(sleepThread, nullptr, &th) == KERN_SUCCESS) thread_deallocate(th);
    else gStage = -1;
}

static uint64_t sinceAnnouncedMs(void) {
    const uint64_t at = __atomic_load_n(&gAnnouncedAbs, __ATOMIC_ACQUIRE), now = mach_absolute_time();
    uint64_t ns = 0;
    if (at != 0u && now > at) absolutetime_to_nanoseconds(now - at, &ns);
    return at == 0u ? ~0ULL : ns / 1000000ULL;
}

// From the way down until the parts are back the hypervisor's watchdog belongs to the sleep's guard (Opd2515Dog.cpp asks).
extern "C" int opd2515_sleep_has_watchdog(void) { return gGuardArmed != 0u ? 1 : 0; }

// macOS is going to sleep: nothing but a person may tell it now that somebody is there.
extern "C" int opd2515_sleep_on_its_way(void) { return opd2515_sleep::onItsWay(sinceAnnouncedMs()) ? 1 : 0; }

// The display's driver keeps the picture against a blanking: may it wake the screen for that?
extern "C" int opd2515_sleep_wakes_blank_screen(int wanted) {
    const uint64_t ms = sinceAnnouncedMs();
    const bool wakes = opd2515_sleep::wakesBlankScreen(wanted != 0, opd2515_buttons_is_screen_off() != 0, ms);
    if (!wakes && opd2515_sleep::onItsWay(ms)) __atomic_store_n(&gBlankHeld, 1u, __ATOMIC_RELEASE);
    return wakes ? 1 : 0;
}

extern "C" int opd2515_sleep_wake_after(int set, uint32_t seconds) {
    if (gStage != 2) return -1;
    return static_cast<int>(armcpu_sleep_wake_after(set, seconds));
}

extern "C" int opd2515_sleep_guard(int set, uint32_t which) {
    if (set) {
        if (which > 2u) return -1;
        gGuard = which;
    }
    return static_cast<int>(gGuard);
}

extern "C" int opd2515_sleep_depth(int set, uint32_t depth) {
    if (set) {
        if (depth > kDepthMax) return -1;
        gDepth = depth;
    }
    return static_cast<int>(gDepth);
}

extern "C" void opd2515_sleep_format_status(char *buf, size_t cap) {
    if (gStage == 0) { snprintf(buf, cap, "stage=0 (off, boot-arg platform-sleep=1 turns it on)"); return; }
    if (gStage == -4) { snprintf(buf, cap, "stage=-4 (off, this kernel's ArmCpu has no armcpu_sleep_register_poll)"); return; }
    const volatile struct armcpu_sleep_stats &st = armcpu_sleep_stats;
    const int n = snprintf(buf, cap,
        "stage=%d sleeping=%u will=%u on=%u sleeps=%u phase=%u woke=%s intid=%u ms=%llu polls=%u spurious=%u masked=%u unarmed=%u "
        "cpu_off_fail=%u rc=%d wake_after=%u ",
        gStage, gSleeping, gWillSleep, gPoweredOn, st.entries, st.phase, st.entries ? wokeBy(st.last_reason) : "-", st.last_intid, counterMs(st.asleep_ticks),
        armcpu_sleep_polls, st.spurious, st.masked, st.unarmed, st.cpu_off_failures, armcpu_sleep_last_cpu_off_rc,
        gStage == 2 ? armcpu_sleep_wake_after(0, 0u) : 0u);
    if (n < 0 || static_cast<size_t>(n) >= cap) return;
    snprintf(buf + n, cap - static_cast<size_t>(n),
        "depth=%u deep=%u refused=%u err=%d osi=%d votes=%d rest=%ums/0x%x gpu=%d/%d ufs=%d/%d disp=%d/%d audio=%d bt=%d pcie=%d guard=%u/%d "
        "caps=0x%x cut=%u/%u aosd=+%u cxsd=+%u ddr=+%u ibat=%d,%d,%d/100x%u video=%d",
        gDepth, gDeepWaits, gDeepRefused, gDeepLastErr, gSuspendMode.rc(), gVotesRc, gRestMs, gRestAwake, gGpuRc, gParkRc, gUfsRc[0], gUfsRc[1], gDispRc[0],
        gDispRc[1], gAudioRc, gBtRc, gPcieRc, gGuard, gGuardRc, gCaps, gCut, gCutRow, gModeAfter[0].count - gModeBefore[0].count, gModeAfter[1].count - gModeBefore[1].count,
        gModeAfter[2].count - gModeBefore[2].count, drainAverage(0), drainAverage(1), drainAverage(2), gDrain.n, gVideoRc);
}
#endif // OPD2515_SLEEP_PLAN_HOST_TEST
