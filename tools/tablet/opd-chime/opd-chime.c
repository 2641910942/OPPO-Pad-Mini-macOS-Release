// SPDX-License-Identifier: BSD-2-Clause-Patent
// opd-chime: the sound of a charger being plugged in.
//
// macOS has PowerChime for this, but PowerChime asks the Mac's SMC and ends at once on a tablet without one. This agent waits (no polling) for the
// notifications about external power and plays the same file from the system. It runs in the user's session and on the login window.
//
// Build on the tablet: clang -O2 -o opd-chime opd-chime.c -framework CoreFoundation -framework IOKit -framework AudioToolbox -framework SystemConfiguration
// No sound:            defaults write org.unixnu.opd-chime off -bool true
#include <AudioToolbox/AudioToolbox.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/ps/IOPSKeys.h>
#include <IOKit/ps/IOPowerSources.h>
#include <SystemConfiguration/SystemConfiguration.h>
#include <dispatch/dispatch.h>
#include <notify.h>
#include <time.h>
#include <unistd.h>

#include "chime-news.h"

#define SOUND "/System/Library/CoreServices/PowerChime.app/Contents/Resources/connect_power.aif"

static SystemSoundID sound;
static struct ChimeState state;

static int onAC(void) {
    CFTypeRef info = IOPSCopyPowerSourcesInfo();
    if (!info) return -1;
    CFStringRef type = IOPSGetProvidingPowerSourceType(info);
    const int ac = type ? CFEqual(type, CFSTR(kIOPMACPowerKey)) : -1;
    CFRelease(info);
    return ac;
}

static int kindNow(void) {
    int64_t family = 0;
    CFDictionaryRef d = IOPSCopyExternalPowerAdapterDetails();
    if (!d) return kChimeUnknown;
    CFNumberRef n = CFDictionaryGetValue(d, CFSTR(kIOPSPowerAdapterFamilyKey));
    if (!n || CFGetTypeID(n) != CFNumberGetTypeID() || !CFNumberGetValue(n, kCFNumberSInt64Type, &family)) family = 0;
    CFRelease(d);
    return chime_kind((uint32_t)family);
}

static double seconds(void) {   // stands still during a sleep
    struct timespec t;
    return clock_gettime(CLOCK_UPTIME_RAW, &t) == 0 ? (double)t.tv_sec + (double)t.tv_nsec / 1e9 : 0.0;
}

static int silent(void) {
    CFPreferencesAppSynchronize(CFSTR("org.unixnu.opd-chime"));
    return CFPreferencesGetAppBooleanValue(CFSTR("off"), CFSTR("org.unixnu.opd-chime"), NULL);
}

// macOS drops the sounds of a session that is not on the screen without a word, and locking this tablet switches to the login window. So the
// agent there (root) plays while nobody is on the console, and the user's agent otherwise.
static int mine(void) {
    uid_t uid = 0;
    CFStringRef name = SCDynamicStoreCopyConsoleUser(NULL, &uid, NULL);
    if (name) CFRelease(name); else uid = 0;
    return uid == geteuid();
}

int main(void) {
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)SOUND, sizeof(SOUND) - 1, false);
    if (!url || AudioServicesCreateSystemSoundID(url, &sound) != noErr) return 0;
    state = chime_start(onAC(), kindNow(), seconds());
    // The first is posted when external power comes or goes, the second when it is another adapter.
    const char *const names[2] = { "com.apple.system.powersources.source", "com.apple.system.powermanagement.poweradapter" };
    for (int i = 0; i < 2; ++i) {
        int token = 0;
        if (notify_register_dispatch(names[i], &token, dispatch_get_main_queue(), ^(int t) {
                (void)t;
                if (chime_news(&state, onAC(), kindNow(), seconds()) && !silent() && mine()) AudioServicesPlaySystemSound(sound);
            }) != NOTIFY_STATUS_OK) return 1;
    }
    dispatch_main();
}
