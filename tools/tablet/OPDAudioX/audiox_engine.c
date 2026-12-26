// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors.

#include "audiox_engine.h"
#include "audiox_preset.h"
#include "audiox_bionic_shim.h"
#include "audiox_elf_loader.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

// Exact stock parameter footer length (OPAX2.4.04a metadata = 0xc00 = 3072 B)
#define AUDIOX_PARA_FOOTER_BYTES 0xc00u
#define AUDIOX_PARA_MIN_BYTES    1024u
#define AUDIOX_PARA_MAX_BYTES    55000u

typedef struct {
    int32_t vol_index;
    float   gain_db;
} AudioxVolParam;

typedef uint32_t (*fn_spat_get_version)(void);
typedef int (*fn_spat_get_objsize_stereo)(int ch);
typedef int (*fn_spat_get_wsbufsize_stereo)(int ch);
typedef int (*fn_spat_create_init_obj_stereo)(void **out_obj, void *obj_mem, void *ws_mem, int ch);
typedef void *(*fn_spat_get_audiox_handle)(void *spat_obj);
typedef void *(*fn_spat_get_aide_handle)(void *spat_obj);
typedef int (*fn_ncnn_model_close)(void *aide_hdl);
typedef int (*fn_spat_update_obj)(void *spat_obj, int dev, int serv_type, int vol_lvl,
                                  int flag4, int flag5, int flag6);
typedef int (*fn_audiox_set_dev)(void *audiox_hdl, int dev);
typedef int (*fn_audiox_set_type)(void *audiox_hdl, int serv_type);
typedef int (*fn_spat_set_paras)(void *spat_obj, const void *para_buf, int para_bytes);
typedef int (*fn_spat_reinit_obj)(void *spat_obj);
typedef int (*fn_spat_roommodel_set)(void *spat_obj, const void *rm_buf, int rm_bytes);
typedef int (*fn_spat_process_stereo)(void *spat_obj, const int32_t *in_q31, int32_t *out_q31,
                                      int frames, AudioxVolParam *vp);

#ifdef OPD_AUDIOX_HOST_TEST
// Host-test seam, absent from the daemon and CLI: makes the next reinit fail
// without touching the vendor DSP.
int (*audiox_engine_test_fail_reinit)(void *spat_obj);
#endif

struct AudioxEngine {
    char fw_dir[PATH_MAX];
    int verbose;
    int enabled;

    AudioxElfModule *audiox_mod;

    fn_spat_get_version            p_get_version;
    fn_spat_get_objsize_stereo     p_get_objsize;
    fn_spat_get_wsbufsize_stereo   p_get_wsbufsize;
    fn_spat_create_init_obj_stereo p_create_init;
    fn_spat_get_audiox_handle      p_get_audiox_hdl;
    fn_spat_get_aide_handle        p_get_aide_hdl;
    fn_ncnn_model_close            p_ncnn_close;
    fn_spat_update_obj             p_update_obj;
    fn_audiox_set_dev              p_set_dev;
    fn_audiox_set_type             p_set_type;
    fn_spat_set_paras              p_set_paras;
    fn_spat_reinit_obj             p_reinit_obj;
    fn_spat_roommodel_set          p_roommodel_set;
    fn_spat_process_stereo         p_process_stereo;

    uint32_t version;
    size_t obj_sz;
    size_t ws_sz;
    void *obj_mem;
    void *ws_mem;
    void *spat_obj;
    void *audiox_hdl;

    // Room model buffers must remain live while binparfir references pointers into them
    uint8_t *rm_music;
    size_t   rm_music_sz;
    uint8_t *rm_movie;
    size_t   rm_movie_sz;

    AudioxScene scene;
    int vol_idx;
    int vol_level;
    float gain_db;
    int configured;

    int32_t in_q31[AUDIOX_BLOCK_FRAMES * AUDIOX_CHANNELS];
    int32_t out_q31[AUDIOX_BLOCK_FRAMES * AUDIOX_CHANNELS];
};

static const int kVolIdxToLevel[17] = {
    1, 1, 1, 1, // 0..3
    2, 2, 2, 2, // 4..7
    3, 3, 3, 3, // 8..11
    4, 4, 4,    // 12..14
    5, 5,       // 15..16
};

static const char *const kSceneFilePrefix[AUDIOX_SCENE_COUNT] = {
    "SPK_COMMON_lvl",
    "SPK_MOVIE_lvl",
    "SPK_MUSIC_lvl",
    "SPK_GAME1_lvl",
    "SPK_GAME2_lvl",
    "SPK_VOICE_lvl",
};

static const char *const kSceneNames[AUDIOX_SCENE_COUNT] = {
    "common", "movie", "music", "game1", "game2", "voice",
};

int audiox_vol_index_to_level(int vol_idx) {
    if (vol_idx < 0) vol_idx = 0;
    if (vol_idx > 16) vol_idx = 16;
    return kVolIdxToLevel[vol_idx];
}

int audiox_parse_scene(const char *name) {
    if (!name) return -1;
    for (int i = 0; i < AUDIOX_SCENE_COUNT; i++) {
        if (strcasecmp(name, kSceneNames[i]) == 0) return i;
    }
    return -1;
}

const char *audiox_scene_name(AudioxScene scene) {
    if ((int)scene < 0 || scene >= AUDIOX_SCENE_COUNT) return "unknown";
    return kSceneNames[scene];
}

static uint8_t *read_whole_file(const char *path, size_t *out_sz) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return NULL; }
    long sz = ftell(fp);
    if (sz <= 0) { fclose(fp); return NULL; }
    rewind(fp);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) { fclose(fp); return NULL; }
    if (fread(buf, 1, (size_t)sz, fp) != (size_t)sz) {
        free(buf);
        fclose(fp);
        return NULL;
    }
    fclose(fp);
    *out_sz = (size_t)sz;
    return buf;
}

static int apply_room_model(AudioxEngine *eng, AudioxScene scene) {
    const uint8_t *rm = NULL;
    size_t rm_sz = 0;
    if (scene == AUDIOX_SCENE_MOVIE) {
        rm = eng->rm_movie ? eng->rm_movie : eng->rm_music;
        rm_sz = eng->rm_movie ? eng->rm_movie_sz : eng->rm_music_sz;
    } else {
        rm = eng->rm_music;
        rm_sz = eng->rm_music_sz;
    }
    if (!rm || rm_sz == 0) return 0; // optional if absent
    int rc = eng->p_roommodel_set(eng->spat_obj, rm, (int)rm_sz);
    if (eng->verbose) {
        fprintf(stderr, "[audiox] roommodel_set(%s, %zu B) -> rc=%d\n",
                audiox_scene_name(scene), rm_sz, rc);
    }
    return rc;
}

static void close_model(AudioxEngine *eng) {
    if (!eng->spat_obj || !eng->p_get_aide_hdl || !eng->p_ncnn_close) return;
    void *aide = eng->p_get_aide_hdl(eng->spat_obj);
    if (aide) eng->p_ncnn_close(aide);
}

int audiox_engine_configure(AudioxEngine *eng, AudioxScene scene, int vol_idx, float gain_db) {
    if (!eng) return -1;
    if ((int)scene < 0 || scene >= AUDIOX_SCENE_COUNT) scene = AUDIOX_SCENE_MUSIC;
    if (vol_idx < 0) vol_idx = 0;
    if (vol_idx > 16) vol_idx = 16;
    if (gain_db > 0.0f) gain_db = 0.0f;
    if (gain_db < -758.0f) gain_db = -758.0f;

    int lvl = audiox_vol_index_to_level(vol_idx);
    if (audiox_can_reuse_preset(eng->configured, eng->scene, eng->vol_level, scene, vol_idx)) {
        eng->vol_idx = vol_idx;
        eng->gain_db = gain_db;
        return 0;
    }

    char para_path[PATH_MAX];
    snprintf(para_path, sizeof(para_path), "%s/etc/audio/audiox_param/%s%d.bin",
             eng->fw_dir, kSceneFilePrefix[scene], lvl);

    size_t fsz = 0;
    uint8_t *fbuf = read_whole_file(para_path, &fsz);
    if (!fbuf || fsz <= AUDIOX_PARA_FOOTER_BYTES) {
        fprintf(stderr, "[audiox] failed to read param file '%s'\n", para_path);
        free(fbuf);
        return -2;
    }
    size_t para_bytes = fsz - AUDIOX_PARA_FOOTER_BYTES;
    if (para_bytes < AUDIOX_PARA_MIN_BYTES || para_bytes > AUDIOX_PARA_MAX_BYTES) {
        fprintf(stderr, "[audiox] unexpected param size %zu in '%s'\n", para_bytes, para_path);
        free(fbuf);
        return -3;
    }

    // Reinit alone cannot reopen a closed AIDE session (game2 lvl4 -> lvl5).
    // Invalidate before mutating the object. A failed load must never reach DSP.
    eng->configured = 0;
    close_model(eng);
    memset(eng->obj_mem, 0, eng->obj_sz);
    memset(eng->ws_mem, 0, eng->ws_sz);
    eng->spat_obj = NULL;
    eng->audiox_hdl = NULL;
    void *obj = NULL;
    int crc = eng->p_create_init(&obj, eng->obj_mem, eng->ws_mem, AUDIOX_DEV_SPEAKER);
    if (crc != 0 || !obj) {
        fprintf(stderr, "[audiox] create_init_obj_stereo failed rc=%d\n", crc);
        free(fbuf);
        return crc ? crc : -4;
    }
    eng->spat_obj = obj;
    eng->audiox_hdl = eng->p_get_audiox_hdl(obj);
    if (!eng->audiox_hdl) {
        free(fbuf);
        return -5;
    }

    int rc = eng->p_update_obj(eng->spat_obj, AUDIOX_DEV_SPEAKER, (int)scene, lvl, 0, 0, 0);
    if (rc != 0) {
        fprintf(stderr, "[audiox] update_obj failed rc=%d\n", rc);
        free(fbuf);
        return rc;
    }
    rc = eng->p_set_dev(eng->audiox_hdl, AUDIOX_DEV_SPEAKER);
    if (rc != 0) {
        fprintf(stderr, "[audiox] set_dev failed rc=%d\n", rc);
        free(fbuf);
        return rc;
    }
    rc = eng->p_set_type(eng->audiox_hdl, (int)scene);
    if (rc != 0) {
        fprintf(stderr, "[audiox] set_type(%d) failed rc=%d\n", (int)scene, rc);
        free(fbuf);
        return rc;
    }
    rc = eng->p_set_paras(eng->spat_obj, fbuf, (int)para_bytes);
    free(fbuf);
    if (rc != 0) {
        fprintf(stderr, "[audiox] set_paras(%zu B) failed rc=%d\n", para_bytes, rc);
        return rc;
    }
#ifdef OPD_AUDIOX_HOST_TEST
    if (audiox_engine_test_fail_reinit)
        rc = audiox_engine_test_fail_reinit(eng->spat_obj);
    else
#endif
    rc = eng->p_reinit_obj(eng->spat_obj);
    if (rc != 0) {
        fprintf(stderr, "[audiox] reinit_obj failed rc=%d\n", rc);
        return rc;
    }
    rc = apply_room_model(eng, scene);
    if (rc != 0) {
        fprintf(stderr, "[audiox] roommodel_set failed rc=%d\n", rc);
        return rc;
    }

    eng->vol_idx = vol_idx;
    eng->gain_db = gain_db;
    eng->scene = scene;
    eng->vol_level = lvl;
    eng->configured = 1;
    if (eng->verbose) {
        fprintf(stderr, "[audiox] configured scene=%s dev=SPK vol_idx=%d lvl=%d para=%zuB OK\n",
                audiox_scene_name(scene), vol_idx, lvl, para_bytes);
    }
    return 0;
}

static void *resolve_audiox(const char *name, void *ctx) {
#ifdef OPD_AUDIOX_NATIVE_MNN
    extern void *audiox_mnn_resolve(const char *);
    void *native = audiox_mnn_resolve(name);
    if (native) return native;
#endif
    return audiox_bionic_resolve(name, ctx);
}

AudioxEngine *audiox_engine_create(const char *fw_dir, AudioxScene scene, int vol_idx, int verbose) {
    if (!fw_dir) return NULL;
    AudioxEngine *eng = (AudioxEngine *)calloc(1, sizeof(AudioxEngine));
    if (!eng) return NULL;
    snprintf(eng->fw_dir, sizeof(eng->fw_dir), "%s", fw_dir);
    eng->verbose = verbose;
    eng->enabled = 1;

    if (verbose) audiox_bionic_set_log_level(4);

    char ax_path[PATH_MAX];
    snprintf(ax_path, sizeof(ax_path), "%s/lib64/liboplus_audiox.so", fw_dir);
    // Android libMNN uses Darwin-reserved x18. Never map it, even as fallback.
    eng->audiox_mod = audiox_elf_load(ax_path, NULL, 0, resolve_audiox, NULL, verbose);
    if (!eng->audiox_mod) {
        fprintf(stderr, "[audiox] failed to load '%s'\n", ax_path);
        audiox_engine_destroy(eng);
        return NULL;
    }

    #define RESOLVE_FN(field, name) do { \
        eng->field = (__typeof__(eng->field))audiox_elf_sym(eng->audiox_mod, name); \
        if (!eng->field) { \
            fprintf(stderr, "[audiox] missing symbol: %s\n", name); \
            audiox_engine_destroy(eng); \
            return NULL; \
        } \
    } while (0)

    RESOLVE_FN(p_get_version,    "oplus_algo_spat_get_version");
    RESOLVE_FN(p_get_objsize,    "oplus_algo_spat_get_objsize_stereo");
    RESOLVE_FN(p_get_wsbufsize,  "oplus_algo_spat_get_wsbufsize_stereo");
    RESOLVE_FN(p_create_init,    "oplus_algo_spat_create_init_obj_stereo");
    RESOLVE_FN(p_get_audiox_hdl, "oplus_algo_spat_get_audiox_handle");
    eng->p_get_aide_hdl = (fn_spat_get_aide_handle)audiox_elf_sym(eng->audiox_mod, "oplus_algo_spat_get_aide_handle");
    eng->p_ncnn_close   = (fn_ncnn_model_close)audiox_elf_sym(eng->audiox_mod, "ncnn_model_close");
    RESOLVE_FN(p_update_obj,     "oplus_algo_spat_update_obj");
    RESOLVE_FN(p_set_dev,        "oplus_algo_audiox_set_dev");
    RESOLVE_FN(p_set_type,       "oplus_algo_audiox_set_type");
    RESOLVE_FN(p_set_paras,      "oplus_algo_spat_set_paras");
    RESOLVE_FN(p_reinit_obj,     "oplus_algo_spat_reinit_obj");
    RESOLVE_FN(p_roommodel_set,  "oplus_algo_spat_roommodel_set");
    RESOLVE_FN(p_process_stereo, "oplus_algo_spat_process_stereo");
    #undef RESOLVE_FN

    eng->version = eng->p_get_version();
    // Argument to *_stereo size/create functions is dev_id (0 = SPEAKER), verified at
    // libOplusAudioxAidl.so::prepareForProfileBuffers @0x105240..0x1052b4 ([this+0x408]).
    int obj_sz = eng->p_get_objsize(AUDIOX_DEV_SPEAKER);
    int ws_sz  = eng->p_get_wsbufsize(AUDIOX_DEV_SPEAKER);
    if (verbose) {
        fprintf(stderr, "[audiox] version=0x%08x obj_sz=%d ws_sz=%d\n", eng->version, obj_sz, ws_sz);
    }
    if (obj_sz <= 0 || ws_sz <= 0 || obj_sz > 64 * 1024 * 1024 || ws_sz > 64 * 1024 * 1024) {
        fprintf(stderr, "[audiox] invalid buffer sizes obj=%d ws=%d\n", obj_sz, ws_sz);
        audiox_engine_destroy(eng);
        return NULL;
    }

    eng->obj_sz = (size_t)obj_sz;
    eng->ws_sz  = (size_t)ws_sz;
    if (posix_memalign(&eng->obj_mem, 64, eng->obj_sz) != 0 ||
        posix_memalign(&eng->ws_mem,  64, eng->ws_sz)  != 0) {
        audiox_engine_destroy(eng);
        return NULL;
    }

    // Preload room models (kept resident while spat_obj references them)
    char rm_path[PATH_MAX];
    snprintf(rm_path, sizeof(rm_path), "%s/etc/spatializer/SPAT_AUDIOX_ROOMMODEL_MUSIC_SPK.bin", fw_dir);
    eng->rm_music = read_whole_file(rm_path, &eng->rm_music_sz);
    snprintf(rm_path, sizeof(rm_path), "%s/etc/spatializer/SPAT_AUDIOX_ROOMMODEL_MOVIE_SPK.bin", fw_dir);
    eng->rm_movie = read_whole_file(rm_path, &eng->rm_movie_sz);

    if (audiox_engine_configure(eng, scene, vol_idx, 0.0f) != 0) {
        audiox_engine_destroy(eng);
        return NULL;
    }
    return eng;
}

void audiox_engine_destroy(AudioxEngine *eng) {
    if (!eng) return;
    close_model(eng);
    free(eng->rm_music);
    free(eng->rm_movie);
    free(eng->obj_mem);
    free(eng->ws_mem);
    audiox_elf_unload(eng->audiox_mod);
    free(eng);
}

uint32_t audiox_engine_version(const AudioxEngine *eng) {
    return eng ? eng->version : 0;
}

void audiox_engine_set_enabled(AudioxEngine *eng, int enabled) {
    if (eng) eng->enabled = enabled ? 1 : 0;
}

int audiox_engine_is_enabled(const AudioxEngine *eng) {
    return eng ? eng->enabled : 0;
}

int audiox_engine_process_i16_480(AudioxEngine *eng, const int16_t *in_lr, int16_t *out_lr) {
    if (!eng || !in_lr || !out_lr) return -1;
    if (!eng->configured) return -2;
    const size_t nf = AUDIOX_BLOCK_FRAMES;
    if (!eng->enabled) {
        if (out_lr != in_lr) memcpy(out_lr, in_lr, nf * AUDIOX_CHANNELS * sizeof(int16_t));
        return 0;
    }
    // oplus_algo_spat_process_stereo expects planar (non-interleaved) Q31:
    //   in_q31[0 .. nf-1] = Left, in_q31[nf .. 2*nf-1] = Right
    // (verified at liboplus_audiox.so @0x2345e0..0x234600 & @0x234734).
    for (size_t i = 0; i < nf; i++) {
        eng->in_q31[i]      = (int32_t)((uint32_t)(int32_t)in_lr[i * 2 + 0] << 16);
        eng->in_q31[nf + i] = (int32_t)((uint32_t)(int32_t)in_lr[i * 2 + 1] << 16);
    }
    AudioxVolParam vp = { eng->vol_idx, eng->gain_db };
    int rc = eng->p_process_stereo(eng->spat_obj, eng->in_q31, eng->out_q31,
                                   AUDIOX_BLOCK_FRAMES, &vp);
    if (rc != 0) return rc;
    for (size_t i = 0; i < nf; i++) {
        int32_t vl = eng->out_q31[i] >> 16;
        int32_t vr = eng->out_q31[nf + i] >> 16;
        if (vl > 32767) vl = 32767;
        else if (vl < -32768) vl = -32768;
        if (vr > 32767) vr = 32767;
        else if (vr < -32768) vr = -32768;
        out_lr[i * 2 + 0] = (int16_t)vl;
        out_lr[i * 2 + 1] = (int16_t)vr;
    }
    return 0;
}

int audiox_engine_process_f32_480(AudioxEngine *eng, const float *in_lr, float *out_lr) {
    if (!eng || !in_lr || !out_lr) return -1;
    if (!eng->configured) return -2;
    const size_t nf = AUDIOX_BLOCK_FRAMES;
    if (!eng->enabled) {
        if (out_lr != in_lr) memcpy(out_lr, in_lr, nf * AUDIOX_CHANNELS * sizeof(float));
        return 0;
    }
    const double kToQ31 = 2147483647.0;
    const float kFromQ31 = 1.0f / 2147483648.0f;
    for (size_t i = 0; i < nf; i++) {
        float xl = in_lr[i * 2 + 0];
        float xr = in_lr[i * 2 + 1];
        if (xl > 1.0f) xl = 1.0f;
        else if (xl < -1.0f) xl = -1.0f;
        if (xr > 1.0f) xr = 1.0f;
        else if (xr < -1.0f) xr = -1.0f;
        eng->in_q31[i]      = (int32_t)((double)xl * kToQ31);
        eng->in_q31[nf + i] = (int32_t)((double)xr * kToQ31);
    }
    AudioxVolParam vp = { eng->vol_idx, eng->gain_db };
    int rc = eng->p_process_stereo(eng->spat_obj, eng->in_q31, eng->out_q31,
                                   AUDIOX_BLOCK_FRAMES, &vp);
    if (rc != 0) return rc;
    for (size_t i = 0; i < nf; i++) {
        out_lr[i * 2 + 0] = (float)eng->out_q31[i] * kFromQ31;
        out_lr[i * 2 + 1] = (float)eng->out_q31[nf + i] * kFromQ31;
    }
    return 0;
}
