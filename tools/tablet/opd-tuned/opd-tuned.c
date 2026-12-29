// SPDX-License-Identifier: BSD-2-Clause-Patent
// opd-tuned: keeps the tablet's hardware settings. It waits for notifications and never polls.
//
//  - Energy mode. macOS keeps it (System Settings > Battery: Automatic, Low Power, High Power, for the battery and for the adapter); this passes the
//    one in force on to the driver as kern.opd2515.power_mode: 0 = the stock system's clocks, 1 = saver, 2 = free. Without this
//    program it stays 3, "nobody has chosen". The control centre may ask for another mode (OPD_ENERGY_NOTE); that is handed to pmset, so there is
//    only one place that remembers it.
//  - Everything in the table below: read from the settings file, set after a start and whenever the control centre has changed the file. A start of
//    this program sends all of it once, also the stock values: the driver may still have what an earlier run has set.
//
// Build on the tablet: clang -O2 -Wall -o opd-tuned opd-tuned.c -framework CoreFoundation -framework IOKit
#include "opd-settings.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/ps/IOPSKeys.h>
#include <IOKit/ps/IOPowerSources.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <notify.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

// How a value is set: "name=%ld" is a sysctl, anything else a line for the driver's console.
static const OpdKnob knobs[] = {
    { "gpu.max",         0, 1225, 0, "s6 tune gpu.max %ld" },
    { "gpu.min",         0, 1225, 0, "s6 tune gpu.min %ld" },
    { "gpu.temp",        0, 98, 0,   "s6 tune gpu.temp %ld" },
    { "gpu.mem",         0, 2, 0,    "s6 tune gpu.mem %ld" },        // memory clock with the GPU: 0 less in the saver mode, 1 less, 2 stock
    { "cpu.max0",        0, 3801, 0, "s6 tune cpu.max0 %ld" },
    { "cpu.max1",        0, 3801, 0, "s6 tune cpu.max1 %ld" },
    { "cpu.min",         0, 2400, 0, "s6 tune cpu.min %ld" },
    { "cpu.hold",        0, 3300, 0, "s6 tune cpu.hold %ld" },
    { "cpu.holdms",      0, 600000, 0, "s6 tune cpu.holdms %ld" },
    { "cpu.wall",        0, 105, 0,  "s6 tune cpu.wall %ld" },       // before cpu.temp: above 93 that one needs it
    { "cpu.temp",        0, 101, 0,  "s6 tune cpu.temp %ld" },
    { "cpu.off",         0, 125, 0,  "s6 tune cpu.off %ld" },        // where the tablet switches itself off, 0 = 120 C
    { "case.more",       0, 5, 0,    "s6 tune case.more %ld" },      // C the case may get hotter before it slows the tablet down
    { "cpu.ahead",       0, 1, 1,    "s6 tune cpu.ahead %ld" },
    { "cpu.ramp",        0, 160, 0,  "s6 tune cpu.ramp %ld" },
    { "cpu.bg",          0, 3322, 0, "s6 tune cpu.bg %ld" },
    { "cpu.busymid",     0, 1, 0,    "s6 tune cpu.busymid %ld" },
    { "cpu.dark",        0, 1, 1,    "s6 tune cpu.dark %ld" },       // 1 = Android's screen-off clocks for work in the dark
    { "memory.high",     0, 1, 0,    "s6 tune mem.high %ld" },
    { "memory.auto",     0, 1, 1,    "kern.opd2515.ddr_auto=%ld" },
    { "sensors.macos",   0, 1, 1,    "s6 tune sensors.macos %ld" },  // programs can read temperatures, currents and voltages
    { "touch.wake",      0, 2, 1,    "s6 tune touch.wake %ld" },     // 0 = off, 1 (default) = double tap, 2 = single tap lights the dark screen
    { "disp.promotion",  0, 4, 4,    "kern.opd2515.disp_promotion=%ld" }, // 0=off, 1=balanced, 2=saver, 3=reading, 4=kernel boot default (<= System Settings Hz)
};
enum { kKnobs = sizeof(knobs) / sizeof(knobs[0]) };
static OpdKept kept[kKnobs];

// The driver starts with the stock values and its parts come up during the first minute and a half. After that it may have anything, for example
// what an earlier run of this program has set: then everything is sent, stock or not.
enum { kSettledS = 120 };
static long settlesIn(void) {
    struct timespec up;
    if (clock_gettime(CLOCK_MONOTONIC, &up) != 0) return 0;   // counts since the start of the system, also while it sleeps
    return up.tv_sec >= kSettledS ? 0 : kSettledS - (long)up.tv_sec;
}

static void say(const char *what, long value, const char *result) {
    char at[32];
    const time_t t = time(NULL);
    struct tm tm;
    strftime(at, sizeof(at), "%m-%d %H:%M:%S", localtime_r(&t, &tm));
    printf("%s %s %ld%s\n", at, what, value, result);
    fflush(stdout);
}

static int setOne(const char *what, long value) {
    char line[128];
    snprintf(line, sizeof(line), what, value);
    char *eq = strchr(line, '=');
    if (!eq) return sysctlbyname("kern.opd2515.cmd", NULL, NULL, line, strlen(line));
    *eq = 0;
    int32_t v = (int32_t)strtol(eq + 1, NULL, 10);
    return sysctlbyname(line, NULL, NULL, &v, sizeof(v));
}

static void logResult(const OpdKnob *k, long had, long want, long now, int r) {
    if (r < 0) say(k->key, want, ": REFUSED, not in force");
    else if (r > 0 && (now != had || had != k->stock)) say(k->key, now, "");
}

static void logDeferWall(long wantWall) {
    say("cpu.wall", wantWall, ": deferred until cpu.temp is accepted");
}

static void settings(void) {
    static char text[4096];
    opdSettingsRead(text, sizeof(text));
    opdApplyAll(knobs, kept, kKnobs, text, settlesIn() == 0, setOne, logResult, logDeferWall);
}

extern CFDictionaryRef IOPMCopyActivePMPreferences(void);
static void energy(void) {
    static int told = -1;
    int mode = 0, ac = 1;
    CFTypeRef info = IOPSCopyPowerSourcesInfo();
    if (info) {
        CFStringRef type = IOPSGetProvidingPowerSourceType(info);
        ac = !type || !CFEqual(type, CFSTR(kIOPMBatteryPowerKey));
        CFRelease(info);
    }
    CFDictionaryRef all = IOPMCopyActivePMPreferences();
    if (!all) return;
    CFDictionaryRef one = CFDictionaryGetValue(all, ac ? CFSTR(kIOPMACPowerKey) : CFSTR(kIOPMBatteryPowerKey));
    CFNumberRef v = one ? CFDictionaryGetValue(one, CFSTR("LowPowerMode")) : NULL;   // 0 automatic, 1 low, 2 high
    if (v) CFNumberGetValue(v, kCFNumberIntType, &mode);
    CFRelease(all);
    if (mode < 0 || mode > 2) mode = 0;
    if (mode == told) return;
    int32_t m = mode;
    const int rc = sysctlbyname("kern.opd2515.power_mode", NULL, NULL, &m, sizeof(m));
    say(ac ? "energy mode, adapter:" : "energy mode, battery:", mode, rc == 0 ? "" : ": this kernel has no modes");
    told = mode;
}

static void ask(uint64_t state) {
    const unsigned mode = state & 15u;
    if ((state & ~0x13fULL) != 0 || (state & 0x100u) == 0 || mode > 2u) return;
    const char digit[2] = { (char)('0' + mode), 0 };
    char *argv[] = { "pmset", (state & 0x20u) ? "-a" : (state & 0x10u) ? "-c" : "-b", "powermode", (char *)(uintptr_t)digit, NULL }, *env[] = { NULL };
    pid_t pid = 0;
    int st = 0;
    if (posix_spawn(&pid, "/usr/bin/pmset", NULL, NULL, argv, env) == 0) while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    say((state & 0x20u) ? "asked for energy mode, both:" : (state & 0x10u) ? "asked for energy mode, adapter:" : "asked for energy mode, battery:", mode, st == 0 ? "" : ": pmset refused");
    energy();
}

// `opd-tuned stock`: every value back to the driver's own and no energy mode chosen, at once. install.sh uses it before it removes the program.
static int allStock(void) {
    int bad = 0;
    for (int i = 0; i < kKnobs; ++i) if (setOne(knobs[i].set, knobs[i].stock) != 0) { say(knobs[i].key, knobs[i].stock, ": REFUSED"); bad = 1; }
    int32_t none = 3;
    if (sysctlbyname("kern.opd2515.power_mode", NULL, NULL, &none, sizeof(none)) != 0) { say("energy mode", none, ": REFUSED"); bad = 1; }
    return bad;
}

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "stock") == 0) return allStock();
    dispatch_queue_t q = dispatch_queue_create("org.unixnu.opd-tuned", DISPATCH_QUEUE_SERIAL);
    for (int i = 0; i < kKnobs; ++i) kept[i].now = knobs[i].stock;   // the driver starts with these
    int t[5];
    notify_register_dispatch(OPD_SETTINGS_NOTE, &t[0], q, ^(int x) { (void)x; settings(); });
    notify_register_dispatch(OPD_ENERGY_NOTE, &t[1], q, ^(int x) { uint64_t s = 0; if (notify_get_state(x, &s) == NOTIFY_STATUS_OK) ask(s); });
    static const char *const kEnergy[3] = { "com.apple.system.lowpowermode", "com.apple.system.highpowermode", "com.apple.system.powersources.source" };
    for (int i = 0; i < 3; ++i) notify_register_dispatch(kEnergy[i], &t[2 + i], q, ^(int x) { (void)x; energy(); });
    dispatch_async(q, ^{ settings(); energy(); });
    const long wait = settlesIn();
    if (wait > 0) dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (wait + 1) * (int64_t)NSEC_PER_SEC), q, ^{ settings(); });
    dispatch_main();
}
