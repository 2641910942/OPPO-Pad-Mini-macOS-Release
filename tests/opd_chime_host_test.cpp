// SPDX-License-Identifier: BSD-2-Clause-Patent
// tools/tablet/opd-chime/chime-news.h: when the charging sound is played. Family codes: IOKit's IOPSKeys/IOPM.h, as Opd2515Battery.cpp publishes them.
#include <stdio.h>

#include "../tools/tablet/opd-chime/chime-news.h"

static int failed;
#define EXPECT(what, want) do { const int got = (what); if (got != (want)) { printf("FAIL line %d: %s = %d, expected %d\n", __LINE__, #what, got, (want)); ++failed; } } while (0)

int main(void) {
    const int computer = chime_kind(0xe0004000u), charger = chime_kind(0xe0004004u), fast = chime_kind(0xe000400au), unknown = chime_kind(0xe0004007u);
    EXPECT(computer, kChimeComputer);
    EXPECT(charger, kChimeCharger);
    EXPECT(fast, kChimeCharger);
    EXPECT(unknown, kChimeUnknown);
    EXPECT(chime_kind(0u), kChimeUnknown);
    EXPECT(chime_kind(0xe0004005u), kChimeUnknown);  // a port that charges, and "USB-C": a computer or a charger
    EXPECT(chime_kind(0xe0004009u), kChimeUnknown);

    struct ChimeState s = { 0, kChimeUnknown, 0 };
    EXPECT(chime_news(&s, 1, unknown, 100), 1);      // plugged in
    EXPECT(chime_news(&s, 1, computer, 101), 0);     // taken for a computer at first
    EXPECT(chime_news(&s, 1, charger, 104), 0);      // the same plug: one sound
    EXPECT(chime_news(&s, 1, fast, 110), 0);         // fast charging begins
    EXPECT(chime_news(&s, 1, charger, 900), 0);      // and ends
    EXPECT(chime_news(&s, 1, unknown, 901), 0);
    EXPECT(chime_news(&s, 1, fast, 902), 0);
    EXPECT(chime_news(&s, 0, unknown, 1000), 0);     // pulled
    EXPECT(chime_news(&s, 1, charger, 1002), 1);     // and in again

    struct ChimeState m = { 1, computer, 0 };        // on the computer, then asleep; awake again it is a charger (2026-12-28, 11:35)
    EXPECT(chime_news(&m, 1, computer, 60), 0);
    EXPECT(chime_news(&m, 1, unknown, 300), 0);      // the type is being found out
    EXPECT(chime_news(&m, 1, charger, 302), 1);
    EXPECT(chime_news(&m, 1, fast, 303), 0);
    EXPECT(chime_news(&m, 1, computer, 400), 0);     // moved back, and a wrong first type of a charger is no news either
    EXPECT(chime_news(&m, 1, fast, 405), 0);

    struct ChimeState z = { 0, kChimeUnknown, 0 };   // asleep before the charger's type was known: the seconds stand still meanwhile
    EXPECT(chime_news(&z, 1, computer, 100), 1);
    EXPECT(chime_news(&z, 1, charger, 104), 0);

    struct ChimeState e = { 0, kChimeUnknown, 0 };   // the limit itself
    EXPECT(chime_news(&e, 1, computer, 100), 1);
    EXPECT(chime_news(&e, 1, charger, 130), 1);

    struct ChimeState l = chime_start(1, computer, 500);   // the tablet is locked and falls asleep at once
    EXPECT(chime_news(&l, 1, charger, 503), 1);
    struct ChimeState c = chime_start(1, charger, 500);
    EXPECT(chime_news(&c, 1, fast, 503), 0);

    struct ChimeState u = { -1, kChimeUnknown, 0 };  // started before the battery's driver
    EXPECT(chime_news(&u, -1, unknown, 5), 0);
    EXPECT(chime_news(&u, 1, charger, 6), 0);        // it was plugged in all the time
    EXPECT(chime_news(&u, -1, unknown, 7), 0);
    EXPECT(chime_news(&u, 1, charger, 8), 0);        // no answer for a moment is not a plug
    printf("opd_chime_host_test: %s\n", failed ? "FAILED" : "ALL PASSED");
    return failed != 0;
}
