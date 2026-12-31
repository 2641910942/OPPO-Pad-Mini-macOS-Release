// SPDX-License-Identifier: BSD-2-Clause-Patent
// opd-chime: is this a charger that has just been plugged in? No macOS calls in here: tests/opd_chime_host_test.cpp compiles the same code.
//
// Two cases: external power appears; or a charger is there where a computer was. The second is a cable that was moved from the computer to the
// charger while the tablet slept: macOS never saw it without power in between.
#pragma once
#include <stdint.h>

enum { kChimeUnknown = 0, kChimeComputer, kChimeCharger };
#define CHIME_LASTED_S 30.0      // a charger can be taken for a computer until its type is known: only a computer that was there this long counts

struct ChimeState { int ac, kind; double since; };      // since: when <kind> began, in seconds awake: a tablet that falls asleep meanwhile finds nothing out

// What is there when the program starts has been there for long: locking the tablet starts a new one on the login window.
static inline struct ChimeState chime_start(int ac, int kind, double now) {
    const struct ChimeState s = { ac, kind, now - CHIME_LASTED_S };
    return s;
}

// The adapter's family code as the battery driver gives it (kIOPSPowerAdapterFamilyKey).
static inline int chime_kind(uint32_t family) {
    switch (family) {
    case 0xe0004000u: return kChimeComputer;                          // USB, a computer's port
    case 0xe0004004u: case 0xe000400au: return kChimeCharger;         // a charger's port, fast charging or USB-PD
    default: return kChimeUnknown;                                    // a port that charges (0xe0004005) and "USB-C" (0xe0004009) can be either
    }
}

// 1: play the sound. ac: 1 external power, 0 battery, less than 0 not known.
static inline int chime_news(struct ChimeState *s, int ac, int kind, double now) {
    if (ac < 0) return 0;
    const int plugged = ac == 1 && s->ac == 0;
    if (ac == 0) kind = kChimeUnknown;
    const int moved = ac == 1 && s->ac == 1 && kind == kChimeCharger && s->kind == kChimeComputer && now - s->since >= CHIME_LASTED_S;
    // While a type is being found out the last known one stays: computer, unknown, charger is still a change from the one to the other.
    if (ac != s->ac || (kind != kChimeUnknown && kind != s->kind)) { s->kind = kind; s->since = now; }
    s->ac = ac;
    return plugged || moved;
}
