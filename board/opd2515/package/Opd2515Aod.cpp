// SPDX-License-Identifier: BSD-2-Clause-Patent
// Always-on display: with the screen off the panel shows a clock from its own memory in its low power mode. Off by default.
//
// This file decides when, and owns the picture. It is put together every minute from a sheet of ready-made digits and date lines that opd-tuned
// hands over (kern.opd2515.aod_face, Opd2515AodFace.h). The panel is driven by Opd2515DpuProbe.cpp ("Always-on display"); commands, rules and the
// order on the link are in Opd2515AodProto.h.
//   s6 tune screen.aod <0..3>                    0 off, 1 dim (10 nit), 2 bright (50 nit), 3 by the light at the moment the screen goes off
//   s6 tune screen.aodfrom, screen.aodto <min>   only between these minutes of the day, both the same = all day
//   s6 tune screen.aodsleep <0|1>                 1 = the clock goes on while the tablet sleeps, 0 = it goes dark then
//   dpu aod                                      what it does and why
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <stdint.h>
#include <sys/errno.h>
#include "Opd2515AodFace.h"
#include "Opd2515AodProto.h"
#include "Opd2515PowerProto.h"

extern "C" {
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
void opd2515_battery_get_telemetry(Opd2515BatteryTelemetry *out);
int  opd2515_dp_has_active_display(void);
int  opd2515_sensors_get_telemetry(int32_t accel[3], int8_t *orient, uint8_t *alsOn, int32_t *lux, uint8_t *hallOn, uint8_t *hallClosed);
int  opd2515_sleep_on_its_way(void);
int  opd2515_cover_closed(int mayMap);             // Opd2515PmicIrq.cpp
extern volatile uint32_t opd2515_touch_rotation;   // Opd2515TouchProbe.cpp: what CGDisplayRotation says, in quarters
// Opd2515DpuProbe.cpp
uint32_t opd2515_dpu_aod_map(const uint64_t *pages, uint32_t count);
int      opd2515_dpu_aod_show(uint32_t address, uint32_t level, uint64_t epoch);
int      opd2515_dpu_aod_renew(uint32_t address);
int      opd2515_dpu_aod_alone(uint32_t address);
int      opd2515_dpu_aod_dark(void);
uint32_t opd2515_dpu_aod_shown(void);
// for others
void opd2515_aod_init(void);
void opd2515_aod_set(uint32_t setting);
void opd2515_aod_from(uint32_t minute);
void opd2515_aod_to(uint32_t minute);
void opd2515_aod_in_sleep(uint32_t on);
int  opd2515_aod_sheet(void *data, uint32_t size);
bool opd2515_aod_begin(uint64_t epoch);
void opd2515_aod_before_sleep(void);
void opd2515_aod_after_sleep(void);
uint64_t opd2515_aod_next(void);
void opd2515_aod_minute(void);
void opd2515_aod_stands(void);
int  opd2515_aod_sleep_over(void);
void opd2515_aod_status(void);
}

namespace {

using namespace opd2515_aod;

constexpr uint32_t kPage = 4096u, kPixels = static_cast<uint32_t>(kGlassW * kGlassH), kPages = (kPixels * 4u + kPage - 1u) / kPage;

IOLock *gLock;                 // everything below that is not volatile
thread_call_t gCall;           // looks after the picture while it is shown
volatile uint32_t gSetting;
volatile uint32_t gFrom, gTo;  // screen.aodfrom, screen.aodto
Sheet *gSheet;                 // good, complete and never written again
const char *gSheetFault = "none yet";   // of the last one that was refused
uint32_t gSheetsTaken, gSheetsRefused;
Canvas gCanvas = {nullptr, static_cast<uint32_t>(kGlassW), kGlassW, kGlassH, 0u, {0, 0, 0, 0}};
uint32_t gAddress;
bool gAway;                    // the system goes to sleep, sleeps or comes back: the minute timer has nothing to do on the panel
Level gLevel = kNoLevel;
Why gWhy = Why::kSetOff;       // what the last look said
uint32_t gShows, gRefused, gRenews, gFails, gDarks;
uint32_t gRow;                 // what failed one after the other, a renewal or the way to a dark panel
int gLastRc;

volatile uint32_t gInSleep;    // screen.aodsleep
Minutes gMinutes = {0, 0u, kNever};
int32_t gPercent;              // of the battery and whether it charges, as the sleep began: nobody asks the gauge until it ends
bool gCharging, gBlack;        // gBlack: nothing is lit, the cover is closed or the hours are over
volatile bool gBroken;         // the panel or the display did not do what it should in a sleep: the sleep ends, the panel is switched off
uint32_t gLost;                // sleeps that ended because the clock stood, one after the other
uint32_t gSleepShown, gSleepFailed, gStepUs, gStepMostUs;
int gSleepRc;

void clean(const void *from, size_t bytes) {
    uintptr_t p = reinterpret_cast<uintptr_t>(from) & ~static_cast<uintptr_t>(63u);
    const uintptr_t end = reinterpret_cast<uintptr_t>(from) + bytes;
    for (; p < end; p += 64u) __asm__ volatile("dc civac, %0" : : "r"(p) : "memory");
    __asm__ volatile("dsb sy" : : : "memory");
}

// 16 MiB, only once somebody wants this. It stays: the display's tables point at it.
bool memory(void) {
    static bool tried = false;
    if (tried) return gAddress != 0u;
    tried = true;
    IOBufferMemoryDescriptor *const buffer = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, static_cast<IOOptionBits>(kIODirectionInOut), static_cast<mach_vm_size_t>(kPages) * kPage, 0x000000ffffffffffULL);
    uint64_t *const pages = static_cast<uint64_t *>(IOMallocData(kPages * sizeof(uint64_t)));
    uint32_t *const pixels = buffer && pages && buffer->prepare() == kIOReturnSuccess ? static_cast<uint32_t *>(buffer->getBytesNoCopy()) : nullptr;
    bool ok = pixels != nullptr;
    for (uint32_t i = 0u; i < kPages && ok; ++i) {
        IOByteCount len = 0;
        pages[i] = buffer->getPhysicalSegment(static_cast<IOByteCount>(i) * kPage, &len, kIOMemoryMapperNone);
        ok = pages[i] != 0u && len >= kPage;
    }
    if (ok) {
        for (uint32_t i = 0u; i < kPixels; ++i) pixels[i] = kBlack;
        clean(pixels, static_cast<size_t>(kPixels) * 4u);
        gCanvas.pixels = pixels;
        gAddress = opd2515_dpu_aod_map(pages, kPages);
    }
    if (pages) IOFreeData(pages, kPages * sizeof(uint64_t));
    if (gAddress == 0u && buffer) buffer->release();
    return gAddress != 0u;
}

// The picture of one moment, in the memory the display reads; before 1970 = black. Only what was lit and what is lit now is touched.
void paint(int64_t utc, int32_t percent, bool charging) {
    Box all = gCanvas.dirty;
    wipe(gCanvas);
    gCanvas.turned = __atomic_load_n(&opd2515_touch_rotation, __ATOMIC_ACQUIRE) & 3u;
    if (gSheet && utc >= 0) draw(gCanvas, *gSheet, utc, percent, charging);
    const Box now = gCanvas.dirty;
    if (now.x1 > now.x0) grow(all, now.x0, now.y0, now.x1, now.y1);
    for (int32_t y = all.y0; y < all.y1; ++y) clean(gCanvas.pixels + static_cast<size_t>(y) * gCanvas.stride + all.x0, static_cast<size_t>(all.x1 - all.x0) * 4u);
}

uint64_t ticks(void) {
    uint64_t t = 0;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(t));
    return t;
}

int64_t utcMs(void) {
    clock_sec_t sec = 0;
    clock_usec_t usec = 0;
    clock_get_calendar_microtime(&sec, &usec);
    return static_cast<int64_t>(sec) * 1000 + usec / 1000;
}

bool restsAt(int64_t utc) {
    return gSheet && !Hours{static_cast<int32_t>(gFrom), static_cast<int32_t>(gTo)}.shows(minuteOfDay(localOf(zoneOf(*gSheet), utc)));
}

struct Seen { Why why; int32_t lux, percent; bool charging; };
Seen look(void) {
    uint8_t alsOn = 0u, hallOn = 0u, closed = 0u;
    int32_t lux = -1;
    (void)opd2515_sensors_get_telemetry(nullptr, nullptr, &alsOn, &lux, &hallOn, &closed);
    Opd2515BatteryTelemetry b = {};
    opd2515_battery_get_telemetry(&b);
    const bool known = b.valid != 0u && b.watch.ageMs[opd2515_watch::kSoc] != opd2515_watch::kNever;   // else it says 0 %
    const int32_t percent = known ? static_cast<int32_t>(b.socPct) : -1;
    const bool power = b.usbOnline != 0u;
    return {whyNot({gSetting, hallOn != 0u && closed != 0u, power, opd2515_dp_has_active_display() != 0, gSheet != nullptr, percent, restsAt(utcMs() / 1000)}),
            alsOn != 0u ? lux : -1, percent, power && b.dischg == 0u};
}

void later(uint32_t ms) {
    uint64_t when = 0;
    clock_interval_to_deadline(ms, kMillisecondScale, &when);
    thread_call_enter_delayed(gCall, when);
}
void atNextMinute(void) { later(static_cast<uint32_t>(60000 - utcMs() % 60000) + 20u); }
void atOnce(void) { if (gCall && opd2515_dpu_aod_shown() != 0u) thread_call_enter(gCall); }

void goDark(void) {
    if (opd2515_dpu_aod_dark() == 0) { ++gDarks; gRow = 0u; gLost = 0u; } else ++gRow;   // still lit: tend() tries again
}

// Once a minute while the picture is shown, and at once after a change of the settings.
void tend(thread_call_param_t, thread_call_param_t) {
    IOLockLock(gLock);
    if (opd2515_dpu_aod_shown() != 0u && !gAway) {   // else the screen is on again, or opd2515_aod_after_sleep() calls later
        const Seen s = look();
        gWhy = gBroken ? Why::kPanelRefused : s.why;
        if (gWhy == Why::kShown) {
            paint(utcMs() / 1000, s.percent, s.charging);
            gLastRc = opd2515_dpu_aod_renew(gAddress);
            if (gLastRc == 0) { ++gRenews; gRow = 0u; }
            if (gLastRc == -1) { ++gFails; if (++gRow >= 2u) gWhy = Why::kPanelRefused; }
        }
        if (gWhy != Why::kShown) goDark();
        if (opd2515_dpu_aod_shown() != 0u) { if (gWhy == Why::kShown && gLastRc == 0) atNextMinute(); else later(gRow < 8u ? 2000u : 60000u); }
    }
    IOLockUnlock(gLock);
}

}  // namespace

extern "C" void opd2515_aod_init(void) {
    if (!gLock) gLock = IOLockAlloc();
    if (!gCall) gCall = thread_call_allocate(tend, nullptr);
}

extern "C" void opd2515_aod_set(uint32_t setting) { gSetting = setting < kSettings ? setting : kOff; atOnce(); }
extern "C" void opd2515_aod_from(uint32_t minute) { gFrom = minute; atOnce(); }
extern "C" void opd2515_aod_to(uint32_t minute) { gTo = minute; atOnce(); }
extern "C" void opd2515_aod_in_sleep(uint32_t on) { gInSleep = on; }

// A sheet from outside, already copied: `data` is from IOMallocData(size) and belongs to this file if the answer is 0.
extern "C" int opd2515_aod_sheet(void *data, uint32_t size) {
    if (!gLock) return ENXIO;
    const char *const bad = faultOf(data, size);
    IOLockLock(gLock);
    Sheet *const old = bad ? nullptr : gSheet;
    if (bad) {
        gSheetFault = bad;
        ++gSheetsRefused;
    } else {
        gSheet = static_cast<Sheet *>(data);
        ++gSheetsTaken;
    }
    IOLockUnlock(gLock);
    if (old) IOFreeData(old, old->size);
    if (!bad) atOnce();
    sm8845_usbcon_printf("\r\n[aod] sheet of %u bytes: %s\r\n", size, bad ? bad : "taken");
    return bad ? EINVAL : 0;
}

// The screen goes off (Opd2515Buttons.cpp, before the sensors are paused). true = the panel shows our picture now; else it is switched off as always.
extern "C" bool opd2515_aod_begin(uint64_t epoch) {
    if (gSetting == kOff || !gLock || !gCall) return false;
    IOLockLock(gLock);
    const Seen s = look();
    bool up = false;
    gRow = 0u;
    gBroken = false;
    gLost = 0u;
    gWhy = s.why;
    if (gWhy == Why::kShown && (gAway || (gInSleep == 0u && opd2515_sleep_on_its_way() != 0))) gWhy = Why::kSleeps;
    if (gWhy == Why::kShown && !memory()) gWhy = Why::kNoMemory;
    if (gWhy == Why::kShown) {
        gLevel = levelOf(gSetting, s.lux, gLevel);
        paint(utcMs() / 1000, s.percent, s.charging);
        gLastRc = opd2515_dpu_aod_show(gAddress, gLevel, epoch);
        up = gLastRc == 0;
        if (up) { ++gShows; atNextMinute(); } else { ++gRefused; gWhy = Why::kPanelRefused; }
    }
    sm8845_usbcon_printf("\r\n[aod] %s, level %u, %d lux, rc=%d\r\n", kWhy[static_cast<uint32_t>(gWhy)], gLevel, s.lux, gLastRc);
    IOLockUnlock(gLock);
    return up;
}

// ---- Opd2515Sleep.cpp ----
// Before the display is stored and switched off. A clock that stands still is worse than none: unless the boot core draws the minutes of this sleep,
// the panel goes dark.
extern "C" void opd2515_aod_before_sleep(void) {
    if (!gLock) return;
    IOLockLock(gLock);
    gAway = true;
    gMinutes.next = kNever;
    if (opd2515_dpu_aod_shown() != 0u) {
        const Seen s = look();
        if (gInSleep != 0u && !gBroken && gRow == 0u && s.why == Why::kShown) {   // gRow: the last picture did not arrive, the display may not come to rest
            gPercent = s.percent;
            gCharging = s.charging;
            gBlack = false;
            (void)opd2515_cover_closed(1);
            gMinutes.begin(utcMs(), ticks());
        } else {
            gWhy = s.why == Why::kShown ? Why::kSleeps : s.why;
            goDark();
        }
    }
    gBroken = false;   // that was another sleep: kept, it would end every one from now on
    IOLockUnlock(gLock);
}

// From here to opd2515_aod_after_sleep(): the boot core alone, interrupts masked, the other cores off. No locks, no output.
extern "C" uint64_t opd2515_aod_next(void) { return gMinutes.next; }   // the counter's value at the next minute, ~0 = none

// Before every wait: draws when the next minute has come. The memory, the buses and the display's rail are up. With the cover closed, or outside the
// hours, one black picture, and the next one when that is over.
extern "C" void opd2515_aod_minute(void) {
    const uint64_t t0 = ticks();
    if (!gMinutes.due(t0)) return;
    const int64_t utc = gMinutes.take(t0);
    const bool black = restsAt(utc) || opd2515_cover_closed(0) != 0;
    if (black && gBlack) return;
    paint(black ? -1 : utc, gPercent, gCharging);
    gSleepRc = opd2515_dpu_aod_alone(gAddress);
    gStepUs = static_cast<uint32_t>((ticks() - t0) * 10u / 192u);
    if (gStepUs > gStepMostUs) gStepMostUs = gStepUs;
    if (gSleepRc == 0) { ++gSleepShown; gBlack = black; return; }
    ++gSleepFailed;
    gBroken = true;
    gMinutes.next = kNever;
}

// Shown, and nobody draws the next minute in this sleep.
extern "C" void opd2515_aod_stands(void) {
    if (gBroken || gLost >= kEndsMost) return;
    ++gLost;
    gBroken = true;
}

// 1 = the display is in no state to lose its power, or the clock stands: no deep wait any more, and awake as soon as possible.
extern "C" int opd2515_aod_sleep_over(void) { return gBroken ? 1 : 0; }

// The display has its power again. The screen may come on now, and must not wait for a picture; if it stays off, the clock goes on or the panel goes dark.
extern "C" void opd2515_aod_after_sleep(void) {
    if (!gLock) return;
    IOLockLock(gLock);
    gAway = false;
    gMinutes.next = kNever;
    IOLockUnlock(gLock);
    if (gCall && opd2515_dpu_aod_shown() != 0u) later(1000u);
}

extern "C" void opd2515_aod_status(void) {
    if (!gLock) return;
    IOLockLock(gLock);
    sm8845_usbcon_printf("\r\n[aod] setting=%u hours=%u..%u shown=%u (%s) level=%u address=0x%x shows=%u refused=%u renewed=%u failed=%u darks=%u rc=%d\r\n", gSetting, gFrom, gTo,
                         opd2515_dpu_aod_shown(), kWhy[static_cast<uint32_t>(gWhy)], gLevel, gAddress, gShows, gRefused, gRenews, gFails, gDarks, gLastRc);
    const int64_t utc = utcMs() / 1000, local = gSheet ? localOf(zoneOf(*gSheet), utc) : utc;
    const int32_t minute = minuteOfDay(local);
    sm8845_usbcon_printf("[aod] sheet: %u bytes, taken=%u refused=%u (last: %s), dates for %d days, offset=%d next=%d, 24h=%u, now %02d:%02d, turned=%u lit=%d..%d x %d..%d\r\n",
                         gSheet ? gSheet->size : 0u, gSheetsTaken, gSheetsRefused, gSheetFault, gSheet ? gSheet->firstDay + static_cast<int32_t>(gSheet->days) - static_cast<int32_t>(dayOf(local)) : 0,
                         gSheet ? gSheet->offset : 0, gSheet ? gSheet->after : 0, gSheet ? gSheet->h24 : 0u, minute / 60, minute % 60, gCanvas.turned, gCanvas.dirty.x0,
                         gCanvas.dirty.x1, gCanvas.dirty.y0, gCanvas.dirty.y1);
    sm8845_usbcon_printf("[aod] in a sleep: %s, shown=%u failed=%u rc=%d, one picture %u us, longest %u us\r\n", gInSleep != 0u ? "goes on" : "dark", gSleepShown, gSleepFailed,
                         gSleepRc, gStepUs, gStepMostUs);
    IOLockUnlock(gLock);
}
