// SPDX-License-Identifier: BSD-2-Clause-Patent
// Zero-kernel-dependency physical button & Power long-press shutdown state machine
// for OPPO Pad Mini (OPD2515). Shared between Opd2515Buttons.cpp and Gate C host tests.

#pragma once

#include <stdint.h>

namespace opd2515_buttons {

constexpr uint32_t kBtnPowerBit   = 1u << 0;
constexpr uint32_t kBtnVolUpBit   = 1u << 1;
constexpr uint32_t kBtnVolDownBit = 1u << 2;

// Hot-Toggle First: direct kernel RB_HALT is OFF by default so pocket/case holds or
// unsaved-document sessions are never halted unexpectedly. Opt in via `btn longpress <ms>`
// (recommended >= 5000 ms; screen-on only).
constexpr uint32_t kDefaultPowerLongPressMs = 0u;
constexpr uint32_t kMinPowerLongPressMs     = 1000u;
constexpr uint32_t kMaxPowerLongPressMs     = 10000u;

struct ButtonHoldState {
    uint32_t stableMask;
    bool     comboUsed;
    bool     longPressFired;
    bool     powerDownValid;
    uint64_t powerDownNs;
};

struct ButtonStepResult {
    bool triggerVolUpDown;
    bool triggerVolUpUp;
    bool triggerVolDownDown;
    bool triggerVolDownUp;
    bool triggerBrightUp;
    bool triggerBrightDown;
    bool triggerPowerShortTap;
    bool powerPressedEdge;
    bool powerReleasedEdge;
};

inline uint32_t clampPowerLongPressMs(uint32_t ms) {
    if (ms == 0u) return 0u;
    if (ms < kMinPowerLongPressMs) return kMinPowerLongPressMs;
    if (ms > kMaxPowerLongPressMs) return kMaxPowerLongPressMs;
    return ms;
}

inline void initButtonHoldState(ButtonHoldState &s) {
    s.stableMask     = 0u;
    s.comboUsed      = false;
    s.longPressFired = false;
    s.powerDownValid = false;
    s.powerDownNs    = 0ULL;
}

inline ButtonStepResult stepButtonTransition(ButtonHoldState &s,
                                             uint32_t prev,
                                             uint32_t now,
                                             uint64_t nowNs) {
    ButtonStepResult r = {};
    const uint32_t pressed  = now & ~prev;
    const uint32_t released = prev & ~now;
    const bool pwrHeld = (now & kBtnPowerBit) != 0u;

    s.stableMask = now;

    if (pressed & kBtnPowerBit) {
        s.comboUsed      = false;
        s.longPressFired = false;
        s.powerDownValid = true;
        s.powerDownNs    = nowNs;
        r.powerPressedEdge = true;
    }

    if (pressed & kBtnVolUpBit) {
        if (pwrHeld) {
            s.comboUsed = true;
            r.triggerBrightUp = true;
        } else {
            r.triggerVolUpDown = true;
        }
    }
    if (released & kBtnVolUpBit) {
        r.triggerVolUpUp = true;
    }

    if (pressed & kBtnVolDownBit) {
        if (pwrHeld) {
            s.comboUsed = true;
            r.triggerBrightDown = true;
        } else {
            r.triggerVolDownDown = true;
        }
    }
    if (released & kBtnVolDownBit) {
        r.triggerVolDownUp = true;
    }

    if (released & kBtnPowerBit) {
        r.powerReleasedEdge = true;
        s.powerDownValid = false;
        if (!s.comboUsed && !s.longPressFired) {
            r.triggerPowerShortTap = true;
        }
        s.comboUsed = false;
        s.longPressFired = false;
    }

    return r;
}

// Caller MUST pass a single atomic snapshot of longPressMs (avoiding TOCTOU between
// zero-check and threshold computation) and current screenOff state.
inline bool checkPowerLongPress(ButtonHoldState &s,
                                 uint64_t nowNs,
                                 uint32_t longPressMs,
                                 bool screenOff) {
    if (screenOff) return false;
    if ((s.stableMask & kBtnPowerBit) == 0u) return false;
    if (!s.powerDownValid || s.comboUsed || s.longPressFired) return false;
    const uint32_t holdMs = clampPowerLongPressMs(longPressMs);
    if (holdMs == 0u) return false;
    if (nowNs < s.powerDownNs) return false;

    const uint64_t thresholdNs = static_cast<uint64_t>(holdMs) * 1000000ULL;
    if ((nowNs - s.powerDownNs) < thresholdNs) return false;

    s.longPressFired = true;
    s.comboUsed = true;
    return true;
}

inline uint32_t recommendedButtonPollMs(bool debouncing,
                                        bool powerHeld,
                                        bool lpmSleep,
                                        bool screenOff) {
    if (debouncing) return 15u;
    if (powerHeld)  return 25u;
    if (lpmSleep)   return 150u;
    if (screenOff)  return 30u;
    return 25u;
}

// Dynamic volume-key orientation policy (CGDisplayRotation quarter turns).
// Keep the upper/right key as Vol+ by swapping raw Vol+/Vol- on 90° and 180° only;
// 0° and 270° are pass-through. Hardware-verified geometry on OPD2515:
//   0° -> 0, 90° -> 1, 180° -> 1, 270° -> 0.
inline uint32_t dynamicVolumeKeySwap(uint32_t rot, bool enabled) {
    const uint32_t r = rot & 3u;
    return (enabled && (r == 1u || r == 2u)) ? 1u : 0u;
}

} // namespace opd2515_buttons
