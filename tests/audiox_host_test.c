// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors.
//
// Gate C real-source host unit test (ASan + UBSan) compiling the production
// OPDAudioX sources directly (audiox_elf_loader.c, audiox_bionic_shim.c,
// audiox_engine.c) with zero proprietary binaries required.

#include "audiox_bionic_shim.h"
#include "audiox_elf_loader.h"
#include "audiox_engine.h"
#include "audiox_preset.h"

#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void test_vol_index_and_scenes(void) {
    // Stock libOplusAudioxAidl.so @0x9a4fc exact mapping for vol_idx 0..16
    const int expected[17] = {1,1,1,1, 2,2,2,2, 3,3,3,3, 4,4,4, 5,5};
    for (int i = 0; i <= 16; i++) {
        assert(audiox_vol_index_to_level(i) == expected[i]);
    }
    // Out-of-bounds clamping
    assert(audiox_vol_index_to_level(-10) == 1);
    assert(audiox_vol_index_to_level(99) == 5);

    // Scene parser (case-insensitive + fail-closed invalid)
    assert(audiox_parse_scene("common") == AUDIOX_SCENE_COMMON);
    assert(audiox_parse_scene("MOVIE")  == AUDIOX_SCENE_MOVIE);
    assert(audiox_parse_scene("Music")  == AUDIOX_SCENE_MUSIC);
    assert(audiox_parse_scene("game1")  == AUDIOX_SCENE_GAME1);
    assert(audiox_parse_scene("GAME2")  == AUDIOX_SCENE_GAME2);
    assert(audiox_parse_scene("voice")  == AUDIOX_SCENE_VOICE);
    assert(audiox_parse_scene("dolby")  == -1);
    assert(audiox_parse_scene("")       == -1);
    assert(audiox_parse_scene(NULL)     == -1);
    assert(strcmp(audiox_scene_name(AUDIOX_SCENE_MUSIC), "music") == 0);
    assert(strcmp(audiox_scene_name((AudioxScene)99), "unknown") == 0);
}

static void test_preset_lifetime(void) {
    // Stock SPK_GAME2_lvl4 -> lvl5 requires a fresh AIDE model even with
    // no scene change. The first block of this transition faulted at 0x20.
    const AudioxScene game = AUDIOX_SCENE_GAME2;
    assert(!audiox_can_reuse_preset(1, game, 4, game, 15));
    assert(!audiox_can_reuse_preset(1, game, 5, game, 14));
    assert(audiox_can_reuse_preset(1, game, 5, game, 16));
    assert(!audiox_can_reuse_preset(1, game, 5, AUDIOX_SCENE_MOVIE, 16));
    assert(!audiox_can_reuse_preset(0, game, 5, game, 16));
}

static int g_once_calls = 0;
static void on_once(void) { g_once_calls++; }

static void test_bionic_shim_contract(void) {
    // The Bionic shim must remain usable without Android MNN.
    const char *required[] = {
        "__errno", "__sF", "__android_log_print", "__system_property_get",
        "__assert2", "android_set_abort_message", "__stack_chk_fail",
        "__cxa_atexit", "__cxa_finalize", "dl_iterate_phdr",
        "getauxval", "sysconf", "sincos", "sincosf", "open",
        "_Znwm", "_ZdlPv",
        "_ZNSt6__ndk119__shared_weak_count14__release_weakEv",
        "_ZNSt6__ndk119__shared_weak_countD2Ev",
        "_ZTINSt6__ndk119__shared_weak_countE",
        "_ZTVN10__cxxabiv120__si_class_type_infoE",
        "pthread_mutexattr_init", "pthread_mutexattr_settype", "pthread_mutex_init",
        "pthread_mutex_lock", "pthread_mutex_unlock", "pthread_mutex_destroy",
        "pthread_cond_init", "pthread_cond_signal", "pthread_cond_broadcast",
        "pthread_cond_destroy", "pthread_once", "pthread_key_create",
        "pthread_getspecific", "pthread_setspecific", "pthread_create",
        "printf", "snprintf", "sprintf", "sscanf", "fscanf", "vfprintf", "vasprintf",
        "malloc", "calloc", "realloc", "free", "posix_memalign",
        "sinf", "cosf", "tanf", "atan2f", "expf", "exp2f", "logf", "log2f", "log10f",
        "pow", "powf", "tanhf", "erff", "erfcf",
    };
    for (size_t i = 0; i < sizeof(required) / sizeof(required[0]); i++) {
        assert(audiox_bionic_resolve(required[i], NULL) != NULL);
    }
    assert(audiox_bionic_resolve("__nonexistent_symbol_xyz", NULL) == NULL);
    assert(audiox_bionic_resolve(NULL, NULL) == NULL);

    // getauxval(AT_HWCAP=16) must advertise FP + ASIMD + FPHP + ASIMDHP + ASIMDDP
    unsigned long (*fn_getauxval)(unsigned long) =
        (unsigned long (*)(unsigned long))audiox_bionic_resolve("getauxval", NULL);
    assert((fn_getauxval(16ul) & 0x100603ul) == 0x100603ul);
    assert(fn_getauxval(9999ul) == 0ul);

    // sysconf(BIONIC _SC_NPROCESSORS_ONLN = 97, _SC_PAGESIZE = 39)
    long (*fn_sysconf)(int) = (long (*)(int))audiox_bionic_resolve("sysconf", NULL);
    assert(fn_sysconf(97) >= 1);
    assert(fn_sysconf(39) >= 4096);

    // sincosf golden check: sin(pi/6)=0.5, cos(pi/6)=sqrt(3)/2
    void (*fn_sincosf)(float, float *, float *) =
        (void (*)(float, float *, float *))audiox_bionic_resolve("sincosf", NULL);
    float s = 0.0f, c = 0.0f;
    fn_sincosf((float)(M_PI / 6.0), &s, &c);
    assert(fabsf(s - 0.5f) < 1e-5f);
    assert(fabsf(c - 0.8660254f) < 1e-5f);

    // AAPCS64 register-varargs snprintf bridge
    int (*fn_snprintf)(char *, size_t, const char *,
                       uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                       double, double, double, double, double, double, double, double) =
        (int (*)(char *, size_t, const char *,
                 uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                 double, double, double, double, double, double, double, double))
            audiox_bionic_resolve("snprintf", NULL);
    char buf[128] = {0};
    int n = fn_snprintf(buf, sizeof(buf), "v=%d s=%s f=%.2f %%",
                        42, (uint64_t)(uintptr_t)"ok", 0, 0, 0,
                        3.5, 0, 0, 0, 0, 0, 0, 0);
    assert(n > 0);
    assert(strcmp(buf, "v=42 s=ok f=3.50 %") == 0);

    // Bionic recursive pthread_mutex & pthread_once bridge (using Bionic-sized 40B/4B buffers)
    int (*fn_attr_init)(int *) = (int (*)(int *))audiox_bionic_resolve("pthread_mutexattr_init", NULL);
    int (*fn_attr_type)(int *, int) = (int (*)(int *, int))audiox_bionic_resolve("pthread_mutexattr_settype", NULL);
    int (*fn_m_init)(void *, const int *) = (int (*)(void *, const int *))audiox_bionic_resolve("pthread_mutex_init", NULL);
    int (*fn_m_lock)(void *) = (int (*)(void *))audiox_bionic_resolve("pthread_mutex_lock", NULL);
    int (*fn_m_unlock)(void *) = (int (*)(void *))audiox_bionic_resolve("pthread_mutex_unlock", NULL);
    int (*fn_m_destroy)(void *) = (int (*)(void *))audiox_bionic_resolve("pthread_mutex_destroy", NULL);
    int (*fn_once)(int *, void (*)(void)) = (int (*)(int *, void (*)(void)))audiox_bionic_resolve("pthread_once", NULL);

    uint8_t bionic_mutex[40] = {0};
    int attr = 0;
    assert(fn_attr_init(&attr) == 0);
    assert(fn_attr_type(&attr, 1 /* BIONIC PTHREAD_MUTEX_RECURSIVE */) == 0);
    assert(fn_m_init(bionic_mutex, &attr) == 0);
    assert(fn_m_lock(bionic_mutex) == 0);
    assert(fn_m_lock(bionic_mutex) == 0); // recursive re-entry must succeed
    assert(fn_m_unlock(bionic_mutex) == 0);
    assert(fn_m_unlock(bionic_mutex) == 0);
    assert(fn_m_destroy(bionic_mutex) == 0);

    int once_ctrl = 0;
    g_once_calls = 0;
    assert(fn_once(&once_ctrl, on_once) == 0);
    assert(fn_once(&once_ctrl, on_once) == 0);
    assert(g_once_calls == 1);
}

static void write_tmp(const char *path, const void *data, size_t len) {
    FILE *fp = fopen(path, "wb");
    assert(fp != NULL);
    assert(fwrite(data, 1, len, fp) == len);
    fclose(fp);
}

// System V gABI, ELF64 program header, dynamic array and symbol table layouts.
// A read-only PT_LOAD with one exported byte, no code or vendor dependency.
// Loading must still parse PT_DYNAMIC after the file buffer is released.
static void test_elf_dynamic_segment(const char *path) {
    static const uint8_t image[352] = {
        0x7f, 'E', 'L', 'F', 2, 1, 1,
        [16] = 3, [18] = 183, [20] = 1, [32] = 64,
        [52] = 64, [54] = 56, [56] = 2,
        // PT_LOAD, PF_R, filesz = memsz = 352
        [64] = 1, [68] = 4, [96] = 0x60, 1, [104] = 0x60, 1, [112] = 8,
        // PT_DYNAMIC, offset = vaddr = 176, six Elf64_Dyn entries
        [120] = 2, [124] = 4, [128] = 176, [136] = 176,
        [152] = 96, [160] = 96, [168] = 8,
        [176] = 6, [184] = 0x10, 1, // DT_SYMTAB = 272
        [192] = 11, [200] = 24,     // DT_SYMENT
        [208] = 4, [216] = 0x40, 1, // DT_HASH = 320
        [224] = 5, [232] = 0x54, 1, // DT_STRTAB = 340
        [240] = 10, [248] = 7,      // DT_STRSZ, followed by DT_NULL
        [296] = 1, [300] = 0x11, [302] = 1, [304] = 0x5c, 1, [312] = 1,
        [320] = 1, [324] = 2, [328] = 1, // one bucket, two chains
        [341] = 'p', 'r', 'o', 'b', 'e', [348] = 0x5a,
    };
    write_tmp(path, image, sizeof(image));
    AudioxElfModule *mod = audiox_elf_load(path, NULL, 0, NULL, NULL, 0);
    assert(mod);
    const uint8_t *probe = audiox_elf_sym(mod, "probe");
    assert(probe && *probe == 0x5a);
    assert(!audiox_elf_sym(mod, "missing"));
    audiox_elf_unload(mod);
    assert(unlink(path) == 0);
}

static void test_elf_loader_fail_closed(void) {
    // Use a private directory so simultaneous host runs cannot overwrite fixtures.
    const char *base = getenv("TMPDIR");
    char dir[1024], path[1100];
    int n = snprintf(dir, sizeof(dir), "%s/audiox.XXXXXX", base ? base : "/tmp");
    assert(n > 0 && (size_t)n < sizeof(dir) && mkdtemp(dir));
    snprintf(path, sizeof(path), "%s/fixture.so", dir);

    // 1. Missing file -> NULL
    assert(audiox_elf_load(path, NULL, 0, NULL, NULL, 0) == NULL);

    // 2. Bad magic -> NULL
    uint8_t junk[128];
    memset(junk, 0xAA, sizeof(junk));
    write_tmp(path, junk, sizeof(junk));
    assert(audiox_elf_load(path, NULL, 0, NULL, NULL, 0) == NULL);
    unlink(path);

    // 3. Valid ELF64 header but wrong machine (x86_64 = 62 instead of EM_AARCH64 = 183) -> NULL
    uint8_t eh[64];
    memset(eh, 0, sizeof(eh));
    eh[0] = 0x7f; eh[1] = 'E'; eh[2] = 'L'; eh[3] = 'F';
    eh[4] = 2; eh[5] = 1; eh[6] = 1;
    eh[16] = 3; // ET_DYN
    eh[18] = 62; // EM_X86_64
    write_tmp(path, eh, sizeof(eh));
    assert(audiox_elf_load(path, NULL, 0, NULL, NULL, 0) == NULL);
    unlink(path);

    // 4. Valid AArch64 ELF64 header with out-of-bounds program header table -> fail-closed NULL
    uint8_t eh_trunc[64];
    memset(eh_trunc, 0, sizeof(eh_trunc));
    eh_trunc[0] = 0x7f; eh_trunc[1] = 'E'; eh_trunc[2] = 'L'; eh_trunc[3] = 'F';
    eh_trunc[4] = 2; eh_trunc[5] = 1; eh_trunc[6] = 1;
    eh_trunc[16] = 3;   // ET_DYN
    eh_trunc[18] = 183; // EM_AARCH64
    eh_trunc[32] = 64;  // e_phoff = 64 (at EOF)
    eh_trunc[54] = 56;  // e_phentsize = sizeof(Elf64_Phdr)
    eh_trunc[56] = 4;   // e_phnum = 4 (truncated)
    write_tmp(path, eh_trunc, sizeof(eh_trunc));
    assert(audiox_elf_load(path, NULL, 0, NULL, NULL, 0) == NULL);
    unlink(path);

    // 5. Missing firmware dir in audiox_engine_create -> fail-closed NULL
    assert(audiox_engine_create(dir, AUDIOX_SCENE_MUSIC, 12, 0) == NULL);
    test_elf_dynamic_segment(path);
    assert(rmdir(dir) == 0);
}

#ifdef OPD_AUDIOX_HOST_TEST
static void test_failed_reinit_recovery(AudioxEngine *e, const float *in, float *out);
#endif

// Optional integration run with the locally extracted OPD2515 presets. The
// game2 14 -> 15 transition reproduced the 0x20 Tensor fault on the first block.
// Keep the input fixed so the only changing parameters are scene and volume.
static void test_audiox_runtime(const char *fw) {
    enum { samples = AUDIOX_BLOCK_FRAMES * AUDIOX_CHANNELS };
    float in[samples], out[samples];
    for (int i = 0; i < samples; i++) in[i] = 0.12f * sinf(i * 0.05f);
    AudioxEngine *e = audiox_engine_create(fw, AUDIOX_SCENE_MUSIC, 16, 0);
    assert(e);
    const int volumes[] = {14, 15, 16, 12, 11, 8, 7, 4, 3, 0, 16};
    for (int j = 0; j < AUDIOX_SCENE_COUNT; j++) {
        AudioxScene scene = (AudioxScene)((AUDIOX_SCENE_GAME2 + j) % AUDIOX_SCENE_COUNT);
        for (size_t v = 0; v < sizeof(volumes)/sizeof(volumes[0]); v++) {
            assert(audiox_engine_configure(e, scene, volumes[v], 0) == 0);
            for (int b = 0; b < 8; b++) {
                assert(audiox_engine_process_f32_480(e, in, out) == 0);
                for (int k = 0; k < samples; k++) assert(isfinite(out[k]));
            }
        }
    }
    assert(audiox_engine_configure(e, AUDIOX_SCENE_MOVIE, 16, 0) == 0);
    int nonzero = 0, changed = 0;
    for (int i = 0; i < 8000; i++) {
        assert(audiox_engine_process_f32_480(e, in, out) == 0);
        for (int k = 0; k < samples; k++) {
            assert(isfinite(out[k]));
            nonzero |= fabsf(out[k]) > 1e-5f;
            changed |= fabsf(out[k] - in[k]) > 1e-5f;
        }
    }
    assert(nonzero && changed);
#ifdef OPD_AUDIOX_HOST_TEST
    test_failed_reinit_recovery(e, in, out);
#endif
    audiox_engine_destroy(e);
    puts("PASS: six scenes, volume transitions, 8000 movie blocks and failed-reinit recovery");
}

#ifdef OPD_AUDIOX_HOST_TEST
static int g_fail_reinit_calls;
static int fail_reinit(void *spat_obj) { (void)spat_obj; g_fail_reinit_calls++; return -9; }

// A preset load that fails after the previous DSP object was closed must never
// reach the DSP, and the next configure() must rebuild even when it repeats the
// last good preset.
static void test_failed_reinit_recovery(AudioxEngine *e, const float *in, float *out) {
    enum { samples = AUDIOX_BLOCK_FRAMES * AUDIOX_CHANNELS };
    int16_t i16_in[samples], i16_out[samples];
    for (int i = 0; i < samples; i++) i16_in[i] = (int16_t)(i * 7);

    assert(audiox_engine_configure(e, AUDIOX_SCENE_GAME2, 14, 0) == 0);
    assert(audiox_engine_process_f32_480(e, in, out) == 0);

    g_fail_reinit_calls = 0;
    audiox_engine_test_fail_reinit = fail_reinit;
    assert(audiox_engine_configure(e, AUDIOX_SCENE_GAME2, 15, 0) == -9);
    audiox_engine_test_fail_reinit = NULL;
    assert(g_fail_reinit_calls == 1);
    assert(audiox_engine_process_f32_480(e, in, out) == -2);
    assert(audiox_engine_process_i16_480(e, i16_in, i16_out) == -2);

    // The daemon retries with the last successful volume after a failure.
    assert(audiox_engine_configure(e, AUDIOX_SCENE_GAME2, 14, 0) == 0);
    assert(audiox_engine_process_f32_480(e, in, out) == 0);
    assert(audiox_engine_configure(e, AUDIOX_SCENE_GAME2, 15, 0) == 0);
    assert(audiox_engine_process_i16_480(e, i16_in, i16_out) == 0);
}
#endif

int main(int argc, char **argv) {
    if (argc == 2) {
        test_audiox_runtime(argv[1]);
        return 0;
    }
    test_vol_index_and_scenes();
    test_preset_lifetime();
    test_bionic_shim_contract();
    test_elf_loader_fail_closed();
    printf("PASS: audiox_host_test (4/4 suites: vol_lvl/scene, preset lifetime, Bionic->Darwin ABI shim, ELF fail-closed + ASan/UBSan OK)\n");
    return 0;
}
