// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of Opd2515SleepGuard.h against a model of the hypervisor's watchdog and of the secure world. The models follow Linux gunyah_wdt.c,
// qcom_scm.c and what was seen on the tablet (2026-12-25): "off" is refused when it is off, a bite with the dump left on ends in a dark tablet.
#include "../board/opd2515/package/Opd2515SleepGuard.h"

#include <cstdio>
#include <initializer_list>
#include <vector>

using namespace opd2515_sleep_dog;

static int gFail = 0;
#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++gFail; } } while (0)

struct Hypervisor {
    bool there = true, on = false, refuseTime = false, refuseOn = false, liesOn = false, sticks = false, mute = false;
    uint64_t time = 0, now = 0, pinged = 0;
    Answer operator()(uint32_t fn, uint64_t a, uint64_t b) {
        if (!there) return {-1, 0, 0};
        switch (fn) {
        case 0x86000005u:
            if (a == 2u) { if (!on) return {-3, 0, 0}; if (sticks) return {0, 0, 0}; on = false; return {0, 0, 0}; }
            if (a == 3u) { if (refuseOn) return {-3, 0, 0}; if (!liesOn) on = true; pinged = now; return {0, 0, 0}; }
            return {-2, 0, 0};
        case 0x86000006u: if (mute) return {-3, 0, 0}; return {0, on ? 3u : 2u, now - pinged};
        case 0x86000007u: if (!on) return {-3, 0, 0}; pinged = now; return {0, 0, 0};
        case 0x86000008u: CHECK(a == b && a <= 0x8000u); if (refuseTime || on) return {-3, 0, 0}; time = a; return {0, 0, 0};
        default: CHECK(false); return {-1, 0, 0};
        }
    }
};

struct SecureWorld {
    uint64_t mode = 0x10u, sdi = 1u;                    // what the boot firmware of this tablet leaves
    int failsAt = -1, calls = 0;
    bool ignoresWrite = false, sdiSaysNo = false;
    std::vector<uint32_t> fns;
    Secure operator()(uint32_t svc, uint32_t cmd, uint32_t count, uint64_t a, uint64_t b) {
        fns.push_back((1u << 30) | (2u << 24) | (svc << 8) | cmd);
        if (calls++ == failsAt) return {-12, 0};
        if (svc == 5u) {
            CHECK(a == 0x01fd9000u && count == (cmd == 1u ? 1u : 2u));
            if (cmd == 1u) return {0, mode};
            if (!ignoresWrite) mode = b;
            return {0, 0};
        }
        CHECK(svc == 1u && cmd == 9u && count == 2u && a == 1u && b == 0u);
        if (sdiSaysNo) return {0, 1};
        sdi = 0u;
        return {0, 0};
    }
    bool biteRestarts() const { return (mode & 0x31u) == 0u && sdi == 0u; }
};

static void testDumpOff() {
    for (uint64_t mode : {0x10ull, 0x30ull, 0x01ull, 0x31ull, 0x00ull, 0xabcd0010ull}) {
        SecureWorld w;
        w.mode = mode;
        CHECK(dumpOff(w) && w.biteRestarts() && (w.mode & ~0x31ull) == (mode & ~0x31ull));   // the other bits belong to others
        CHECK((w.fns == std::vector<uint32_t>{0x42000501u, 0x42000502u, 0x42000501u, 0x42000109u}));
    }
    for (int call = 0; call < 4; ++call) { SecureWorld w; w.failsAt = call; CHECK(!dumpOff(w)); }
    { SecureWorld w; w.ignoresWrite = true; CHECK(!dumpOff(w)); }
    { SecureWorld w; w.sdiSaysNo = true; CHECK(!dumpOff(w)); }
    // whatever goes wrong: never "off" while a bite would stop in the dump
    for (int call = -1; call < 4; ++call) for (int bits = 0; bits < 4; ++bits) {
        SecureWorld w;
        w.failsAt = call;
        w.ignoresWrite = (bits & 1) != 0;
        w.sdiSaysNo = (bits & 2) != 0;
        const bool off = dumpOff(w);
        CHECK(!off || w.biteRestarts());
    }
}

static void testArmAndStop() {
    { Hypervisor h; CHECK(arm(h) == 0 && h.on && h.time == 30000u && running(h)); h.now = 5000; CHECK(stop(h) && !h.on && stop(h)); }
    { Hypervisor h; h.on = true; h.now = 29000; CHECK(arm(h) == 0 && h.pinged == 29000); }   // it runs already (somebody else's): a full time from now
    { Hypervisor h; h.refuseTime = true; CHECK(arm(h) != 0 && !h.on); }
    { Hypervisor h; h.refuseOn = true; CHECK(arm(h) != 0 && !h.on); }
    { Hypervisor h; h.liesOn = true; CHECK(arm(h) == kDoesNotRun && !h.on); }
    { Hypervisor h; h.mute = true; CHECK(arm(h) == kDoesNotRun && !h.on); }                  // no state to read: not left running
    { Hypervisor h; h.there = false; CHECK(arm(h) != 0 && stop(h) && !running(h)); }
    { Hypervisor h; CHECK(arm(h) == 0); h.sticks = true; CHECK(!stop(h)); }                  // says yes and runs on: then it has to be fed
    CHECK(kPingS * 1000u * 2u < kBiteMs);
}

static void testFeeder() {
    volatile uint32_t fed = 0u;
    int starts = 0;
    CHECK(!feedWith(fed, [&] { ++starts; return false; }) && fed == 0u);   // no thread to be had: said so, not taken for fed
    CHECK(feedWith(fed, [&] { ++starts; return true; }) && fed == 1u);     // another wake in time gets one
    CHECK(feedWith(fed, [&] { ++starts; return true; }) && starts == 2);   // it runs: no second one
}

int main() {
    testDumpOff();
    testArmAndStop();
    testFeeder();
    if (gFail) { std::fprintf(stderr, "sleep_guard_host_test: %d failure(s)\n", gFail); return 1; }
    std::printf("sleep_guard_host_test: ALL PASSED (no watchdog while a bite would end in the memory dump, state read back)\n");
    return 0;
}
