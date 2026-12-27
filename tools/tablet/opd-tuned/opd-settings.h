// SPDX-License-Identifier: BSD-2-Clause-Patent
// opd-settings.h: the tablet's own settings, one "key value" per line in a file that the control centre writes and the root daemons read.
// Keys and ranges are those of opd-tuned.c; whatever is not a known key with a number in its range is ignored.
#pragma once
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define OPD_SETTINGS_DIR  "/Library/Application Support/org.unixnu.OPDTune"
#define OPD_SETTINGS_FILE OPD_SETTINGS_DIR "/settings"
#define OPD_SETTINGS_NOTE "org.unixnu.opd.tune"      // posted after the file has changed
#define OPD_ENERGY_NOTE   "org.unixnu.opd.energy"    // its state: 0x100 | 0x10 for the adapter (else the battery) | energy mode 0..2

// The file as text; an empty text when there is none. No links, nothing large.
static inline void opdSettingsRead(char *text, size_t size) {
    text[0] = 0;
    const int fd = open(OPD_SETTINGS_FILE, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    struct stat st;
    if (fd < 0) return;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 && (size_t)st.st_size < size) {
        const ssize_t n = read(fd, text, size - 1);
        text[n > 0 ? n : 0] = 0;
    }
    close(fd);
}

static inline int opdIsSameLineSpace(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\v' || c == '\f' || c == '\r';
}

static inline long opdSetting(const char *text, const char *key, long lo, long hi, long otherwise) {
    const size_t len = strlen(key);
    for (const char *p = text; p && *p; p = strchr(p, '\n'), p = p ? p + 1 : NULL) {
        if (strncmp(p, key, len) != 0 || p[len] != ' ') continue;
        const char *s = p + len + 1;
        while (opdIsSameLineSpace((unsigned char)*s)) ++s;
        if (*s != '+' && *s != '-' && (*s < '0' || *s > '9')) return otherwise;
        char *end = NULL;
        const long v = strtol(s, &end, 10);
        return end != s && (*end == '\n' || *end == 0) && v >= lo && v <= hi ? v : otherwise;
    }
    return otherwise;
}

// Must a value be sent? has: what was sent last, or the stock value at the start of the program. taken: the driver took it from this run of the
// program. settled: the system is up for long enough that the driver may have something else than its own stock value.
static inline int opdMustSend(long want, long has, int taken, int settled, long stock) {
    if (want != has) return 1;
    return !taken && (settled || want != stock);
}

// One setting: its key in the file, its range, the value the driver has by itself, and how it is set.
typedef struct { const char *key; long lo, hi, stock; const char *set; } OpdKnob;
// What this run of the program knows about it: the value it sent last (the stock value at first), and whether the driver took that.
typedef struct { long now; int taken; } OpdKept;

// One look at the file: sends the value if it must be sent. 0 = nothing sent, 1 = the driver took it, -1 = the driver refused it.
// On refusal, kept->now retains the last value accepted by the driver (or initial stock) so retry/ordering guards keep real state.
static inline int opdLook(const OpdKnob *k, OpdKept *kept, const char *text, int settled, int (*set)(const char *how, long value)) {
    const long want = opdSetting(text, k->key, k->lo, k->hi, k->stock);
    if (!opdMustSend(want, kept->now, kept->taken, settled, k->stock)) return 0;
    if (set(k->set, want) == 0) {
        kept->now = want;
        kept->taken = 1;
        return 1;
    }
    kept->taken = 0;   // tried again at the next change of any setting
    return -1;
}

// Applies all knobs in table order, except that whenever cpu.wall would raise dieLimitMaxC() (>= 98 and above kept->now)
// while cpu.temp is being lowered/cleared (or has not yet been accepted by this run with wantTemp < hi), cpu.temp is sent
// first and raising cpu.wall is deferred if cpu.temp is refused. This prevents a stale high gTuneDieC in the driver from
// reactivating behind cpu.wall, without ever blocking cooler/stock walls (0, 80..97).
static inline void opdApplyAll(
    const OpdKnob *knobs,
    OpdKept *kept,
    int count,
    const char *text,
    int settled,
    int (*set)(const char *how, long value),
    void (*onResult)(const OpdKnob *k, long had, long want, long now, int r),
    void (*onDeferWall)(long wantWall)
) {
    int wallIdx = -1, tempIdx = -1;
    for (int i = 0; i < count; ++i) {
        if (strcmp(knobs[i].key, "cpu.wall") == 0) wallIdx = i;
        else if (strcmp(knobs[i].key, "cpu.temp") == 0) tempIdx = i;
    }
    int tempDone = 0, deferWall = 0;
    if (wallIdx >= 0 && tempIdx >= 0) {
        const long wantTemp = opdSetting(text, knobs[tempIdx].key, knobs[tempIdx].lo, knobs[tempIdx].hi, knobs[tempIdx].stock);
        const long wantWall = opdSetting(text, knobs[wallIdx].key, knobs[wallIdx].lo, knobs[wallIdx].hi, knobs[wallIdx].stock);
        const int raisesDieLimit = wantWall >= 98 && wantWall > kept[wallIdx].now;
        const int tempNeedsFirst = wantTemp < kept[tempIdx].now || (!kept[tempIdx].taken && wantTemp < knobs[tempIdx].hi);
        if (raisesDieLimit && tempNeedsFirst) {
            const long had = kept[tempIdx].now;
            const int r = opdLook(&knobs[tempIdx], &kept[tempIdx], text, 1, set);
            if (onResult) onResult(&knobs[tempIdx], had, wantTemp, kept[tempIdx].now, r);
            tempDone = 1;
            if (!kept[tempIdx].taken) {
                deferWall = 1;
                if (onDeferWall) onDeferWall(wantWall);
            }
        }
    }
    for (int i = 0; i < count; ++i) {
        if (tempDone && i == tempIdx) continue;
        if (deferWall && i == wallIdx) continue;
        const long had = kept[i].now;
        const long want = opdSetting(text, knobs[i].key, knobs[i].lo, knobs[i].hi, knobs[i].stock);
        const int r = opdLook(&knobs[i], &kept[i], text, settled, set);
        if (onResult) onResult(&knobs[i], had, want, kept[i].now, r);
    }
}
