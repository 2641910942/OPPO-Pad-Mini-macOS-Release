// SPDX-License-Identifier: BSD-2-Clause-Patent
// Votes that the camera, the video core and the start of the Wi-Fi core share (Opd2515Rails.h). RPMh is played here: one vote per rail, the last
// writer wins; an answer may get lost, whether the vote was taken or not.
#include <cstdio>
#include <vector>
#include "../board/opd2515/package/Opd2515Rails.h"
using namespace opd2515_rails;

static int gBad, gAll;
static void check(bool ok, const char *what) { ++gAll; if (!ok) { ++gBad; std::printf("FAIL: %s\n", what); } }

struct Rpmh {
    static constexpr uint32_t kBoot = 9999u;            // what the boot firmware asked for: not known to the drivers
    uint32_t level[kRails] = {kBoot, kBoot, kBoot}, mm1 = 7u;
    std::vector<uint32_t> order;
    int lost = -1;              // no answer for this rail (kRails: for MM1)
    bool taken = false;         // but it was taken
    bool memoryBelowLogic = false;
    Rails rails = {};
    Switch bus = {};

    int rail(uint32_t client, uint32_t mmcx, uint32_t mxc, uint32_t mx) {
        return rails.set(client, mmcx, mxc, mx, [&](uint32_t r, uint32_t want) {
            order.push_back(r);
            if (static_cast<int>(r) != lost || taken) level[r] = want;
            if (level[kMxc] < level[kMmcx] && level[kMmcx] != kBoot) memoryBelowLogic = true;
            return static_cast<int>(r) == lost ? -60 : 0;
        });
    }
    int busNeed(uint32_t client, bool on) {
        return bus.set(client, on, [&](uint32_t word) {
            if (lost != kRails || taken) mm1 = word;
            return lost == kRails ? -60 : 0;
        });
    }
    // What the drivers do
    int video() { busNeed(kVideo, true); return rail(kVideo, 256u, 256u, 0u); }
    int cameraOn() { busNeed(kCamera, true); return rail(kCamera, 320u, 320u, 320u); }
    void cameraOff() { busNeed(kCamera, false); rail(kCamera, 0u, 0u, 0u); }
    void wifi(bool on) { rail(kWifi, 0u, 0u, on ? 384u : 0u); }
    bool is(uint32_t mmcx, uint32_t mxc, uint32_t mx) const { return level[kMmcx] == mmcx && level[kMxc] == mxc && level[kMx] == mx; }
};

static void testAlone() {
    {
        Rpmh p;
        p.wifi(true);
        check(p.is(Rpmh::kBoot, Rpmh::kBoot, 384u), "the Wi-Fi core asks for mx only");
        p.wifi(false);
        check(p.is(Rpmh::kBoot, Rpmh::kBoot, 0u), "and hands it over");
    }
    {
        Rpmh p;
        check(p.video() == 0 && p.is(256u, 256u, Rpmh::kBoot) && p.mm1 == 0x60000001u, "the video core: its two rails and the bus");
        const size_t n = p.order.size();
        p.video();
        check(p.order.size() == n, "said twice is voted once");
    }
    {
        Rpmh p;
        check(p.cameraOn() == 0 && p.is(320u, 320u, 320u) && p.mm1 == 0x60000001u, "the camera");
        check(p.order == std::vector<uint32_t>({kMx, kMxc, kMmcx}), "up: the memories first");
        p.order.clear();
        p.cameraOff();
        check(p.is(256u, 256u, 0u) && p.mm1 == 0u, "gives back what it asked for, down to what the display works at");
        check(p.order == std::vector<uint32_t>({kMmcx, kMxc, kMx}), "down: the logic first");
        p.cameraOn();
        check(p.is(320u, 320u, 320u) && p.mm1 == 0x60000001u && !p.memoryBelowLogic, "and the next start");
    }
}

static void testTogether() {
    {
        Rpmh p;
        p.video();
        p.cameraOn();
        p.cameraOff();
        check(p.mm1 == 0x60000001u && p.is(256u, 256u, 0u), "the camera leaves the video core what it needs");
    }
    {
        Rpmh p;
        p.cameraOn();
        p.video();
        check(p.is(320u, 320u, 320u), "a video that starts meanwhile takes nothing from the camera");
        p.busNeed(kVideo, false);
        p.rail(kVideo, 0u, 0u, 0u);
        check(p.is(320u, 320u, 320u) && p.mm1 == 0x60000001u, "nor one that ends");
        p.cameraOff();
        check(p.is(256u, 256u, 0u) && p.mm1 == 0u, "the last one gives everything back");
        p.mm1 = 7u;
        p.busNeed(kVideo, false);
        p.busNeed(kCamera, false);
        check(p.mm1 == 7u, "and nobody says it again");
    }
    {
        Rpmh p;
        p.wifi(true);
        p.cameraOn();
        check(p.is(320u, 320u, 384u), "the camera does not lower mx under a Wi-Fi core that starts");
        p.cameraOff();
        check(p.is(256u, 256u, 384u), "nor take it away");
        p.cameraOn();
        p.wifi(false);
        check(p.is(320u, 320u, 320u), "and the other way round");
    }
    {
        Rpmh p;
        p.cameraOn();
        p.rail(kWifi, 0u, 0u, 64u);
        check(p.is(320u, 320u, 320u), "the highest counts, not the last");
    }
    {
        Rpmh p;     // logic that asks for more than its memories
        p.rail(kVideo, 320u, 256u, 0u);
        check(p.is(320u, 320u, Rpmh::kBoot), "the memories go up with the logic");
    }
}

// The video core at a low clock needs less than the display on the same rails
static void testDisplayStays() {
    for (const uint32_t level : {56u, 64u, 128u, 192u}) {
        Rpmh p;
        p.video();
        const size_t n = p.order.size();
        p.rail(kVideo, level, level, 0u);
        check(p.is(256u, 256u, Rpmh::kBoot) && p.order.size() == n, "a slower video core does not take the display's supply");
        p.cameraOn();
        check(p.is(320u, 320u, 320u), "the camera beside it");
        p.cameraOff();
        check(p.is(256u, 256u, 0u), "and gone again");
        p.rail(kVideo, 384u, 384u, 0u);
        check(p.is(384u, 384u, 0u), "a faster one is served");
        p.rail(kVideo, level, level, 0u);
        p.rail(kVideo, 0u, 0u, 0u);
        check(p.is(256u, 256u, 0u) && !p.memoryBelowLogic, "nor when it goes off");
        Rpmh q;
        q.rail(kVideo, level, level, 0u);
        check(q.is(256u, 256u, Rpmh::kBoot), "not as the first one to ask either");
    }
}

static void testLostAnswers() {
    for (const bool taken : {false, true}) {
        for (int lost = 0; lost <= static_cast<int>(kRails); ++lost) {
            Rpmh p;     // while the camera goes off
            p.video();
            p.cameraOn();
            p.lost = lost;
            p.taken = taken;
            p.cameraOff();
            p.lost = -1;
            check(!p.memoryBelowLogic, "off: the memories are never below the logic");
            Rpmh q = p;
            p.cameraOn();
            check(p.is(320u, 320u, 320u) && p.mm1 == 0x60000001u && !p.memoryBelowLogic, "the next start has everything");
            q.cameraOff();
            check(q.is(256u, 256u, 0u) && !q.memoryBelowLogic, "or it is given back later");
        }
        for (int lost = 0; lost < static_cast<int>(kRails); ++lost) {
            Rpmh p;     // while it goes on
            p.video();
            p.lost = lost;
            p.taken = taken;
            check(p.cameraOn() == -60, "on: the error is told");
            p.lost = -1;
            Rpmh q = p;
            check(p.cameraOn() == 0 && p.is(320u, 320u, 320u), "made up for at the next start");
            q.cameraOff();
            check(q.is(256u, 256u, 0u), "or off");
            check(!q.memoryBelowLogic, "in the right order");
        }
        Rpmh p;         // mx is no business of the video core
        p.wifi(true);
        p.lost = kMx;
        p.taken = taken;
        p.wifi(false);
        check(p.video() == 0, "an error of somebody else's rail does not stop the video core");
        Rpmh q;         // MM1 off
        q.cameraOn();
        q.lost = kRails;
        q.taken = taken;
        q.cameraOff();
        q.lost = -1;
        q.cameraOff();
        check(q.mm1 == 0u, "the bus is given back at the second try");
    }
}

int main() {
    testAlone();
    testTogether();
    testDisplayStays();
    testLostAnswers();
    if (gBad) { std::printf("FAIL: rails_host_test: %d of %d checks\n", gBad, gAll); return 1; }
    std::printf("PASS: rails_host_test (%d checks: camera, video and the start of the Wi-Fi core share supply rails and the memory bus)\n", gAll);
    return 0;
}
