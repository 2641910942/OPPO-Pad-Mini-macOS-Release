// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for the hang watchdog (Opd2515DogProto.h) against a model of the hypervisor's side.
// Expected values: Linux drivers/watchdog/gunyah_wdt.c (function numbers 5..8, enable = BIT(1)|BIT(0), disable = BIT(1),
// time since the last ping in the third register, times are 16-bit numbers of ms and those above 0x8000 are reserved) and the
// SMC Calling Convention (Arm DEN0028: fast call, SMC32, owner 6). Control value of a running watchdog read on the tablet: 0x80000001.
#include <cstdio>
#include <cstdlib>
#include "Opd2515DogProto.h"

using namespace opd2515_dog;

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        std::exit(1); \
    } \
} while (0)

static constexpr uint32_t hypCall(uint32_t number) { return (1u << 31) | (6u << 24) | number; }

struct Hypervisor {
    bool there = true, takesPings = true, stays = false, on = false, bitten = false;
    uint64_t biteMs = 0, sinceMs = 0;
    unsigned calls = 0;
    int32_t muteRc = 0;             // not 0: answers this and does not tell its state
    bool ignores = false;           // "off" answers 0 and does nothing
    uint64_t lateOnce = 0;
    bool refuses = false;           // cannot be switched on any more
    Answer operator()(uint32_t fn, uint64_t a1, uint64_t a2) {
        ++calls;
        if (!there) return { -1, 0, 0 };
        if (fn == hypCall(5) && a1 == 2u && ignores) return { 0, 0, 0 };
        if (fn == hypCall(5) && a1 == 3u && refuses) return { 1, 0, 0 };
        if (fn == hypCall(5)) {
            if (a1 == 3u) { if (biteMs == 0) return { 1, 0, 0 }; on = true; return { 0, 0, 0 }; }   // Linux does not say that this restarts the time: the worse case
            if (a1 == 2u) { const bool was = on && !stays; on = on && stays; return { was ? 0 : 1, 0, 0 }; }
            return { 1, 0, 0 };
        }
        if (fn == hypCall(6) && muteRc) return { muteRc, 0, 0 };
        if (fn == hypCall(6) && lateOnce) { sinceMs += lateOnce; lateOnce = 0; }
        if (fn == hypCall(6)) return { 0, on ? 0x80000001u : 0x80000000u, sinceMs };
        if (fn == hypCall(7)) { if (takesPings) sinceMs = 0; return { on ? 0 : 1, 0, 0 }; }
        if (fn == hypCall(8)) { if (on || a1 == 0 || a2 < a1 || a2 > 0x8000u) return { 1, 0, 0 }; biteMs = a2; return { 0, 0, 0 }; }
        return { -1, 0, 0 };
    }
    void pass(uint64_t ms) { if (on) { sinceMs += ms; if (sinceMs >= biteMs) bitten = true; } }
};

static void testArmAndBite() {
    Hypervisor h;
    CHECK(arm(h) == 0 && h.on);
    h.pass(29999u);
    CHECK(!h.bitten);
    h.pass(1u);
    CHECK(h.bitten);          // nobody fed it: 30 s, not more

    Hypervisor off;
    CHECK(arm(off) == 0 && stop(off) && !off.on);
    off.pass(3600000u);
    CHECK(!off.bitten);
}

static void testTakesOverTheEarlyOne() {
    Hypervisor h;             // armed by the kernel's first instructions, the drivers come up 25 s later
    h.biteMs = 30000u;
    h.on = true;
    h.pass(25000u);
    CHECK(arm(h) == 0);
    h.pass(kFeedMs);
    CHECK(h.on && !h.bitten);
}

static void testFeeding() {
    Hypervisor h;
    CHECK(arm(h) == 0);
    for (unsigned i = 0; i < 360u; ++i) {
        h.pass(kFeedMs);
        CHECK(!h.bitten && feed(h));
    }
    h.pass(2u * kFeedMs);     // a feeder that is late by a round is no hang
    CHECK(!h.bitten && feed(h));
}

static void testCannotBeFed() {
    Hypervisor deaf;
    CHECK(arm(deaf) == 0);
    deaf.takesPings = false;  // answers 0, but the time runs on
    deaf.pass(kFeedMs);
    CHECK(!feed(deaf));

    Hypervisor stopped;       // somebody else switched it off
    CHECK(arm(stopped) == 0);
    stopped.on = false;
    CHECK(!feed(stopped));

    Hypervisor stubborn;      // cannot be set again while the early one runs: it still has to be fed
    CHECK(arm(stubborn) == 0);
    stubborn.stays = true;
    CHECK(arm(stubborn) != 0 && stubborn.on);
    for (unsigned i = 0; i < 12u; ++i) {
        stubborn.pass(kFeedMs);
        CHECK(!stubborn.bitten && feed(stubborn));
    }

    Hypervisor none;
    none.there = false;
    CHECK(arm(none) != 0 && !none.on && !feed(none));
}

// The whole life: what the kernel's first instructions left, the driver's start, then rounds for an hour.
static bool threadRuns() { return true; }
static bool noThread() { return false; }

static void testNeverLeftAlone() {
    struct Case { bool early, isMentioned, wanted, stays; uint32_t mode; };
    const Case cases[] = {
        { true,  true,  true,  false, 1u },   // opd-dog=1
        { true,  true,  false, false, 0u },   // armed, but the kernel's own reading says no: off, not left running
        { true,  true,  false, true,  1u },   // the same, and it cannot be switched off: fed
        { false, true,  true,  false, 0u },   // wanted, but not armed at the start (opd-dog=0x1): the memory dump is still on, a bite would stay dark
        { false, true,  false, false, 0u },   // opd-dog=0
        { false, false, true,  false, 0u },   // built into the kernel, not in the boot arguments
    };
    for (const Case &c : cases) {
        Hypervisor h;
        if (c.early) { h.biteMs = 30000u; h.on = true; h.stays = c.stays; h.pass(5000u); }
        Dog dog = {};
        dog.start(h, threadRuns, c.isMentioned, c.wanted);
        CHECK(dog.mode == c.mode && h.on == (c.mode != 0u) && dog.allowed == (c.early && c.wanted));
        for (unsigned i = 0; i < 360u; ++i) { CHECK(dog.round(h)); h.pass(kFeedMs); CHECK(!h.bitten); }
    }
    Hypervisor quiet;                         // without the argument: not one call, however long it runs
    Dog dog = {};
    dog.start(quiet, threadRuns, false, false);
    for (unsigned i = 0; i < 360u; ++i) CHECK(dog.round(quiet));
    CHECK(quiet.calls == 0u);

    Hypervisor deaf;                          // pings stop arriving later on: switched off in time
    deaf.biteMs = 30000u; deaf.on = true;
    Dog late = {};
    late.start(deaf, threadRuns, true, true);
    deaf.takesPings = false;
    deaf.pass(kFeedMs);
    CHECK(!late.round(deaf) && late.mode == 0u && !deaf.on);

    Hypervisor test;                          // `dog 2`: not fed on purpose
    test.biteMs = 30000u; test.on = true;
    Dog hungry = {};
    hungry.start(test, threadRuns, true, true);
    CHECK(hungry.ask(test, "2") && hungry.mode == 2u);
    for (unsigned i = 0; i < 3u; ++i) { CHECK(hungry.round(test)); test.pass(kFeedMs); }
    CHECK(test.bitten);

    Hypervisor alone;                         // no thread to feed it: off, and the console cannot switch it on either
    alone.biteMs = 30000u; alone.on = true;
    Dog single = {};
    single.start(alone, noThread, true, true);
    CHECK(!alone.on && single.mode == 0u && !single.allowed && !single.ask(alone, "1") && !alone.on);

    Hypervisor mute;                          // "off" is refused and nothing is known: fed as well as it goes, not taken for off
    mute.biteMs = 30000u; mute.on = true; mute.stays = true; mute.muteRc = 1;
    Dog blind = {};
    blind.start(mute, threadRuns, true, true);
    for (unsigned i = 0; i < 360u; ++i) { (void)blind.round(mute); mute.pass(kFeedMs); CHECK(!mute.bitten); }

    Hypervisor held;                          // the thread was held up for 6 s between ping and answer, once: no reason to give up
    held.biteMs = 30000u; held.on = true;
    Dog calm = {};
    calm.start(held, threadRuns, true, true);
    held.lateOnce = 6000u;
    CHECK(calm.round(held) && calm.mode == 1u && held.on);

    Hypervisor liar;                          // "off" answers well and changes nothing: the state counts, and it is fed
    liar.biteMs = 30000u; liar.on = true; liar.ignores = true;
    Dog wary = {};
    wary.start(liar, threadRuns, true, false);
    CHECK(liar.on && wary.mode == 1u);
    for (unsigned i = 0; i < 360u; ++i) { (void)wary.round(liar); liar.pass(kFeedMs); CHECK(!liar.bitten); }

    Hypervisor gone;                          // "off" is refused, then the state answers "no such call" although it runs
    gone.biteMs = 30000u; gone.on = true; gone.stays = true; gone.muteRc = -1;
    CHECK(!stop(gone));

    Hypervisor dumb;                          // pings without effect and no state any more: off, not a restart every 30 s
    dumb.biteMs = 30000u; dumb.on = true;
    Dog safe = {};
    safe.start(dumb, threadRuns, true, true);
    CHECK(safe.mode == 1u);
    dumb.takesPings = false; dumb.muteRc = 1;
    for (unsigned i = 0; i < 360u; ++i) { (void)safe.round(dumb); dumb.pass(kFeedMs); CHECK(!dumb.bitten); }
    CHECK(safe.mode == 0u && !dumb.on);

    Hypervisor shared;                        // sleeps take the timer and switch it off afterwards: started again each time
    shared.biteMs = 30000u; shared.on = true;
    Dog turns = {};
    turns.start(shared, threadRuns, true, true);
    for (unsigned night = 0; night < 50u; ++night) {
        CHECK(turns.round(shared) && shared.on);
        shared.pass(kFeedMs);
        CHECK(arm(shared) == 0);              // the sleep's guard
        const unsigned before = shared.calls;
        CHECK(turns.round(shared, true) && turns.round(shared, true) && shared.calls == before);   // no meal: a hang now has to bite
        shared.pass(20000u);
        CHECK(!shared.bitten && stop(shared) && !shared.on);
        shared.pass(60000u);
        CHECK(turns.round(shared) && turns.mode == 1u && shared.on);
        shared.pass(kFeedMs);
    }
    CHECK(arm(shared) == 0);
    for (unsigned i = 0; i < 4u; ++i) { CHECK(turns.round(shared, true)); shared.pass(kFeedMs); }
    CHECK(shared.bitten);                     // the sleep hangs on its way up

    Hypervisor stiff;                         // it cannot be started again: three tries, then the driver gives up and says so
    stiff.biteMs = 30000u; stiff.on = true;
    Dog tries = {};
    tries.start(stiff, threadRuns, true, true);
    CHECK(stop(stiff));
    stiff.refuses = true;
    unsigned rounds = 0;
    while (rounds < 10u && tries.round(stiff)) ++rounds;
    CHECK(rounds == 2u && tries.mode == 0u && !stiff.on);

    CHECK(mentioned("cpus=8 opd-dog=0", 1024u) && mentioned("opd-dog", 1024u) && mentioned("a opd-dog=0x1 b", 1024u));
    CHECK(!mentioned("", 1024u) && !mentioned("cpus=8 opd-do", 1024u));
    const char full[7] = { 'o', 'p', 'd', '-', 'd', 'o', 'g' };   // no terminating zero
    CHECK(mentioned(full, 7u) && !mentioned(full, 6u));
}

int main() {
    testArmAndBite();
    testTakesOverTheEarlyOne();
    testFeeding();
    testCannotBeFed();
    testNeverLeftAlone();
    std::printf("dog_host_test: ALL PASS (5/5 suites)\n");
    return 0;
}
