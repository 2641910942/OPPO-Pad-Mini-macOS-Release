// SPDX-License-Identifier: BSD-2-Clause-Patent
// Votes that several blocks share: the supply rails mmcx.lvl (logic of display, video and camera), mxc.lvl and mx.lvl (memories, mx also while the
// Wi-Fi core starts), and the bus vote MM1, the way of the camera and of the video core to the memory. RPMh keeps one vote of this processor for
// each, so the last writer wins: what one block no longer needs may only go when no other needs it. Every block says what it needs, the highest is
// voted (opd2515_rail_need, opd2515_mm1_need in Opd2515Rproc.cpp).
#pragma once
#include <stdint.h>

namespace opd2515_rails {

enum Client : uint32_t { kVideo = 0, kCamera, kWifi, kClients };
enum Rail : uint32_t { kMx = 0, kMxc, kMmcx, kRails };

// RPMh levels (qcom,rpmh-regulator-levels.h of the published kernel)
constexpr uint32_t kNom = 256u, kNomL1 = 320u, kTurbo = 384u;

// The display runs on what the boot firmware left and asks for nothing itself. Nobody can take these two rails lower than what it is known to work
// at, neither with a smaller need nor by leaving. A rail that nobody has asked for yet is left alone.
constexpr uint32_t kFloor[kRails] = {0u, kNom, kNom};

struct Rails {
    uint32_t need[kClients][kRails];
    uint32_t low[kRails], high[kRails];     // what RPMh has been asked for: the same, unless an answer got lost. 0: nothing yet

    constexpr uint32_t want(uint32_t rail) const {
        uint32_t top = 0u;
        for (uint32_t c = 0u; c < kClients; ++c) if (need[c][rail] > top) top = need[c][rail];
        return top;
    }

    // What `client` needs from now on. vote(rail, level) is called for each rail that has to change: up first mx, mxc, mmcx, then down mmcx, mxc, mx.
    // mxc carries the memories of the logic on mmcx: it is never lowered as long as mmcx may be higher, and mmcx not raised before it. vote returns 0
    // when RPMh has answered; if not,
    // either may be true, and the next call asks again. Returns the last error of a rail that `client` needs, else 0.
    template <typename Vote>
    int set(uint32_t client, uint32_t mmcx, uint32_t mxc, uint32_t mx, Vote vote) {
        need[client][kMmcx] = mmcx;
        need[client][kMxc] = mxc > mmcx ? mxc : mmcx;
        need[client][kMx] = mx;
        int rc = 0;
        for (uint32_t i = 0u; i < 2u * kRails; ++i) {
            const bool up = i < kRails;
            const uint32_t rail = up ? i : 2u * kRails - 1u - i;
            uint32_t level = want(rail);
            const bool wanted = level != 0u;
            if (level < kFloor[rail]) level = kFloor[rail];
            if (up ? !wanted || level <= low[rail] : level >= high[rail]) continue;
            if (!up && rail == kMxc && high[kMmcx] > level) continue;
            if (up && rail == kMmcx && low[kMxc] < level) continue;     // mxc gave no answer: the logic stays where it is, and `rc` says so
            const int r = vote(rail, level);
            if (r == 0) {
                low[rail] = high[rail] = level;
                continue;
            }
            if (level < low[rail]) low[rail] = level;
            if (level > high[rail]) high[rail] = level;
            if (need[client][rail] != 0u) rc = r;
        }
        return rc;
    }
};

// MM1 is a switch, not an amount. The words are those the two drivers have always sent; 0 comes without the commit bit.
constexpr uint32_t kMm1On = (1u << 30) | (1u << 29) | 1u, kMm1Off = 0u;
struct Switch {
    uint32_t users;     // a bit for each client
    bool     on;        // asked for, and not taken back for sure

    // `client` needs it, or no more: "on" is voted at every start, "off" when the last one has left.
    template <typename Vote>
    int set(uint32_t client, bool needed, Vote vote) {
        users = needed ? users | 1u << client : users & ~(1u << client);
        if (!needed && (users != 0u || !on)) return 0;
        const int r = vote(needed ? kMm1On : kMm1Off);
        on = needed || r != 0;
        return r;
    }
};

}  // namespace opd2515_rails
