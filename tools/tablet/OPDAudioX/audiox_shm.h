// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors.
//
// Lock-free shared-memory PCM & volume ring between OPDAudioX.driver
// (CoreAudio AudioServerPlugIn running inside coreaudiod) and opd-audioxd
// (isolated userspace daemon hosting the AArch64 OplusAudioX ELF engine).

#ifndef OPD_AUDIOX_SHM_H
#define OPD_AUDIOX_SHM_H

#include <stdint.h>

#define OPD_AUDIOX_SHM_PATH     "/tmp/opd-audiox-shm.v1"
#define OPD_AUDIOX_CTRL_PATH    "/tmp/opd-audiox.conf"
#define OPD_AUDIOX_STATUS_PATH  "/tmp/opd-audiox.status"
#define OPD_AUDIOX_SHM_MAGIC    0x4F504458u // 'OPDX'
#define OPD_AUDIOX_SHM_VERSION  1u

#define OPD_AUDIOX_SAMPLE_RATE  48000u
#define OPD_AUDIOX_CHANNELS     2u
#define OPD_AUDIOX_RING_FRAMES  16384u // power of 2 (~341 ms @ 48 kHz)
#define OPD_AUDIOX_RING_MASK    (OPD_AUDIOX_RING_FRAMES - 1u)

#define OPD_AUDIOX_PLUGIN_UID   "org.unixnu.opd2515.audiox.speaker"
#define OPD_AUDIOX_PLUGIN_NAME  "OPPO Pad Mini Speakers (OplusAudioX)"

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t ring_frames;
    uint32_t reserved0;

    // Producer (OPDAudioX.driver) updates write_frames & io_running
    _Atomic uint64_t write_frames;
    _Atomic uint32_t io_running;
    _Atomic uint32_t io_gen;

    // Consumer (opd-audioxd) updates read_frames & daemon_alive_us
    _Atomic uint64_t read_frames;
    _Atomic uint64_t daemon_alive_us;

    // Volume & mute from macOS Volume +/- keys -> mirrored to real Speaker + lvl1..5
    _Atomic uint32_t vol_scalar_bits; // IEEE-754 float32 in [0.0f, 1.0f]
    _Atomic uint32_t muted;           // 0 or 1
    _Atomic uint32_t vol_seq;         // increments on any volume/mute change
    uint32_t pad[7];

    // Stereo float32 interleaved ring: OPD_AUDIOX_RING_FRAMES * 2 floats
    float pcm[OPD_AUDIOX_RING_FRAMES * OPD_AUDIOX_CHANNELS];
} OpdAudioxShm;

#endif // OPD_AUDIOX_SHM_H
