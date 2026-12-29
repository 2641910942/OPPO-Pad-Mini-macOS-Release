// SPDX-License-Identifier: BSD-2-Clause-Patent
// opd-clock.h: the local time for the clock of the always-on display. The driver knows UTC; what to add comes from here, together with the next
// change of it (summer time), because that may come while the tablet sleeps and no program runs. Host test: tests/aod_face_host_test.cpp.
#pragma once
#include <time.h>

typedef struct { long offset, after; time_t change; } OpdZone;   // seconds east of UTC; change 0: none within a year

static inline long opdOffset(time_t t) {
    struct tm tm;
    return localtime_r(&t, &tm) ? tm.tm_gmtoff : 0;
}

// The day of the local calendar, counted from 1 January 1970; below 0 = the clock is not set.
static inline long opdToday(time_t t, long offset) { return t < 1000000000 ? -1 : (long)((t + offset) / 86400); }

// When to look at the calendar again: the next midnight as today's offset has it, or 0 = a timer for it is set already. Counted from the
// midnight and not from the day: a timer that was set before summer time ended, or in a country further east, comes while it is still the same day.
static inline time_t opdNextDay(time_t *armed, long today, long offset) {
    const time_t next = (time_t)(today + 1) * 86400 - offset;
    if (today < 0 || next == *armed) return 0;
    return *armed = next;
}

static inline OpdZone opdZone(time_t now) {
    OpdZone z = { opdOffset(now), 0, 0 };
    time_t same = now;
    for (int day = 1; day <= 366 && z.change == 0; ++day) {
        time_t other = now + (time_t)day * 86400;
        if (opdOffset(other) == z.offset) { same = other; continue; }
        while (other - same > 1) {
            const time_t middle = same + (other - same) / 2;
            if (opdOffset(middle) == z.offset) same = middle; else other = middle;
        }
        z.change = other;
        z.after = opdOffset(other);
    }
    return z;
}
