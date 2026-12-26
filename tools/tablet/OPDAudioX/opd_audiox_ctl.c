// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors.
//
// opd-audiox-ctl: CLI utility to switch OplusAudioX scene, toggle bypass A/B,
// switch macOS default output between AudioX and raw Speaker, and inspect status.

#include "audiox_shm.h"

#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

static int read_ctrl(char *scene, size_t scene_sz, int *bypass) {
    snprintf(scene, scene_sz, "music");
    *bypass = 0;
    FILE *fp = fopen(OPD_AUDIOX_CTRL_PATH, "r");
    if (!fp) return -1;
    char line[128];
    while (fgets(line, sizeof(line), fp)) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        if (strncmp(line, "scene=", 6) == 0) snprintf(scene, scene_sz, "%s", line + 6);
        else if (strncmp(line, "bypass=", 7) == 0) *bypass = atoi(line + 7) ? 1 : 0;
    }
    fclose(fp);
    return 0;
}

static int write_ctrl(const char *scene, int bypass) {
    // Open in-place so non-root users can update the 0666 control file inside sticky /tmp.
    FILE *fp = fopen(OPD_AUDIOX_CTRL_PATH, "w");
    if (!fp) {
        perror("fopen " OPD_AUDIOX_CTRL_PATH);
        return -1;
    }
    fprintf(fp, "scene=%s\nbypass=%d\n", scene, bypass ? 1 : 0);
    if (fflush(fp) != 0 || fclose(fp) != 0) return -1;
    chmod(OPD_AUDIOX_CTRL_PATH, 0666);
    return 0;
}

static AudioDeviceID find_dev_by_uid_or_name(const char *want_uid, const char *want_name) {
    AudioObjectPropertyAddress addr = {
        kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain
    };
    UInt32 sz = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &addr, 0, NULL, &sz) != noErr || sz == 0)
        return kAudioObjectUnknown;
    size_t cnt = sz / sizeof(AudioDeviceID);
    AudioDeviceID *devs = (AudioDeviceID *)malloc(sz);
    if (!devs) return kAudioObjectUnknown;
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL, &sz, devs) != noErr) {
        free(devs);
        return kAudioObjectUnknown;
    }
    AudioDeviceID res = kAudioObjectUnknown;
    for (size_t i = 0; i < cnt; i++) {
        CFStringRef uid = NULL, name = NULL;
        UInt32 psz = sizeof(CFStringRef);
        AudioObjectPropertyAddress ua = { kAudioDevicePropertyDeviceUID, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
        AudioObjectPropertyAddress na = { kAudioObjectPropertyName, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
        char us[128] = "", ns[128] = "";
        if (AudioObjectGetPropertyData(devs[i], &ua, 0, NULL, &psz, &uid) == noErr && uid) {
            CFStringGetCString(uid, us, sizeof(us), kCFStringEncodingUTF8);
            CFRelease(uid);
        }
        psz = sizeof(CFStringRef);
        if (AudioObjectGetPropertyData(devs[i], &na, 0, NULL, &psz, &name) == noErr && name) {
            CFStringGetCString(name, ns, sizeof(ns), kCFStringEncodingUTF8);
            CFRelease(name);
        }
        if ((want_uid && strcmp(us, want_uid) == 0) ||
            (want_name && strcmp(ns, want_name) == 0)) {
            res = devs[i];
            break;
        }
    }
    free(devs);
    return res;
}

static int select_default_output(const char *uid, const char *name) {
    AudioDeviceID dev = find_dev_by_uid_or_name(uid, name);
    if (dev == kAudioObjectUnknown) {
        fprintf(stderr, "Device not found (uid=%s name=%s)\n", uid ? uid : "", name ? name : "");
        return 1;
    }
    AudioObjectPropertyAddress a1 = { kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    AudioObjectPropertyAddress a2 = { kAudioHardwarePropertyDefaultSystemOutputDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    OSStatus s1 = AudioObjectSetPropertyData(kAudioObjectSystemObject, &a1, 0, NULL, sizeof(dev), &dev);
    OSStatus s2 = AudioObjectSetPropertyData(kAudioObjectSystemObject, &a2, 0, NULL, sizeof(dev), &dev);
    if (s1 != noErr) {
        fprintf(stderr, "Failed to set default output device (st=%d)\n", (int)s1);
        return 1;
    }
    printf("Switched default output -> %s (devID=%u, sys_st=%d)\n", name ? name : uid, (unsigned)dev, (int)s2);
    return 0;
}

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s <command>\n"
            "  status                     Show live opd-audioxd status & metrics\n"
            "  scene <music|movie|common|game1|game2|voice>\n"
            "  bypass <on|off>            Instant A/B bypass toggle\n"
            "  select-audiox              Route macOS audio through OplusAudioX\n"
            "  select-raw                 Route macOS audio directly to raw Speaker\n",
            prog);
}

int main(int argc, char **argv) {
    if (argc < 2) { usage(argv[0]); return 2; }
    if (strcmp(argv[1], "status") == 0) {
        FILE *fp = fopen(OPD_AUDIOX_STATUS_PATH, "r");
        if (!fp) {
            printf("opd-audioxd status unavailable (%s not found)\n", OPD_AUDIOX_STATUS_PATH);
            return 1;
        }
        char buf[1024];
        size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
        buf[n] = '\0';
        fclose(fp);
        fputs(buf, stdout);
        return 0;
    }
    if (strcmp(argv[1], "scene") == 0 && argc >= 3) {
        const char *sc = argv[2];
        if (strcasecmp(sc, "music") && strcasecmp(sc, "movie") && strcasecmp(sc, "common") &&
            strcasecmp(sc, "game1") && strcasecmp(sc, "game2") && strcasecmp(sc, "voice")) {
            fprintf(stderr, "Invalid scene '%s'\n", sc);
            return 2;
        }
        char cur_sc[32]; int byp = 0;
        read_ctrl(cur_sc, sizeof(cur_sc), &byp);
        if (write_ctrl(sc, byp) != 0) return 1;
        printf("Set OplusAudioX scene=%s (bypass=%d)\n", sc, byp);
        return 0;
    }
    if (strcmp(argv[1], "bypass") == 0 && argc >= 3) {
        int byp = (strcasecmp(argv[2], "on") == 0 || strcmp(argv[2], "1") == 0) ? 1 : 0;
        char cur_sc[32]; int old_byp = 0;
        read_ctrl(cur_sc, sizeof(cur_sc), &old_byp);
        if (write_ctrl(cur_sc, byp) != 0) return 1;
        printf("Set OplusAudioX bypass=%s (scene=%s)\n", byp ? "ON" : "OFF", cur_sc);
        return 0;
    }
    if (strcmp(argv[1], "select-audiox") == 0) {
        return select_default_output(OPD_AUDIOX_PLUGIN_UID, OPD_AUDIOX_PLUGIN_NAME);
    }
    if (strcmp(argv[1], "select-raw") == 0) {
        return select_default_output("Speaker", "OPPO Pad Mini Speakers");
    }
    usage(argv[0]);
    return 2;
}
