// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef OPD_AUDIOX_PRESET_H
#define OPD_AUDIOX_PRESET_H

#include "audiox_engine.h"

// Only a change within the same SPK file may retain the current DSP object.
// A different preset can enable AIDE after the previous preset closed its model.
static inline int audiox_can_reuse_preset(int configured, AudioxScene active, int level,
                                         AudioxScene requested, int volume) {
    return configured && active == requested && level == audiox_vol_index_to_level(volume);
}

#endif
