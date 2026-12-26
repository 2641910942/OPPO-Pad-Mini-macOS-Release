// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors.

#include "audiox_bionic_shim.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

static int g_min_log_prio = 6; // ANDROID_LOG_ERROR by default

void audiox_bionic_set_log_level(int min_prio) {
    g_min_log_prio = min_prio;
}

// ---------------------------------------------------------------------------
// 1. AAPCS64 -> Darwin variadic ABI bridge & Bionic __sF stdio wrappers
// ---------------------------------------------------------------------------
// On Linux/Android AAPCS64, variadic args are passed in x0..x7 / d0..d7 first.
// On Apple Darwin ARM64, variadic args are passed exclusively on the stack.
// We receive AAPCS64 varargs via fixed-parameter C functions (which read
// x0..x7 and d0..d7 on Darwin too!) and format each specifier safely via Darwin
// snprintf, plus unpack Android's 32-byte va_list for vfprintf/vasprintf.

typedef struct {
    void   *__stack;
    void   *__gr_top;
    void   *__vr_top;
    int32_t __gr_offs;
    int32_t __vr_offs;
} Aapcs64VaList;

typedef struct {
    const uint64_t *gp;
    int             gp_idx;
    int             gp_max;
    const double   *fp;
    int             fp_idx;
    int             fp_max;
    const uint8_t  *stack;
} Aapcs64Args;

static uint64_t next_gp(Aapcs64Args *a) {
    if (a->gp_idx < a->gp_max) return a->gp[a->gp_idx++];
    if (a->stack) {
        uint64_t v = *(const uint64_t *)a->stack;
        a->stack += 8;
        return v;
    }
    return 0;
}

static double next_fp(Aapcs64Args *a) {
    if (a->fp_idx < a->fp_max) return a->fp[a->fp_idx++];
    if (a->stack) {
        double v = *(const double *)a->stack;
        a->stack += 8;
        return v;
    }
    return 0.0;
}

static int aapcs64_format(char *out, size_t out_sz, const char *fmt, Aapcs64Args *a) {
    size_t pos = 0;
    if (!fmt) {
        if (out && out_sz > 0) out[0] = '\0';
        return 0;
    }
    for (const char *p = fmt; *p; ) {
        if (*p != '%') {
            if (out && pos + 1 < out_sz) out[pos] = *p;
            pos++;
            p++;
            continue;
        }
        if (p[1] == '%') {
            if (out && pos + 1 < out_sz) out[pos] = '%';
            pos++;
            p += 2;
            continue;
        }
        const char *spec_start = p++;
        // flags
        while (*p == '-' || *p == '+' || *p == ' ' || *p == '#' || *p == '0') p++;
        int dyn_w = 0, w_val = 0, dyn_p = 0, p_val = 0;
        if (*p == '*') { dyn_w = 1; w_val = (int)next_gp(a); p++; }
        else { while (*p >= '0' && *p <= '9') p++; }
        if (*p == '.') {
            p++;
            if (*p == '*') { dyn_p = 1; p_val = (int)next_gp(a); p++; }
            else { while (*p >= '0' && *p <= '9') p++; }
        }
        int is_long = 0;
        if (*p == 'l') { is_long = 1; p++; if (*p == 'l') { is_long = 2; p++; } }
        else if (*p == 'h') { p++; if (*p == 'h') p++; }
        else if (*p == 'z' || *p == 't' || *p == 'j') { is_long = 2; p++; }
        char conv = *p ? *p++ : '\0';
        size_t slen = (size_t)(p - spec_start);
        char spec[64];
        if (slen >= sizeof(spec)) slen = sizeof(spec) - 1;
        memcpy(spec, spec_start, slen);
        spec[slen] = '\0';

        char tmp[512];
        int n = 0;
        switch (conv) {
        case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': case 'c': {
            uint64_t v = next_gp(a);
            if (dyn_w && dyn_p) n = is_long ? snprintf(tmp, sizeof(tmp), spec, w_val, p_val, (long long)v)
                                            : snprintf(tmp, sizeof(tmp), spec, w_val, p_val, (int)v);
            else if (dyn_w) n = is_long ? snprintf(tmp, sizeof(tmp), spec, w_val, (long long)v)
                                        : snprintf(tmp, sizeof(tmp), spec, w_val, (int)v);
            else if (dyn_p) n = is_long ? snprintf(tmp, sizeof(tmp), spec, p_val, (long long)v)
                                        : snprintf(tmp, sizeof(tmp), spec, p_val, (int)v);
            else n = is_long ? snprintf(tmp, sizeof(tmp), spec, (long long)v)
                             : snprintf(tmp, sizeof(tmp), spec, (int)v);
            break;
        }
        case 'p': {
            void *vp = (void *)(uintptr_t)next_gp(a);
            n = snprintf(tmp, sizeof(tmp), spec, vp);
            break;
        }
        case 's': {
            const char *s = (const char *)(uintptr_t)next_gp(a);
            if (!s) s = "(null)";
            if (dyn_w && dyn_p) n = snprintf(tmp, sizeof(tmp), spec, w_val, p_val, s);
            else if (dyn_w) n = snprintf(tmp, sizeof(tmp), spec, w_val, s);
            else if (dyn_p) n = snprintf(tmp, sizeof(tmp), spec, p_val, s);
            else n = snprintf(tmp, sizeof(tmp), spec, s);
            break;
        }
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
            double dv = next_fp(a);
            if (dyn_w && dyn_p) n = snprintf(tmp, sizeof(tmp), spec, w_val, p_val, dv);
            else if (dyn_w) n = snprintf(tmp, sizeof(tmp), spec, w_val, dv);
            else if (dyn_p) n = snprintf(tmp, sizeof(tmp), spec, p_val, dv);
            else n = snprintf(tmp, sizeof(tmp), spec, dv);
            break;
        }
        default:
            n = snprintf(tmp, sizeof(tmp), "%s", spec);
            break;
        }
        if (n > 0) {
            size_t cn = (size_t)n;
            if (cn >= sizeof(tmp)) cn = sizeof(tmp) - 1;
            if (out && pos + 1 < out_sz) {
                size_t avail = out_sz - 1 - pos;
                size_t take = cn < avail ? cn : avail;
                memcpy(out + pos, tmp, take);
            }
            pos += cn;
        }
    }
    if (out && out_sz > 0) out[pos < out_sz ? pos : out_sz - 1] = '\0';
    return (int)pos;
}

static int aapcs64_format_valist(char *out, size_t out_sz, const char *fmt, Aapcs64VaList *vl) {
    uint64_t gp[8] = {0};
    double fp[8] = {0};
    int ngp = 0, nfp = 0;
    if (vl && vl->__gr_top && vl->__gr_offs < 0) {
        const uint8_t *p = (const uint8_t *)vl->__gr_top + vl->__gr_offs;
        for (int off = vl->__gr_offs; off < 0 && ngp < 8; off += 8, p += 8) {
            gp[ngp++] = *(const uint64_t *)p;
        }
    }
    if (vl && vl->__vr_top && vl->__vr_offs < 0) {
        const uint8_t *p = (const uint8_t *)vl->__vr_top + vl->__vr_offs;
        for (int off = vl->__vr_offs; off < 0 && nfp < 8; off += 16, p += 16) {
            fp[nfp++] = *(const double *)p;
        }
    }
    Aapcs64Args a = { gp, 0, ngp, fp, 0, nfp, vl ? (const uint8_t *)vl->__stack : NULL };
    return aapcs64_format(out, out_sz, fmt, &a);
}

// Bionic defines `extern FILE __sF[3]` where each element is 152 bytes on LP64.
// Code takes `&__sF[0]`, `&__sF[1]`, `&__sF[2]` and passes them to stdio calls.
typedef struct {
    uint8_t opaque[160];
} BionicFileSlot;

static BionicFileSlot g_bionic_sF[3];

static FILE *map_file(FILE *fp) {
    uintptr_t p = (uintptr_t)fp;
    uintptr_t b = (uintptr_t)&g_bionic_sF[0];
    if (p == b) return stdin;
    if (p == b + sizeof(BionicFileSlot)) return stdout;
    if (p == b + 2 * sizeof(BionicFileSlot)) return stderr;
    return fp;
}

static int shim_vfprintf(FILE *fp, const char *fmt, Aapcs64VaList *vl) {
    char buf[2048];
    int n = aapcs64_format_valist(buf, sizeof(buf), fmt, vl);
    if (n > 0) fwrite(buf, 1, (size_t)n < sizeof(buf) - 1 ? (size_t)n : sizeof(buf) - 1, map_file(fp));
    return n;
}
static int shim_vasprintf(char **ret, const char *fmt, Aapcs64VaList *vl) {
    char buf[2048];
    int n = aapcs64_format_valist(buf, sizeof(buf), fmt, vl);
    if (!ret) return -1;
    *ret = strdup(buf);
    return *ret ? n : -1;
}
static int shim_printf(const char *fmt,
                       uint64_t g1, uint64_t g2, uint64_t g3, uint64_t g4,
                       uint64_t g5, uint64_t g6, uint64_t g7,
                       double d0, double d1, double d2, double d3,
                       double d4, double d5, double d6, double d7) {
    uint64_t gp[7] = {g1, g2, g3, g4, g5, g6, g7};
    double fp[8] = {d0, d1, d2, d3, d4, d5, d6, d7};
    Aapcs64Args a = { gp, 0, 7, fp, 0, 8, NULL };
    char buf[2048];
    int n = aapcs64_format(buf, sizeof(buf), fmt, &a);
    if (g_min_log_prio <= 4 && n > 0) {
        fwrite(buf, 1, (size_t)n < sizeof(buf) - 1 ? (size_t)n : sizeof(buf) - 1, stderr);
    }
    return n;
}
static int shim_snprintf(char *dst, size_t sz, const char *fmt,
                         uint64_t g3, uint64_t g4, uint64_t g5, uint64_t g6, uint64_t g7,
                         double d0, double d1, double d2, double d3,
                         double d4, double d5, double d6, double d7) {
    uint64_t gp[5] = {g3, g4, g5, g6, g7};
    double fp[8] = {d0, d1, d2, d3, d4, d5, d6, d7};
    Aapcs64Args a = { gp, 0, 5, fp, 0, 8, NULL };
    return aapcs64_format(dst, sz, fmt, &a);
}
static int shim_sprintf(char *dst, const char *fmt,
                        uint64_t g2, uint64_t g3, uint64_t g4, uint64_t g5, uint64_t g6, uint64_t g7,
                        double d0, double d1, double d2, double d3,
                        double d4, double d5, double d6, double d7) {
    uint64_t gp[6] = {g2, g3, g4, g5, g6, g7};
    double fp[8] = {d0, d1, d2, d3, d4, d5, d6, d7};
    Aapcs64Args a = { gp, 0, 6, fp, 0, 8, NULL };
    return aapcs64_format(dst, 65536, fmt, &a);
}
static int shim_sscanf(const char *s, const char *fmt,
                       void *p0, void *p1, void *p2, void *p3, void *p4, void *p5) {
    return sscanf(s, fmt, p0, p1, p2, p3, p4, p5);
}
static int shim_fscanf(FILE *fp, const char *fmt,
                       void *p0, void *p1, void *p2, void *p3, void *p4, void *p5) {
    return fscanf(map_file(fp), fmt, p0, p1, p2, p3, p4, p5);
}
static void shim_syslog(int prio, const char *fmt,
                        uint64_t g2, uint64_t g3, uint64_t g4, uint64_t g5, uint64_t g6, uint64_t g7,
                        double d0, double d1, double d2, double d3,
                        double d4, double d5, double d6, double d7) {
    (void)prio;
    uint64_t gp[6] = {g2, g3, g4, g5, g6, g7};
    double fp[8] = {d0, d1, d2, d3, d4, d5, d6, d7};
    Aapcs64Args a = { gp, 0, 6, fp, 0, 8, NULL };
    char buf[1024];
    aapcs64_format(buf, sizeof(buf), fmt, &a);
    if (g_min_log_prio <= 4) fprintf(stderr, "[audiox/syslog] %s\n", buf);
}
static size_t shim_fwrite(const void *ptr, size_t sz, size_t nm, FILE *fp) {
    return fwrite(ptr, sz, nm, map_file(fp));
}
static int shim_fputc(int c, FILE *fp) { return fputc(c, map_file(fp)); }
static int shim_fflush(FILE *fp) { return fflush(fp ? map_file(fp) : NULL); }
static int shim_fclose(FILE *fp) { return fclose(map_file(fp)); }
static int shim_feof(FILE *fp) { return feof(map_file(fp)); }
static int shim_ferror(FILE *fp) { return ferror(map_file(fp)); }
static int shim_fileno(FILE *fp) { return fileno(map_file(fp)); }
static size_t shim_fread(void *ptr, size_t sz, size_t nm, FILE *fp) {
    return fread(ptr, sz, nm, map_file(fp));
}
static int shim_fseek(FILE *fp, long off, int whence) {
    return fseek(map_file(fp), off, whence);
}
static char *shim_fgets(char *s, int n, FILE *fp) {
    return fgets(s, n, map_file(fp));
}

// ---------------------------------------------------------------------------
// 2. Bionic -> Darwin pthread ABI bridge (keyed side-tables; zero struct overrun)
// ---------------------------------------------------------------------------
// Bionic sizeof(pthread_mutex_t)=40, sizeof(pthread_cond_t)=48, sizeof(pthread_once_t)=4.
// Darwin sizeof(pthread_mutex_t)=64, sizeof(pthread_cond_t)=48, sizeof(pthread_once_t)=16.
// We never write Darwin structs into Bionic memory; we map Bionic pointers -> Darwin heap objects.

static pthread_mutex_t g_tbl_lock = PTHREAD_MUTEX_INITIALIZER;

typedef struct {
    void *key;
    pthread_mutex_t *darwin;
} MutexEntry;

typedef struct {
    void *key;
    pthread_cond_t *darwin;
} CondEntry;

#define MAX_PTHREAD_ENTRIES 1024
static MutexEntry g_mutex_tbl[MAX_PTHREAD_ENTRIES];
static size_t g_mutex_cnt = 0;
static CondEntry g_cond_tbl[MAX_PTHREAD_ENTRIES];
static size_t g_cond_cnt = 0;

static pthread_mutex_t *get_or_create_mutex(void *bionic_m, int recursive) {
    pthread_mutex_lock(&g_tbl_lock);
    for (size_t i = 0; i < g_mutex_cnt; i++) {
        if (g_mutex_tbl[i].key == bionic_m) {
            pthread_mutex_t *d = g_mutex_tbl[i].darwin;
            pthread_mutex_unlock(&g_tbl_lock);
            return d;
        }
    }
    pthread_mutex_t *d = (pthread_mutex_t *)calloc(1, sizeof(pthread_mutex_t));
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    if (recursive) pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(d, &attr);
    pthread_mutexattr_destroy(&attr);
    if (g_mutex_cnt < MAX_PTHREAD_ENTRIES) {
        g_mutex_tbl[g_mutex_cnt].key = bionic_m;
        g_mutex_tbl[g_mutex_cnt].darwin = d;
        g_mutex_cnt++;
    }
    pthread_mutex_unlock(&g_tbl_lock);
    return d;
}

static pthread_cond_t *get_or_create_cond(void *bionic_c) {
    pthread_mutex_lock(&g_tbl_lock);
    for (size_t i = 0; i < g_cond_cnt; i++) {
        if (g_cond_tbl[i].key == bionic_c) {
            pthread_cond_t *d = g_cond_tbl[i].darwin;
            pthread_mutex_unlock(&g_tbl_lock);
            return d;
        }
    }
    pthread_cond_t *d = (pthread_cond_t *)calloc(1, sizeof(pthread_cond_t));
    pthread_cond_init(d, NULL);
    if (g_cond_cnt < MAX_PTHREAD_ENTRIES) {
        g_cond_tbl[g_cond_cnt].key = bionic_c;
        g_cond_tbl[g_cond_cnt].darwin = d;
        g_cond_cnt++;
    }
    pthread_mutex_unlock(&g_tbl_lock);
    return d;
}

static int shim_pthread_mutexattr_init(int *attr) {
    if (attr) *attr = 0;
    return 0;
}
static int shim_pthread_mutexattr_destroy(int *attr) {
    (void)attr;
    return 0;
}
static int shim_pthread_mutexattr_settype(int *attr, int bionic_type) {
    // Bionic PTHREAD_MUTEX_RECURSIVE = 1
    if (attr) *attr = (bionic_type == 1) ? 1 : 0;
    return 0;
}
static int shim_pthread_mutex_init(void *m, const int *attr) {
    int recursive = (attr && *attr == 1) ? 1 : 0;
    (void)get_or_create_mutex(m, recursive);
    return 0;
}
static int shim_pthread_mutex_destroy(void *m) {
    pthread_mutex_lock(&g_tbl_lock);
    for (size_t i = 0; i < g_mutex_cnt; i++) {
        if (g_mutex_tbl[i].key == m) {
            pthread_mutex_destroy(g_mutex_tbl[i].darwin);
            free(g_mutex_tbl[i].darwin);
            g_mutex_tbl[i] = g_mutex_tbl[g_mutex_cnt - 1];
            g_mutex_cnt--;
            break;
        }
    }
    pthread_mutex_unlock(&g_tbl_lock);
    return 0;
}
static int shim_pthread_mutex_lock(void *m) {
    // Support Bionic static PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP (first uint32 == 0x4000)
    int rec = (m && (*(uint32_t *)m == 0x4000u)) ? 1 : 0;
    return pthread_mutex_lock(get_or_create_mutex(m, rec));
}
static int shim_pthread_mutex_trylock(void *m) {
    int rec = (m && (*(uint32_t *)m == 0x4000u)) ? 1 : 0;
    return pthread_mutex_trylock(get_or_create_mutex(m, rec));
}
static int shim_pthread_mutex_unlock(void *m) {
    return pthread_mutex_unlock(get_or_create_mutex(m, 0));
}

static int shim_pthread_cond_init(void *c, const void *attr) {
    (void)attr;
    (void)get_or_create_cond(c);
    return 0;
}
static int shim_pthread_cond_destroy(void *c) {
    pthread_mutex_lock(&g_tbl_lock);
    for (size_t i = 0; i < g_cond_cnt; i++) {
        if (g_cond_tbl[i].key == c) {
            pthread_cond_destroy(g_cond_tbl[i].darwin);
            free(g_cond_tbl[i].darwin);
            g_cond_tbl[i] = g_cond_tbl[g_cond_cnt - 1];
            g_cond_cnt--;
            break;
        }
    }
    pthread_mutex_unlock(&g_tbl_lock);
    return 0;
}
static int shim_pthread_cond_wait(void *c, void *m) {
    return pthread_cond_wait(get_or_create_cond(c), get_or_create_mutex(m, 0));
}
static int shim_pthread_cond_timedwait(void *c, void *m, const struct timespec *abstime) {
    return pthread_cond_timedwait(get_or_create_cond(c), get_or_create_mutex(m, 0), abstime);
}
static int shim_pthread_cond_signal(void *c) {
    return pthread_cond_signal(get_or_create_cond(c));
}
static int shim_pthread_cond_broadcast(void *c) {
    return pthread_cond_broadcast(get_or_create_cond(c));
}

static int shim_pthread_once(int *once_control, void (*init_routine)(void)) {
    if (!once_control || !init_routine) return EINVAL;
    if (__atomic_load_n(once_control, __ATOMIC_ACQUIRE) == 2) return 0;
    pthread_mutex_lock(&g_tbl_lock);
    if (*once_control != 2) {
        *once_control = 1;
        pthread_mutex_unlock(&g_tbl_lock);
        init_routine();
        pthread_mutex_lock(&g_tbl_lock);
        __atomic_store_n(once_control, 2, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_tbl_lock);
    return 0;
}

static int shim_pthread_key_create(int *bionic_key, void (*dtor)(void *)) {
    pthread_key_t dk;
    int rc = pthread_key_create(&dk, dtor);
    if (rc == 0 && bionic_key) *bionic_key = (int)dk;
    return rc;
}
static void *shim_pthread_getspecific(int bionic_key) {
    return pthread_getspecific((pthread_key_t)bionic_key);
}
static int shim_pthread_setspecific(int bionic_key, const void *val) {
    return pthread_setspecific((pthread_key_t)bionic_key, val);
}
static int shim_pthread_create(pthread_t *thread, const void *attr,
                               void *(*start_routine)(void *), void *arg) {
    (void)attr;
    return pthread_create(thread, NULL, start_routine, arg);
}

// ---------------------------------------------------------------------------
// 3. Misc Bionic / Linux / Android / C++ ABI shims
// ---------------------------------------------------------------------------
static int *shim_bionic_errno(void) { return __error(); }

static void shim_sincos(double x, double *s, double *c) { __sincos(x, s, c); }
static void shim_sincosf(float x, float *s, float *c) { __sincosf(x, s, c); }

static unsigned long shim_getauxval(unsigned long type) {
    // Linux AT_HWCAP = 16 -> advertise FP | ASIMD | FPHP | ASIMDHP | ASIMDDP
    if (type == 16ul) return 0x100603ul;
    // Linux AT_HWCAP2 = 26
    if (type == 26ul) return 0ul;
    return 0ul;
}

static long shim_sysconf(int bionic_name) {
    // Bionic _SC_PAGESIZE=39, _SC_NPROCESSORS_CONF=96, _SC_NPROCESSORS_ONLN=97
    switch (bionic_name) {
    case 39: return sysconf(_SC_PAGESIZE);
    case 96: return sysconf(_SC_NPROCESSORS_CONF);
    case 97: return sysconf(_SC_NPROCESSORS_ONLN);
    default: return sysconf(bionic_name);
    }
}

static int shim_android_log_print(int prio, const char *tag, const char *fmt,
                                  uint64_t g3, uint64_t g4, uint64_t g5, uint64_t g6, uint64_t g7,
                                  double d0, double d1, double d2, double d3,
                                  double d4, double d5, double d6, double d7) {
    if (prio < g_min_log_prio) return 0;
    uint64_t gp[5] = {g3, g4, g5, g6, g7};
    double fp[8] = {d0, d1, d2, d3, d4, d5, d6, d7};
    Aapcs64Args a = { gp, 0, 5, fp, 0, 8, NULL };
    char buf[1024];
    int n = aapcs64_format(buf, sizeof(buf), fmt, &a);
    fprintf(stderr, "[audiox/%s] %s\n", tag ? tag : "?", buf);
    return n;
}

static int shim_system_property_get(const char *name, char *value) {
    (void)name;
    if (value) value[0] = '\0';
    return 0;
}

static void shim_assert2(const char *file, int line, const char *func, const char *expr) {
    fprintf(stderr, "[audiox] ASSERT FAILED %s:%d (%s): %s\n",
            file ? file : "?", line, func ? func : "?", expr ? expr : "?");
    abort();
}

static void shim_set_abort_message(const char *msg) {
    fprintf(stderr, "[audiox] abort: %s\n", msg ? msg : "(null)");
}

static void shim_stack_chk_fail(void) {
    fprintf(stderr, "[audiox] stack check failed\n");
    abort();
}

static int shim_cxa_atexit(void (*fn)(void *), void *arg, void *dso) {
    (void)fn; (void)arg; (void)dso;
    return 0;
}
static void shim_cxa_finalize(void *dso) { (void)dso; }
static int shim_dl_iterate_phdr(void *cb, void *data) { (void)cb; (void)data; return 0; }

static int shim_open(const char *path, int bionic_flags, int mode_arg) {
    int flags = 0;
    int acc = bionic_flags & 3;
    if (acc == 0) flags |= O_RDONLY;
    else if (acc == 1) flags |= O_WRONLY;
    else if (acc == 2) flags |= O_RDWR;
    // Bionic O_CREAT=0100, O_TRUNC=01000, O_APPEND=02000
    if (bionic_flags & 0100) flags |= O_CREAT;
    if (bionic_flags & 01000) flags |= O_TRUNC;
    if (bionic_flags & 02000) flags |= O_APPEND;
    mode_t mode = (flags & O_CREAT) ? (mode_t)mode_arg : 0644;
    return open(path, flags, mode);
}

static int shim_islower(int c) { return islower(c); }
static int shim_isxdigit(int c) { return isxdigit(c); }

// Minimal C++ ABI for liboplus_audiox.so (operator new/delete + shared_weak_count)
static void *shim_cpp_new(size_t n) { return malloc(n ? n : 1); }
static void shim_cpp_delete(void *p) { free(p); }
static void shim_shared_weak_noop(void *self) { (void)self; }
static uintptr_t g_fake_vtable[8] = {0};
static uintptr_t g_fake_typeinfo[4] = {0};

// ---------------------------------------------------------------------------
// 4. Symbol Lookup Table
// ---------------------------------------------------------------------------
typedef struct {
    const char *name;
    void *addr;
} SymEntry;

static const SymEntry kShimTable[] = {
    // Android / Bionic specifics
    {"__errno", (void *)shim_bionic_errno},
    {"__sF", (void *)g_bionic_sF},
    {"__android_log_print", (void *)shim_android_log_print},
    {"__system_property_get", (void *)shim_system_property_get},
    {"__assert2", (void *)shim_assert2},
    {"android_set_abort_message", (void *)shim_set_abort_message},
    {"__stack_chk_fail", (void *)shim_stack_chk_fail},
    {"__cxa_atexit", (void *)shim_cxa_atexit},
    {"__cxa_finalize", (void *)shim_cxa_finalize},
    {"dl_iterate_phdr", (void *)shim_dl_iterate_phdr},
    {"getauxval", (void *)shim_getauxval},
    {"sysconf", (void *)shim_sysconf},
    {"sincos", (void *)shim_sincos},
    {"sincosf", (void *)shim_sincosf},
    {"open", (void *)shim_open},
    {"islower", (void *)shim_islower},
    {"isxdigit", (void *)shim_isxdigit},

    // Minimal C++ ABI
    {"_Znwm", (void *)shim_cpp_new},
    {"_ZdlPv", (void *)shim_cpp_delete},
    {"_ZNSt6__ndk119__shared_weak_count14__release_weakEv", (void *)shim_shared_weak_noop},
    {"_ZNSt6__ndk119__shared_weak_countD2Ev", (void *)shim_shared_weak_noop},
    {"_ZTINSt6__ndk119__shared_weak_countE", (void *)g_fake_typeinfo},
    {"_ZTVN10__cxxabiv120__si_class_type_infoE", (void *)g_fake_vtable},

    // pthreads (ABI-bridged)
    {"pthread_mutexattr_init", (void *)shim_pthread_mutexattr_init},
    {"pthread_mutexattr_destroy", (void *)shim_pthread_mutexattr_destroy},
    {"pthread_mutexattr_settype", (void *)shim_pthread_mutexattr_settype},
    {"pthread_mutex_init", (void *)shim_pthread_mutex_init},
    {"pthread_mutex_destroy", (void *)shim_pthread_mutex_destroy},
    {"pthread_mutex_lock", (void *)shim_pthread_mutex_lock},
    {"pthread_mutex_trylock", (void *)shim_pthread_mutex_trylock},
    {"pthread_mutex_unlock", (void *)shim_pthread_mutex_unlock},
    {"pthread_cond_init", (void *)shim_pthread_cond_init},
    {"pthread_cond_destroy", (void *)shim_pthread_cond_destroy},
    {"pthread_cond_wait", (void *)shim_pthread_cond_wait},
    {"pthread_cond_timedwait", (void *)shim_pthread_cond_timedwait},
    {"pthread_cond_signal", (void *)shim_pthread_cond_signal},
    {"pthread_cond_broadcast", (void *)shim_pthread_cond_broadcast},
    {"pthread_once", (void *)shim_pthread_once},
    {"pthread_key_create", (void *)shim_pthread_key_create},
    {"pthread_getspecific", (void *)shim_pthread_getspecific},
    {"pthread_setspecific", (void *)shim_pthread_setspecific},
    {"pthread_create", (void *)shim_pthread_create},
    {"pthread_join", (void *)pthread_join},
    {"pthread_detach", (void *)pthread_detach},
    {"pthread_self", (void *)pthread_self},
    {"pthread_equal", (void *)pthread_equal},

    // stdio (with __sF remapping)
    {"fopen", (void *)fopen},
    {"fclose", (void *)shim_fclose},
    {"fread", (void *)shim_fread},
    {"fwrite", (void *)shim_fwrite},
    {"fseek", (void *)shim_fseek},
    {"feof", (void *)shim_feof},
    {"ferror", (void *)shim_ferror},
    {"fflush", (void *)shim_fflush},
    {"fgets", (void *)shim_fgets},
    {"fputc", (void *)shim_fputc},
    {"fileno", (void *)shim_fileno},
    {"vfprintf", (void *)shim_vfprintf},
    {"printf", (void *)shim_printf},
    {"puts", (void *)puts},
    {"putchar", (void *)putchar},
    {"snprintf", (void *)shim_snprintf},
    {"sprintf", (void *)shim_sprintf},
    {"sscanf", (void *)shim_sscanf},
    {"fscanf", (void *)shim_fscanf},
    {"vasprintf", (void *)shim_vasprintf},

    // memory / string / stdlib
    {"malloc", (void *)malloc},
    {"calloc", (void *)calloc},
    {"realloc", (void *)realloc},
    {"free", (void *)free},
    {"posix_memalign", (void *)posix_memalign},
    {"bsearch", (void *)bsearch},
    {"abort", (void *)abort},
    {"memcpy", (void *)memcpy},
    {"memmove", (void *)memmove},
    {"memset", (void *)memset},
    {"memcmp", (void *)memcmp},
    {"memchr", (void *)memchr},
    {"strlen", (void *)strlen},
    {"strnlen", (void *)strnlen},
    {"strcmp", (void *)strcmp},
    {"strncmp", (void *)strncmp},
    {"strncpy", (void *)strncpy},
    {"strdup", (void *)strdup},
    {"strerror_r", (void *)strerror_r},

    // POSIX I/O & time
    {"read", (void *)read},
    {"close", (void *)close},
    {"fsync", (void *)fsync},
    {"mkdir", (void *)mkdir},
    {"remove", (void *)remove},
    {"opendir", (void *)opendir},
    {"readdir", (void *)readdir},
    {"closedir", (void *)closedir},
    {"gettimeofday", (void *)gettimeofday},
    {"nanosleep", (void *)nanosleep},
    {"sched_yield", (void *)sched_yield},
    {"openlog", (void *)openlog},
    {"syslog", (void *)shim_syslog},
    {"closelog", (void *)closelog},

    // libm
    {"sinf", (void *)sinf},
    {"cosf", (void *)cosf},
    {"tanf", (void *)tanf},
    {"asinf", (void *)asinf},
    {"acosf", (void *)acosf},
    {"atanf", (void *)atanf},
    {"atan2f", (void *)atan2f},
    {"sinhf", (void *)sinhf},
    {"coshf", (void *)coshf},
    {"tanhf", (void *)tanhf},
    {"asinhf", (void *)asinhf},
    {"acoshf", (void *)acoshf},
    {"atanhf", (void *)atanhf},
    {"expf", (void *)expf},
    {"exp2f", (void *)exp2f},
    {"log", (void *)log},
    {"logf", (void *)logf},
    {"log1pf", (void *)log1pf},
    {"log2f", (void *)log2f},
    {"log10f", (void *)log10f},
    {"pow", (void *)pow},
    {"powf", (void *)powf},
    {"fmodf", (void *)fmodf},
    {"frexp", (void *)frexp},
    {"ldexp", (void *)ldexp},
    {"erf", (void *)erf},
    {"erff", (void *)erff},
    {"erfcf", (void *)erfcf},
};

void *audiox_bionic_resolve(const char *sym_name, void *ctx) {
    (void)ctx;
    if (!sym_name) return NULL;
    size_t n = sizeof(kShimTable) / sizeof(kShimTable[0]);
    for (size_t i = 0; i < n; i++) {
        if (strcmp(kShimTable[i].name, sym_name) == 0) {
            return kShimTable[i].addr;
        }
    }
    return NULL;
}
