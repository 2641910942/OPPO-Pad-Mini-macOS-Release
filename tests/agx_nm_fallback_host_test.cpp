// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C host test (ASan+UBSan) for Opd2515AgxNmFallback.h: a window server that cannot start on NativeMetal gets the default
// driver without a restart, and one that works is left alone. The expected times are the requirements, written here again.
#include "Opd2515AgxNmFallback.h"

#include <cstdio>
#include <cstdlib>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)

// Looks every 5 s as the driver's timer does; the second in which the process has to be ended, or -1.
static int hungAfter(agx_nmfb &s, int pid, int seconds, int firstPicture, int screenOffUntil, bool armed = true) {
    for (int t = 5; t <= seconds; t += 5) {
        const int r = agx_nmfb_look(&s, pid, firstPicture >= 0 && t >= firstPicture ? 8u : 7u, t <= screenOffUntil, armed);
        if (r == kAGXNmfbLookHung) return t;
        if (r == kAGXNmfbLookDone) return -1;
    }
    return -2;
}

int main() {
    // it ends twice before a picture: off after the second one
    agx_nmfb s = {};
    CHECK(agx_nmfb_told(&s, 100, 7) && !agx_nmfb_told(&s, 100, 7) && !agx_nmfb_told(&s, 0, 7));
    CHECK(agx_nmfb_left(&s, 100, 7, true) == kAGXNmfbStrike && s.off == 0);
    CHECK(agx_nmfb_told(&s, 101, 7) && agx_nmfb_left(&s, 101, 7, true) == kAGXNmfbOff && s.off == 1);

    // a picture between two ends clears the count; somebody else's end is none
    s = {};
    CHECK(agx_nmfb_told(&s, 100, 7) && agx_nmfb_left(&s, 100, 7, true) == kAGXNmfbStrike);
    CHECK(agx_nmfb_told(&s, 101, 7) && agx_nmfb_left(&s, 55, 7, true) == kAGXNmfbNone);
    CHECK(agx_nmfb_left(&s, 101, 9, true) == kAGXNmfbCleared && s.strikes == 0 && s.off == 0);

    // it hangs: off after a minute, once is enough, and its end afterwards is no strike
    s = {};
    CHECK(agx_nmfb_told(&s, 200, 7) && hungAfter(s, 200, 300, -1, 0) == 60 && s.off == 1);
    CHECK(agx_nmfb_left(&s, 200, 7, true) == kAGXNmfbNone && s.strikes == 0);

    // a slow first picture (shaders compiled for the first time) is no hang, and nobody looks any more afterwards
    s = {};
    CHECK(agx_nmfb_told(&s, 201, 7) && hungAfter(s, 201, 3600, 55, 0) == -1 && s.off == 0);

    // restarted with the screen off for ten minutes: only the time with the screen on counts
    s = {};
    CHECK(agx_nmfb_told(&s, 202, 7) && hungAfter(s, 202, 3600, 610, 600) == -1 && s.off == 0);
    s = {};
    CHECK(agx_nmfb_told(&s, 203, 7) && hungAfter(s, 203, 3600, -1, 600) == 660 && s.off == 1);

    // it ended meanwhile and the next one was told: the time starts again for that one
    s = {};
    CHECK(agx_nmfb_told(&s, 204, 7) && hungAfter(s, 204, 40, -1, 0) == -2);
    CHECK(agx_nmfb_left(&s, 204, 7, true) == kAGXNmfbStrike && agx_nmfb_told(&s, 205, 7));
    CHECK(agx_nmfb_look(&s, 204, 7, false, true) == kAGXNmfbLookDone && hungAfter(s, 205, 300, -1, 0) == 60);

    // agx-nmfb=0 or agx-nmone=1: nothing is switched and nothing is ended
    s = {};
    CHECK(agx_nmfb_told(&s, 300, 7) && hungAfter(s, 300, 300, -1, 0, false) == -1 && s.off == 0);
    CHECK(agx_nmfb_left(&s, 300, 7, false) == kAGXNmfbStrike && agx_nmfb_told(&s, 301, 7));
    CHECK(agx_nmfb_left(&s, 301, 7, false) == kAGXNmfbStrike && s.off == 0);

    std::puts("agx_nm_fallback_host_test: PASS");
    return 0;
}
