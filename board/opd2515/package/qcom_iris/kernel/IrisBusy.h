// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// How long the video core had something to do, over all sessions together: an input and a buffer for the result inside
// (noteBusy in IrisMedia.cpp). The choice of the clock level lives from it (Opd2515VideoScale.h).
#pragma once
#include <stdint.h>

namespace iris {

struct Busy {
    bool     on = false;
    uint64_t since = 0, sum = 0;      // in ticks of whatever clock the caller reads
    void set(bool something, uint64_t now) {
        if (something == on) return;
        if (on && now > since) sum += now - since;
        on = something;
        since = now;
    }
    uint64_t total(uint64_t now) const { return sum + (on && now > since ? now - since : 0u); }
};

} // namespace iris
