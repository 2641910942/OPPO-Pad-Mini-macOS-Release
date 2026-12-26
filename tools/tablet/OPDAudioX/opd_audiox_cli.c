// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors.
//
// S1 standalone CLI tool: uses native MNN and loads the user-supplied
// liboplus_audiox.so natively on macOS ARM64 and processes a 16-bit stereo WAV
// (auto-resampling 44.1 kHz -> 48 kHz if needed), reporting DSP version,
// throughput, RMS/peak, and channel delta.

#include "audiox_engine.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

typedef struct {
    uint32_t sample_rate;
    uint16_t channels;
    uint16_t bits;
    size_t   frames;
    int16_t *pcm;
} WavFile;

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static int read_wav(const char *path, WavFile *w) {
    memset(w, 0, sizeof(*w));
    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    rewind(fp);
    if (sz < 44) { fclose(fp); return -2; }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) { fclose(fp); return -3; }
    if (fread(buf, 1, (size_t)sz, fp) != (size_t)sz) { free(buf); fclose(fp); return -4; }
    fclose(fp);

    if (memcmp(buf, "RIFF", 4) != 0 || memcmp(buf + 8, "WAVE", 4) != 0) {
        free(buf);
        return -5;
    }
    size_t pos = 12;
    const uint8_t *data_ptr = NULL;
    uint32_t data_sz = 0;
    while (pos + 8 <= (size_t)sz) {
        uint32_t csz = rd32(buf + pos + 4);
        if (pos + 8 + csz > (size_t)sz) break;
        if (memcmp(buf + pos, "fmt ", 4) == 0 && csz >= 16) {
            uint16_t fmt = rd16(buf + pos + 8);
            if (fmt != 1) { free(buf); return -6; } // PCM only
            w->channels = rd16(buf + pos + 10);
            w->sample_rate = rd32(buf + pos + 12);
            w->bits = rd16(buf + pos + 22);
        } else if (memcmp(buf + pos, "data", 4) == 0) {
            data_ptr = buf + pos + 8;
            data_sz = csz;
        }
        pos += 8 + csz + (csz & 1u);
    }
    if (!data_ptr || w->channels != 2 || w->bits != 16) {
        free(buf);
        return -7;
    }
    w->frames = data_sz / 4u;
    w->pcm = (int16_t *)malloc(w->frames * 4u);
    if (!w->pcm) { free(buf); return -8; }
    memcpy(w->pcm, data_ptr, w->frames * 4u);
    free(buf);
    return 0;
}

static int write_wav(const char *path, const int16_t *pcm, size_t frames, uint32_t sr) {
    FILE *fp = fopen(path, "wb");
    if (!fp) return -1;
    uint32_t data_sz = (uint32_t)(frames * 4u);
    uint8_t hdr[44];
    memcpy(hdr, "RIFF", 4);
    wr32(hdr + 4, 36u + data_sz);
    memcpy(hdr + 8, "WAVEfmt ", 8);
    wr32(hdr + 16, 16u);
    wr16(hdr + 20, 1u);
    wr16(hdr + 22, 2u);
    wr32(hdr + 24, sr);
    wr32(hdr + 28, sr * 4u);
    wr16(hdr + 32, 4u);
    wr16(hdr + 34, 16u);
    memcpy(hdr + 36, "data", 4);
    wr32(hdr + 40, data_sz);
    fwrite(hdr, 1, 44, fp);
    fwrite(pcm, 4, frames, fp);
    fclose(fp);
    return 0;
}

// Simple linear resampler to 48 kHz for S1 CLI testing (e.g. 44.1 kHz WAV)
static int16_t *resample_to_48k(const int16_t *in, size_t in_frames, uint32_t in_sr, size_t *out_frames) {
    if (in_sr == 48000u) {
        int16_t *cp = (int16_t *)malloc(in_frames * 4u);
        memcpy(cp, in, in_frames * 4u);
        *out_frames = in_frames;
        return cp;
    }
    size_t nf = (size_t)((double)in_frames * 48000.0 / (double)in_sr);
    int16_t *out = (int16_t *)malloc(nf * 4u);
    double step = (double)in_sr / 48000.0;
    for (size_t i = 0; i < nf; i++) {
        double src = i * step;
        size_t i0 = (size_t)src;
        size_t i1 = (i0 + 1 < in_frames) ? i0 + 1 : in_frames - 1;
        double f = src - (double)i0;
        for (int c = 0; c < 2; c++) {
            double v = in[i0 * 2 + c] * (1.0 - f) + in[i1 * 2 + c] * f;
            int iv = (int)llround(v);
            if (iv > 32767) iv = 32767;
            else if (iv < -32768) iv = -32768;
            out[i * 2 + c] = (int16_t)iv;
        }
    }
    *out_frames = nf;
    return out;
}

static double now_sec(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec + (double)tv.tv_usec * 1e-6;
}

int main(int argc, char **argv) {
    const char *fw_dir = "/Users/macos/Library/Firmware/audiox";
    const char *in_wav = NULL;
    const char *out_wav = NULL;
    AudioxScene scene = AUDIOX_SCENE_MUSIC;
    int vol_idx = 15;
    int verbose = 1;
    int test_switch = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--fw-dir") == 0 && i + 1 < argc) fw_dir = argv[++i];
        else if (strcmp(argv[i], "--in") == 0 && i + 1 < argc) in_wav = argv[++i];
        else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) out_wav = argv[++i];
        else if (strcmp(argv[i], "--scene") == 0 && i + 1 < argc) {
            int s = audiox_parse_scene(argv[++i]);
            if (s < 0) { fprintf(stderr, "Unknown scene\n"); return 2; }
            scene = (AudioxScene)s;
        } else if (strcmp(argv[i], "--vol") == 0 && i + 1 < argc) vol_idx = atoi(argv[++i]);
        else if (strcmp(argv[i], "--test-switch") == 0) test_switch = 1;
        else if (strcmp(argv[i], "--quiet") == 0) verbose = 0;
        else {
            fprintf(stderr, "Usage: %s --fw-dir <dir> [--scene music|movie|common|game1|game2|voice] [--vol 0..16] [--test-switch] [--in in.wav --out out.wav]\n", argv[0]);
            return 2;
        }
    }

    AudioxEngine *eng = audiox_engine_create(fw_dir, scene, vol_idx, verbose);
    if (!eng) {
        fprintf(stderr, "FAIL: audiox_engine_create failed\n");
        return 1;
    }
    printf("OK: OplusAudioX loaded natively on macOS ARM64! version=0x%08x scene=%s vol=%d (lvl%d)\n",
           audiox_engine_version(eng), audiox_scene_name(scene), vol_idx,
           audiox_vol_index_to_level(vol_idx));

    if (test_switch) {
        const AudioxScene seq[] = {
            AUDIOX_SCENE_MUSIC, AUDIOX_SCENE_MOVIE, AUDIOX_SCENE_COMMON,
            AUDIOX_SCENE_GAME1, AUDIOX_SCENE_GAME2, AUDIOX_SCENE_VOICE,
            AUDIOX_SCENE_MOVIE, AUDIOX_SCENE_MUSIC,
        };
        float in_blk[AUDIOX_BLOCK_FRAMES * 2];
        float out_blk[AUDIOX_BLOCK_FRAMES * 2];
        for (int i = 0; i < AUDIOX_BLOCK_FRAMES; i++) {
            float t = (float)i / 48000.0f;
            in_blk[i * 2 + 0] = 0.25f * sinf(2.0f * (float)M_PI * 440.0f * t);
            in_blk[i * 2 + 1] = 0.25f * sinf(2.0f * (float)M_PI * 880.0f * t);
        }
        for (size_t s = 0; s < sizeof(seq) / sizeof(seq[0]); s++) {
            int v = (int)((s * 3) % 17);
            if (audiox_engine_configure(eng, seq[s], v, 0.0f) != 0) {
                fprintf(stderr, "FAIL: configure(%s, %d)\n", audiox_scene_name(seq[s]), v);
                audiox_engine_destroy(eng);
                return 1;
            }
            for (int b = 0; b < 25; b++) {
                if (audiox_engine_process_f32_480(eng, in_blk, out_blk) != 0) {
                    fprintf(stderr, "FAIL: process(%s) block %d\n", audiox_scene_name(seq[s]), b);
                    audiox_engine_destroy(eng);
                    return 1;
                }
            }
            printf("  PASS switch[%zu]: scene=%-6s vol=%2d (lvl%d) 25 blocks OK\n",
                   s, audiox_scene_name(seq[s]), v, audiox_vol_index_to_level(v));
        }
        audiox_engine_destroy(eng);
        printf("PASS: all 8 live scene+volume transitions succeeded with 0 errors!\n");
        return 0;
    }

    size_t frames = 0;
    int16_t *in_pcm = NULL;
    if (in_wav) {
        WavFile wf;
        int rc = read_wav(in_wav, &wf);
        if (rc != 0) {
            fprintf(stderr, "FAIL: read_wav('%s') rc=%d\n", in_wav, rc);
            audiox_engine_destroy(eng);
            return 1;
        }
        in_pcm = resample_to_48k(wf.pcm, wf.frames, wf.sample_rate, &frames);
        free(wf.pcm);
        printf("Input WAV: %u Hz -> 48000 Hz, %zu frames (%.2f s)\n",
               wf.sample_rate, frames, (double)frames / 48000.0);
    } else {
        // Synthetic 2.0 s stereo test signal (80 Hz bass + 440 Hz L + 880 Hz R)
        frames = 48000 * 2;
        in_pcm = (int16_t *)malloc(frames * 4u);
        for (size_t i = 0; i < frames; i++) {
            double t = (double)i / 48000.0;
            double bass = 0.25 * sin(2.0 * M_PI * 80.0 * t);
            double l = bass + 0.25 * sin(2.0 * M_PI * 440.0 * t);
            double r = bass + 0.25 * sin(2.0 * M_PI * 880.0 * t);
            in_pcm[i * 2 + 0] = (int16_t)(l * 32767.0);
            in_pcm[i * 2 + 1] = (int16_t)(r * 32767.0);
        }
        printf("Synthetic test signal: 48000 Hz, %zu frames (2.00 s)\n", frames);
    }

    size_t blocks = frames / AUDIOX_BLOCK_FRAMES;
    size_t proc_frames = blocks * AUDIOX_BLOCK_FRAMES;
    int16_t *out_pcm = (int16_t *)calloc(proc_frames * 2u, sizeof(int16_t));

    double t0 = now_sec();
    for (size_t b = 0; b < blocks; b++) {
        size_t off = b * AUDIOX_BLOCK_FRAMES * 2u;
        int rc = audiox_engine_process_i16_480(eng, in_pcm + off, out_pcm + off);
        if (rc != 0) {
            fprintf(stderr, "FAIL: process_i16_480 failed at block %zu rc=%d\n", b, rc);
            free(in_pcm);
            free(out_pcm);
            audiox_engine_destroy(eng);
            return 1;
        }
    }
    double dt = now_sec() - t0;
    double dur = (double)proc_frames / 48000.0;

    // Compute input/output RMS, peak, and L-R diff energy
    double in_sq = 0, out_sq = 0, diff_sq = 0;
    int in_pk = 0, out_pk = 0;
    for (size_t i = 0; i < proc_frames * 2u; i++) {
        double a = (double)in_pcm[i] / 32768.0;
        double b = (double)out_pcm[i] / 32768.0;
        in_sq += a * a;
        out_sq += b * b;
        diff_sq += (b - a) * (b - a);
        int ia = abs((int)in_pcm[i]);
        int ib = abs((int)out_pcm[i]);
        if (ia > in_pk) in_pk = ia;
        if (ib > out_pk) out_pk = ib;
    }
    double n = (double)(proc_frames * 2u);
    double in_rms_db  = 20.0 * log10(sqrt(in_sq / n) + 1e-12);
    double out_rms_db = 20.0 * log10(sqrt(out_sq / n) + 1e-12);
    double delta_rms_db = 20.0 * log10(sqrt(diff_sq / n) + 1e-12);

    printf("Processed %zu blocks (%.2f s audio) in %.4f s (%.1fx realtime, CPU ~%.2f%%)\n",
           blocks, dur, dt, dur / (dt + 1e-9), 100.0 * dt / dur);
    printf("Signal: in_rms=%.2f dBFS (pk=%d) -> out_rms=%.2f dBFS (pk=%d), delta_rms=%.2f dBFS\n",
           in_rms_db, in_pk, out_rms_db, out_pk, delta_rms_db);

    if (out_wav) {
        if (write_wav(out_wav, out_pcm, proc_frames, 48000u) == 0) {
            printf("Wrote output WAV: %s\n", out_wav);
        } else {
            fprintf(stderr, "FAIL: write_wav('%s') failed\n", out_wav);
        }
    }

    free(in_pcm);
    free(out_pcm);
    audiox_engine_destroy(eng);
    return 0;
}
