// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdio>

#include "../board/opd2515/package/Opd2515ButtonsProto.h"

using namespace opd2515_buttons;

static constexpr uint64_t kMs = 1000000ULL;

int main() {
    // 1. Hot-Toggle First: default longPressMs == 0 (disabled) never fires RB_HALT
    {
        static_assert(kDefaultPowerLongPressMs == 0u, "RB_HALT long-press must default OFF");
        ButtonHoldState s = {};
        initButtonHoldState(s);
        (void)stepButtonTransition(s, 0u, kBtnPowerBit, 100ULL * kMs);
        assert(!checkPowerLongPress(s, 10000ULL * kMs, kDefaultPowerLongPressMs, false));
        auto rel = stepButtonTransition(s, kBtnPowerBit, 0u, 10100ULL * kMs);
        assert(rel.triggerPowerShortTap);
    }

    // 2. Screen-off guard: even with opt-in longPressMs=5000, RB_HALT never fires while screenOff==true
    {
        ButtonHoldState s = {};
        initButtonHoldState(s);
        (void)stepButtonTransition(s, 0u, kBtnPowerBit, 100ULL * kMs);
        assert(!checkPowerLongPress(s, 8000ULL * kMs, 5000u, true));
        // Still does not fire until screen is on; if released while screen off, short-tap wakes screen
        auto rel = stepButtonTransition(s, kBtnPowerBit, 0u, 8100ULL * kMs);
        assert(rel.triggerPowerShortTap);
    }

    // 3. Opt-in long press (>= 5000 ms, screen-on) fires once, suppresses short-tap, and short taps work
    {
        ButtonHoldState s = {};
        initButtonHoldState(s);

        // Short tap (< 5000 ms)
        auto r0 = stepButtonTransition(s, 0u, kBtnPowerBit, 100ULL * kMs);
        assert(r0.powerPressedEdge && !r0.triggerPowerShortTap);
        assert(!checkPowerLongPress(s, 5099ULL * kMs, 5000u, false));
        auto r1 = stepButtonTransition(s, kBtnPowerBit, 0u, 5099ULL * kMs);
        assert(r1.powerReleasedEdge && r1.triggerPowerShortTap);

        // Long press (>= 5000 ms)
        (void)stepButtonTransition(s, 0u, kBtnPowerBit, 10000ULL * kMs);
        assert(!checkPowerLongPress(s, 14999ULL * kMs, 5000u, false));
        assert(checkPowerLongPress(s, 15000ULL * kMs, 5000u, false));
        // Idempotent on subsequent ticks while held
        assert(!checkPowerLongPress(s, 15025ULL * kMs, 5000u, false));
        assert(!checkPowerLongPress(s, 20000ULL * kMs, 5000u, false));

        // Releasing after long-press must NOT toggle screen lock
        auto rel = stepButtonTransition(s, kBtnPowerBit, 0u, 20100ULL * kMs);
        assert(rel.powerReleasedEdge && !rel.triggerPowerShortTap);

        // Single-snapshot disable (0) mid-hold safely returns false without zero-threshold instant shutdown
        (void)stepButtonTransition(s, 0u, kBtnPowerBit, 21000ULL * kMs);
        assert(!checkPowerLongPress(s, 21001ULL * kMs, 0u, false));
    }

    // 4. Power + VolUp / VolDown brightness combo cancels long-press shutdown for the entire hold
    {
        ButtonHoldState s = {};
        initButtonHoldState(s);

        (void)stepButtonTransition(s, 0u, kBtnPowerBit, 100ULL * kMs);
        auto c1 = stepButtonTransition(s, kBtnPowerBit, kBtnPowerBit | kBtnVolUpBit, 300ULL * kMs);
        assert(c1.triggerBrightUp && !c1.triggerVolUpDown);
        auto c2 = stepButtonTransition(s, kBtnPowerBit | kBtnVolUpBit, kBtnPowerBit, 500ULL * kMs);
        assert(c2.triggerVolUpUp);

        assert(!checkPowerLongPress(s, 10000ULL * kMs, 5000u, false));
        auto rel = stepButtonTransition(s, kBtnPowerBit, 0u, 10100ULL * kMs);
        assert(!rel.triggerPowerShortTap);

        (void)stepButtonTransition(s, 0u, kBtnPowerBit, 11000ULL * kMs);
        auto d1 = stepButtonTransition(s, kBtnPowerBit, kBtnPowerBit | kBtnVolDownBit, 11200ULL * kMs);
        assert(d1.triggerBrightDown && !d1.triggerVolDownDown);
        (void)stepButtonTransition(s, kBtnPowerBit | kBtnVolDownBit, kBtnPowerBit, 11400ULL * kMs);
        assert(!checkPowerLongPress(s, 20000ULL * kMs, 5000u, false));
        auto relD = stepButtonTransition(s, kBtnPowerBit, 0u, 20100ULL * kMs);
        assert(!relD.triggerPowerShortTap);
    }

    // 5. Bounds clamping [0, 1000..10000 ms], backwards clock safety & 25 ms poll while powerHeld
    {
        assert(clampPowerLongPressMs(0u) == 0u);
        assert(clampPowerLongPressMs(200u) == kMinPowerLongPressMs);
        assert(clampPowerLongPressMs(20000u) == kMaxPowerLongPressMs);
        assert(clampPowerLongPressMs(5000u) == 5000u);

        ButtonHoldState s = {};
        initButtonHoldState(s);
        (void)stepButtonTransition(s, 0u, kBtnPowerBit, 1000ULL * kMs);
        assert(!checkPowerLongPress(s, 500ULL * kMs, 5000u, false));

        assert(recommendedButtonPollMs(true, true, true, true) == 15u);
        assert(recommendedButtonPollMs(false, true, true, true) == 25u);
        assert(recommendedButtonPollMs(false, false, true, true) == 150u);
        assert(recommendedButtonPollMs(false, false, false, true) == 30u);
        assert(recommendedButtonPollMs(false, false, false, false) == 25u);
    }

    // 6. Dynamic volume-key orientation: swap raw Vol+/Vol- on 90°/180° only (0°/270° pass-through)
    {
        for (uint32_t r = 0u; r < 4u; ++r) {
            assert(dynamicVolumeKeySwap(r, false) == 0u);
        }
        assert(dynamicVolumeKeySwap(0u, true) == 0u); // 0°: upper key is raw Vol+
        assert(dynamicVolumeKeySwap(1u, true) == 1u); // 90°: right key is raw Vol-
        assert(dynamicVolumeKeySwap(2u, true) == 1u); // 180°: upper key is raw Vol-
        assert(dynamicVolumeKeySwap(3u, true) == 0u); // 270°: right key is raw Vol+
        // Out-of-range quarter turns are masked to the low two bits.
        assert(dynamicVolumeKeySwap(5u, true) == 1u); // 5 & 3 = 1 (90°)
        assert(dynamicVolumeKeySwap(7u, true) == 0u); // 7 & 3 = 3 (270°)
    }

    std::puts("PASS: buttons_host_test (default-off, screenOff guard, atomic-snapshot long-press, combo cancel, bounds, 25ms poll, dynamic volume-key orientation 90°/180° ASan+UBSan)");
    return 0;
}
