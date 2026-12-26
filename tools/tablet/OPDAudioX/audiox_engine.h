// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors.
//
// Runtime OplusAudioX DSP engine using native MNN and user-supplied
// liboplus_audiox.so, SPK_*_lvl*.bin, and SPAT_AUDIOX_ROOMMODEL_*_SPK.bin.

#ifndef OPD_AUDIOX_ENGINE_H
#define OPD_AUDIOX_ENGINE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Stock OplusAudioX scene IDs (verified from libOplusAudioxAidl.so path table)
typedef enum {
    AUDIOX_SCENE_COMMON = 0,
    AUDIOX_SCENE_MOVIE  = 1,
    AUDIOX_SCENE_MUSIC  = 2,
    AUDIOX_SCENE_GAME1  = 3,
    AUDIOX_SCENE_GAME2  = 4,
    AUDIOX_SCENE_VOICE  = 5,
    AUDIOX_SCENE_COUNT  = 6,
} AudioxScene;

// Stock OplusAudioX device IDs
typedef enum {
    AUDIOX_DEV_SPEAKER = 0,
} AudioxDevice;

enum {
    AUDIOX_SAMPLE_RATE  = 48000,
    AUDIOX_CHANNELS     = 2,
    AUDIOX_BLOCK_FRAMES = 480, // 10 ms @ 48 kHz (exact stock process block)
};

typedef struct AudioxEngine AudioxEngine;

// Map stock Android 0..16 volume index to parameter level 1..5
// (verbatim from libOplusAudioxAidl.so @0x9a4fc).
int audiox_vol_index_to_level(int vol_idx);

// Parse scene name ("common", "movie", "music", "game1", "game2", "voice").
// Returns -1 on unknown name.
int audiox_parse_scene(const char *name);
const char *audiox_scene_name(AudioxScene scene);

// Create and initialize an OplusAudioX engine from `fw_dir`, which must contain
// lib64/liboplus_audiox.so, etc/audio/audiox_param/SPK_*_lvl*.bin,
// and etc/spatializer/SPAT_AUDIOX_ROOMMODEL_{MUSIC,MOVIE}_SPK.bin.
AudioxEngine *audiox_engine_create(const char *fw_dir, AudioxScene scene, int vol_idx, int verbose);

void audiox_engine_destroy(AudioxEngine *eng);

// Query loaded library version (e.g. 0x25122401).
uint32_t audiox_engine_version(const AudioxEngine *eng);

// Switch scene and/or volume index (0..16) + gain_db (<= 0.0f, 0.0f = full scale).
// Automatically reloads SPK_<SCENE>_lvl<1..5>.bin + room model when needed.
int audiox_engine_configure(AudioxEngine *eng, AudioxScene scene, int vol_idx, float gain_db);

// Enable or bypass processing (1 = active, 0 = transparent pass-through).
void audiox_engine_set_enabled(AudioxEngine *eng, int enabled);
int  audiox_engine_is_enabled(const AudioxEngine *eng);

// Process exactly AUDIOX_BLOCK_FRAMES (480) stereo interleaved int16 frames.
int audiox_engine_process_i16_480(AudioxEngine *eng, const int16_t *in_lr, int16_t *out_lr);

// Process exactly AUDIOX_BLOCK_FRAMES (480) stereo interleaved float32 frames ([-1, 1]).
int audiox_engine_process_f32_480(AudioxEngine *eng, const float *in_lr, float *out_lr);

#ifdef OPD_AUDIOX_HOST_TEST
// Test seam compiled only into the host test. When non-NULL, it replaces the
// DSP reinit call and its return value becomes the configure() result.
extern int (*audiox_engine_test_fail_reinit)(void *spat_obj);
#endif

#ifdef __cplusplus
}
#endif

#endif // OPD_AUDIOX_ENGINE_H
