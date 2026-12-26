// SPDX-License-Identifier: BSD-2-Clause-Patent
// opd-sleepd: puts the OPPO Pad Mini (OPD2515) to sleep some seconds after its screen went off, unless something on it still needs it awake.
//
// The power key and the cover turn the panel off below macOS, which goes on believing that its display is lit and would never sleep by
// itself. This daemon waits inside the kernel (kern.opd2515.screen_wait, no polling) for the screen to change, looks who holds a power
// assertion (music, a download, caffeinate, ...) and otherwise calls IOPMSleepSystem. It never turns the screen off.
//
//   opd-sleepd [-g seconds] [-r seconds] [-a] [-n]
//     -g  grace after the screen went off or after a wake with the screen still off (10)     -r  look again this often while something is busy (30)
//     -a  also on external power (without it only on battery)                                -n  only say what would happen
// Build on the tablet: clang -O2 -Wall -o opd-sleepd opd-sleepd.c -framework IOKit -framework CoreFoundation
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/ps/IOPSKeys.h>
#include <IOKit/ps/IOPowerSources.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <errno.h>
#include <libproc.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

static void say(const char *what, const char *detail) {
    static char last[256];
    char line[256];
    snprintf(line, sizeof(line), "%s%s%s", what, detail[0] ? ": " : "", detail);
    if (strcmp(line, last) == 0) return;   // the log only gets changes
    strlcpy(last, line, sizeof(last));
    char at[32];
    const time_t now = time(NULL);
    struct tm tm;
    strftime(at, sizeof(at), "%m-%d %H:%M:%S", localtime_r(&now, &tm));
    printf("%s %s\n", at, line);
    fflush(stdout);
    if (ftello(stdout) > 512 * 1024) { rewind(stdout); (void)ftruncate(fileno(stdout), 0); }
}

// *now is the screen's state (bit 0 = off), after waiting up to ms for another one than `seen`.
static int screenWait(uint32_t seen, uint32_t ms, uint32_t *now) {
    uint32_t ask[2] = {seen, ms};
    size_t len = sizeof(*now);
    return sysctlbyname("kern.opd2515.screen_wait", now, &len, ask, sizeof(ask));
}

// Has the kernel's sleep driver said that it is ready? Without it IOPMSleepSystem would only be refused.
static int kernelReady(void) {
    char text[1024] = "";
    size_t len = sizeof(text) - 1;
    return sysctlbyname("kern.opd2515.sleep_status", text, &len, NULL, 0) == 0 && strncmp(text, "stage=2 ", 8) == 0;
}

static int onBattery(void) {
    CFTypeRef info = IOPSCopyPowerSourcesInfo();
    if (!info) return 0;
    CFStringRef type = IOPSGetProvidingPowerSourceType(info);
    const int battery = type && CFEqual(type, CFSTR(kIOPMBatteryPowerKey));
    CFRelease(info);
    return battery;
}

// The first process that needs the system awake, as text; 0 = nobody. powerd's own assertion for the "lit" display does not count.
static int busy(char *who, size_t size) {
    CFDictionaryRef all = NULL;
    if (IOPMCopyAssertionsByProcess(&all) != kIOReturnSuccess) { strlcpy(who, "no answer from powerd", size); return 1; }
    if (!all) return 0;
    int found = 0;
    const CFIndex n = CFDictionaryGetCount(all);
    const void **pids = calloc((size_t)n + 1, sizeof(*pids)), **lists = calloc((size_t)n + 1, sizeof(*lists));
    if (pids && lists) CFDictionaryGetKeysAndValues(all, pids, lists);
    for (CFIndex i = 0; pids && lists && i < n && !found; ++i) {
        int pid = 0;
        CFNumberGetValue(pids[i], kCFNumberIntType, &pid);
        for (CFIndex k = 0; k < CFArrayGetCount(lists[i]) && !found; ++k) {
            CFDictionaryRef a = CFArrayGetValueAtIndex(lists[i], k);
            CFStringRef type = CFDictionaryGetValue(a, kIOPMAssertionTypeKey), name = CFDictionaryGetValue(a, kIOPMAssertionNameKey);
            CFNumberRef level = CFDictionaryGetValue(a, kIOPMAssertionLevelKey);
            int on = 0;
            if (level) CFNumberGetValue(level, kCFNumberIntType, &on);
            if (!type || !on) continue;
            if (!CFEqual(type, CFSTR("PreventUserIdleSystemSleep")) && !CFEqual(type, CFSTR("NoIdleSleepAssertion")) &&
                !CFEqual(type, CFSTR("PreventSystemSleep"))) continue;
            char proc[64] = "?", text[128] = "";
            proc_name(pid, proc, sizeof(proc));
            if (name) CFStringGetCString(name, text, sizeof(text), kCFStringEncodingUTF8);
            if (strcmp(proc, "powerd") == 0 && strstr(text, "display is on")) continue;
            snprintf(who, size, "%s (%d) %s", proc, pid, text);
            found = 1;
        }
    }
    free(pids);
    free(lists);
    CFRelease(all);
    return found;
}

// opd-unlockd stops audiomxd (SIGSTOP) while the login window spins it. A media player then waits for audiomxd inside its answer to "going to
// sleep", and the system waits 30 s for the player. So it runs again just before; opd-unlockd notices that by itself.
static void freeAudio(void) {
    pid_t pids[4096];
    const int n = proc_listallpids(pids, sizeof(pids));
    for (int i = 0; i < n; ++i) {
        struct proc_bsdinfo bi;
        if (proc_pidinfo(pids[i], PROC_PIDTBSDINFO, 0, &bi, sizeof(bi)) != (int)sizeof(bi)) continue;
        if (strcmp(bi.pbi_comm, "audiomxd") != 0 || bi.pbi_status != SSTOP) continue;
        kill(pids[i], SIGCONT);
        usleep(1500000);
        return;
    }
}

// A stick, a keyboard or a hub on the USB port: nobody has tested yet that they survive a sleep, so only the user's own command puts the
// tablet to sleep then.
static int usbDevice(void) {
    io_iterator_t it = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(MACH_PORT_NULL, IOServiceMatching("IOUSBHostDevice"), &it) != kIOReturnSuccess) return 0;
    const io_object_t one = IOIteratorNext(it);
    if (one) IOObjectRelease(one);
    IOObjectRelease(it);
    return one != IO_OBJECT_NULL;
}

int main(int argc, char **argv) {
    uint32_t grace = 10, again = 30, state = 0;
    int ac = 0, dry = 0, c;
    while ((c = getopt(argc, argv, "g:r:an")) != -1) {
        if (c == 'g') grace = (uint32_t)atoi(optarg);
        else if (c == 'r') again = (uint32_t)atoi(optarg);
        else if (c == 'a') ac = 1;
        else if (c == 'n') dry = 1;
        else return 2;
    }
    if (grace < 3 || grace > 3600) grace = 10;
    if (again < 5 || again > 3600) again = 30;
    if (screenWait(~0u, 1, &state) != 0) { perror("kern.opd2515.screen_wait"); sleep(60); return 1; }
    io_connect_t pm = IOPMFindPowerManagement(MACH_PORT_NULL);
    if (!pm) { fprintf(stderr, "no power management\n"); return 1; }
    say("started", dry ? "dry run" : "");
    for (;;) {
        const uint32_t was = state;
        if (!(state & 1u)) {   // lit: nothing to do until that changes
            if (screenWait(was, 0, &state) != 0 && errno != EINTR) { perror("screen_wait"); return 1; }
            continue;
        }
        for (uint32_t wait = grace; state == was;) {
            if (screenWait(was, wait * 1000u, &state) != 0 && errno != EINTR) { perror("screen_wait"); return 1; }
            if (state != was) break;
            char who[224];
            wait = again;
            if (!kernelReady()) { say("stays awake", "the kernel has no deep sleep (kern.opd2515.sleep_status)"); continue; }
            if (!ac && !onBattery()) { say("stays awake", "external power"); continue; }
            if (busy(who, sizeof(who))) { say("stays awake", who); continue; }
            if (usbDevice()) { say("stays awake", "a USB device is connected"); continue; }
            if (dry) { say("would sleep", ""); continue; }
            freeAudio();
            if (screenWait(was, 1, &state) == 0 && state != was) break;   // switched on in the last two seconds
            say("sleep", "");
            const IOReturn rc = IOPMSleepSystem(pm);
            if (rc != kIOReturnSuccess) { snprintf(who, sizeof(who), "0x%x", rc); say("refused", who); continue; }
            sleep(5);   // the call returns before the system is down; the clock of this wait stands still while it sleeps
            say("awake again", "");
            wait = grace;
        }
    }
}
