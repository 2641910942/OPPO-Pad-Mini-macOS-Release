// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors.
//
// opd-audioxd: isolated macOS ARM64 userspace audio daemon bridging
// OPDAudioX.driver (CoreAudio HAL shared-memory ring) -> native AArch64
// OplusAudioX DSP (liboplus_audiox.so + native MNN + SPK_*_lvl*.bin +
// SPAT_AUDIOX_ROOMMODEL_*_SPK.bin) -> hardware "OPPO Pad Mini Speakers".
//
// Features:
//  - Zero idle CPU / zero idle power draw (stops HAL AudioUnit when no app plays)
//  - Real-time macOS Volume +/- mirroring to hardware Speaker + dynamic lvl1..5 switching
//  - Live scene switching (music/movie/common/game1/game2/voice) & instant bypass A/B
//    via /tmp/opd-audiox.conf

#include "audiox_engine.h"
#include "audiox_shm.h"
#include "audiox_tuning.h"

#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#define TARGET_PREFILL_FRAMES 960u   // 20 ms target buffer ahead of consumer
#define MAX_DRIFT_FRAMES      3840u  // 80 ms max lag before catching up
#define OUT_FIFO_FRAMES       2048u  // power-of-2 processed output FIFO
#define OUT_FIFO_MASK         (OUT_FIFO_FRAMES - 1u)

static volatile sig_atomic_t g_quit = 0;

typedef struct {
    OpdAudioxShm *shm;
    AudioxEngine *eng;
    pthread_mutex_t eng_lock;

    AudioDeviceID hw_dev;
    char          hw_name[128];
    AudioUnit     au;
    int           au_started;

    uint32_t last_io_gen;
    uint32_t last_vol_seq;
    float    cur_vol_scalar;
    uint32_t cur_muted;

    AudioxScene want_scene;
    int         want_bypass;
    AudioxTuning tuning; // immutable after startup
    _Atomic int render_mode;
    int previous_render_mode; // render-thread owned while AU is running
    PersonalEq user_eq;
    AudioxVolumeMap volume_map;
    uint32_t render_io_gen; // render-thread owned while AU is running
    OSStatus last_stop_error;

    // Consumer ring state (AudioUnit RT thread)
    uint64_t rd_pos;
    float    in_accum[AUDIOX_BLOCK_FRAMES * OPD_AUDIOX_CHANNELS];
    uint32_t in_accum_frames;
    float    out_block[AUDIOX_BLOCK_FRAMES * OPD_AUDIOX_CHANNELS];

    float    out_fifo[OUT_FIFO_FRAMES * OPD_AUDIOX_CHANNELS];
    uint32_t out_rd;
    uint32_t out_wr;

    // Telemetry
    _Atomic uint64_t blocks_ok;
    _Atomic uint64_t blocks_err;
    _Atomic uint64_t underruns;
    _Atomic uint64_t total_proc_us;
} DaemonCtx;

static void on_sig(int s) { (void)s; g_quit = 1; }

static uint64_t now_us(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000000ull + (uint64_t)tv.tv_usec;
}

static float bits_to_float(uint32_t u) {
    float f = 0.0f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

static uint32_t float_to_bits(float f) {
    uint32_t u = 0;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static OpdAudioxShm *open_shm(void) {
    int fd = open(OPD_AUDIOX_SHM_PATH, O_RDWR | O_CREAT, 0666);
    if (fd < 0) return NULL;
    fchmod(fd, 0666);
    struct stat st;
    if (fstat(fd, &st) != 0 || (size_t)st.st_size < sizeof(OpdAudioxShm)) {
        if (ftruncate(fd, (off_t)sizeof(OpdAudioxShm)) != 0) {
            close(fd);
            return NULL;
        }
    }
    void *p = mmap(NULL, sizeof(OpdAudioxShm), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return NULL;
    OpdAudioxShm *shm = (OpdAudioxShm *)p;
    if (shm->magic != OPD_AUDIOX_SHM_MAGIC || shm->version != OPD_AUDIOX_SHM_VERSION) {
        memset(shm, 0, sizeof(*shm));
        shm->magic = OPD_AUDIOX_SHM_MAGIC;
        shm->version = OPD_AUDIOX_SHM_VERSION;
        shm->sample_rate = OPD_AUDIOX_SAMPLE_RATE;
        shm->channels = OPD_AUDIOX_CHANNELS;
        shm->ring_frames = OPD_AUDIOX_RING_FRAMES;
        atomic_store(&shm->vol_scalar_bits, float_to_bits(0.75f));
        atomic_store(&shm->muted, 0u);
        atomic_store(&shm->vol_seq, 1u);
    }
    return shm;
}

static void cfstr_to_cstr(CFStringRef s, char *buf, size_t sz) {
    if (!s || !CFStringGetCString(s, buf, (CFIndex)sz, kCFStringEncodingUTF8)) {
        if (sz > 0) buf[0] = '\0';
    }
}

static AudioDeviceID find_hw_speaker_device(char *out_name, size_t out_sz) {
    AudioObjectPropertyAddress addr = {
        kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain
    };
    UInt32 sz = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &addr, 0, NULL, &sz) != noErr || sz == 0) {
        return kAudioObjectUnknown;
    }
    size_t cnt = sz / sizeof(AudioDeviceID);
    AudioDeviceID *devs = (AudioDeviceID *)malloc(sz);
    if (!devs) return kAudioObjectUnknown;
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL, &sz, devs) != noErr) {
        free(devs);
        return kAudioObjectUnknown;
    }

    AudioDeviceID found = kAudioObjectUnknown;
    for (size_t i = 0; i < cnt; i++) {
        AudioDeviceID d = devs[i];
        // Check output stream count > 0
        AudioObjectPropertyAddress saddr = {
            kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain
        };
        UInt32 ssz = 0;
        if (AudioObjectGetPropertyDataSize(d, &saddr, 0, NULL, &ssz) != noErr || ssz == 0) continue;

        CFStringRef uid = NULL, name = NULL;
        UInt32 psz = sizeof(CFStringRef);
        AudioObjectPropertyAddress uaddr = {
            kAudioDevicePropertyDeviceUID, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain
        };
        AudioObjectPropertyAddress naddr = {
            kAudioObjectPropertyName, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain
        };
        char uid_s[128] = "", name_s[128] = "";
        if (AudioObjectGetPropertyData(d, &uaddr, 0, NULL, &psz, &uid) == noErr && uid) {
            cfstr_to_cstr(uid, uid_s, sizeof(uid_s));
            CFRelease(uid);
        }
        psz = sizeof(CFStringRef);
        if (AudioObjectGetPropertyData(d, &naddr, 0, NULL, &psz, &name) == noErr && name) {
            cfstr_to_cstr(name, name_s, sizeof(name_s));
            CFRelease(name);
        }
        // NEVER bind to ourselves!
        if (strcmp(uid_s, OPD_AUDIOX_PLUGIN_UID) == 0) continue;

        if (strcmp(uid_s, "Speaker") == 0 || strstr(name_s, "OPPO Pad Mini Speakers") != NULL) {
            found = d;
            snprintf(out_name, out_sz, "%s", name_s[0] ? name_s : uid_s);
            break;
        }
    }
    free(devs);
    return found;
}

// Query the native device once per table entry during startup, outside RT.
static int native_db_converter(void *opaque, float db, float *scalar) {
    const AudioDeviceID dev=*(const AudioDeviceID *)opaque;
    Float32 v=db;
    UInt32 bytes=sizeof(v);
    AudioObjectPropertyAddress q={kAudioDevicePropertyVolumeDecibelsToScalar,
                                  kAudioDevicePropertyScopeOutput,kAudioObjectPropertyElementMain};
    if (dev==kAudioObjectUnknown || !AudioObjectHasProperty(dev,&q) ||
        AudioObjectGetPropertyData(dev,&q,0,NULL,&bytes,&v)!=noErr) return -1;
    *scalar=v;
    return 0;
}

static void reset_warm_stream(DaemonCtx *ctx,uint64_t pos,uint32_t gen) {
    audiox_reset_warm_stream(&ctx->user_eq,&ctx->rd_pos,&ctx->in_accum_frames,
                             &ctx->out_rd,&ctx->out_wr,pos);
    ctx->render_io_gen=gen;
}

static void mirror_hw_volume(AudioDeviceID hw_dev, float scalar, uint32_t muted) {
    if (hw_dev == kAudioObjectUnknown) return;
    if (scalar < 0.0f) scalar = 0.0f;
    if (scalar > 1.0f) scalar = 1.0f;
    Float32 v = scalar;
    UInt32 m = muted ? 1u : 0u;

    for (UInt32 elem = 0; elem <= 2; elem++) {
        AudioObjectPropertyAddress va = {
            kAudioDevicePropertyVolumeScalar, kAudioObjectPropertyScopeOutput, elem
        };
        Boolean settable = false;
        if (AudioObjectHasProperty(hw_dev, &va) &&
            AudioObjectIsPropertySettable(hw_dev, &va, &settable) == noErr && settable) {
            AudioObjectSetPropertyData(hw_dev, &va, 0, NULL, sizeof(v), &v);
        }
        AudioObjectPropertyAddress ma = {
            kAudioDevicePropertyMute, kAudioObjectPropertyScopeOutput, elem
        };
        settable = false;
        if (AudioObjectHasProperty(hw_dev, &ma) &&
            AudioObjectIsPropertySettable(hw_dev, &ma, &settable) == noErr && settable) {
            AudioObjectSetPropertyData(hw_dev, &ma, 0, NULL, sizeof(m), &m);
        }
    }
}

static OSStatus render_callback(void *inRefCon, AudioUnitRenderActionFlags *ioActionFlags,
                                const AudioTimeStamp *inTimeStamp, UInt32 inBusNumber,
                                UInt32 inNumberFrames, AudioBufferList *ioData) {
    (void)ioActionFlags; (void)inTimeStamp; (void)inBusNumber;
    DaemonCtx *ctx = (DaemonCtx *)inRefCon;
    if (!ioData || ioData->mNumberBuffers < 1 || !ioData->mBuffers[0].mData) return noErr;
    const int is_planar_out = (ioData->mNumberBuffers >= 2 && ioData->mBuffers[1].mData != NULL);
    float *dst0 = (float *)ioData->mBuffers[0].mData;
    float *dst1 = is_planar_out ? (float *)ioData->mBuffers[1].mData : NULL;
    const uint32_t need = inNumberFrames;

    // Drain SHM ring into 480-frame DSP blocks until out_fifo has enough frames
    uint32_t gen=atomic_load_explicit(&ctx->shm->io_gen,memory_order_acquire);
    uint64_t wr = atomic_load_explicit(&ctx->shm->write_frames, memory_order_acquire);
    if (ctx->tuning==AUDIOX_TUNING_WARM && gen!=ctx->render_io_gen)
        reset_warm_stream(ctx,wr,gen);
    if (wr < ctx->rd_pos || (wr - ctx->rd_pos) > MAX_DRIFT_FRAMES) {
        ctx->rd_pos = (wr > TARGET_PREFILL_FRAMES) ? (wr - TARGET_PREFILL_FRAMES) : 0;
        ctx->in_accum_frames = 0;
        if (ctx->tuning==AUDIOX_TUNING_WARM)
            reset_warm_stream(ctx,ctx->rd_pos,gen);
    }

    while ((ctx->out_wr - ctx->out_rd) < need) {
        uint64_t avail = (wr > ctx->rd_pos) ? (wr - ctx->rd_pos) : 0;
        uint32_t want_in = AUDIOX_BLOCK_FRAMES - ctx->in_accum_frames;
        if (avail < want_in) break;

        uint32_t pulled = 0;
        while (pulled < want_in) {
            uint32_t idx = (uint32_t)(ctx->rd_pos & OPD_AUDIOX_RING_MASK);
            uint32_t chunk = OPD_AUDIOX_RING_FRAMES - idx;
            if (chunk > (want_in - pulled)) chunk = want_in - pulled;
            memcpy(&ctx->in_accum[(ctx->in_accum_frames + pulled) * OPD_AUDIOX_CHANNELS],
                   &ctx->shm->pcm[idx * OPD_AUDIOX_CHANNELS],
                   (size_t)chunk * OPD_AUDIOX_CHANNELS * sizeof(float));
            ctx->rd_pos += chunk;
            pulled += chunk;
        }
        ctx->in_accum_frames += pulled;

        if (ctx->in_accum_frames == AUDIOX_BLOCK_FRAMES) {
            uint64_t t0 = now_us();
            int rc = -1;
            const int mode=atomic_load_explicit(&ctx->render_mode,memory_order_relaxed);
            if (mode!=ctx->previous_render_mode) {
                if (ctx->tuning == AUDIOX_TUNING_WARM) peq_reset(&ctx->user_eq);
                ctx->previous_render_mode=mode;
            }
            if (audiox_process_tuning(&ctx->user_eq,(AudioxRenderMode)mode,
                                       ctx->in_accum,ctx->out_block,AUDIOX_BLOCK_FRAMES)) {
                rc=0;
            } else if (pthread_mutex_trylock(&ctx->eng_lock) == 0) {
                rc = audiox_engine_process_f32_480(ctx->eng, ctx->in_accum, ctx->out_block);
                pthread_mutex_unlock(&ctx->eng_lock);
            } else {
                // Config reload in progress: clean transparent pass-through for this 10 ms block
                memcpy(ctx->out_block, ctx->in_accum, sizeof(ctx->out_block));
                rc = 0;
            }
            uint64_t dt = now_us() - t0;
            if (rc == 0) {
                atomic_fetch_add_explicit(&ctx->blocks_ok, 1u, memory_order_relaxed);
                atomic_fetch_add_explicit(&ctx->total_proc_us, dt, memory_order_relaxed);
            } else {
                atomic_fetch_add_explicit(&ctx->blocks_err, 1u, memory_order_relaxed);
                memcpy(ctx->out_block, ctx->in_accum, sizeof(ctx->out_block));
            }
            ctx->in_accum_frames = 0;

            for (uint32_t i = 0; i < AUDIOX_BLOCK_FRAMES; i++) {
                uint32_t oi = (ctx->out_wr + i) & OUT_FIFO_MASK;
                ctx->out_fifo[oi * 2 + 0] = ctx->out_block[i * 2 + 0];
                ctx->out_fifo[oi * 2 + 1] = ctx->out_block[i * 2 + 1];
            }
            ctx->out_wr += AUDIOX_BLOCK_FRAMES;
        }
    }
    // If a new epoch began during this callback, discard queued old output
    // instead of allowing it into the new stream. Next callback starts clean.
    if (ctx->tuning==AUDIOX_TUNING_WARM) {
        uint32_t latest=atomic_load_explicit(&ctx->shm->io_gen,memory_order_acquire);
        if(latest!=ctx->render_io_gen)
            reset_warm_stream(ctx,atomic_load_explicit(&ctx->shm->write_frames,memory_order_acquire),latest);
    }
    atomic_store_explicit(&ctx->shm->read_frames, ctx->rd_pos, memory_order_release);

    uint32_t have = ctx->out_wr - ctx->out_rd;
    uint32_t copy_n = (have >= need) ? need : have;
    if (is_planar_out) {
        for (uint32_t i = 0; i < copy_n; i++) {
            uint32_t oi = (ctx->out_rd + i) & OUT_FIFO_MASK;
            dst0[i] = ctx->out_fifo[oi * 2 + 0];
            dst1[i] = ctx->out_fifo[oi * 2 + 1];
        }
        if (copy_n < need) {
            memset(&dst0[copy_n], 0, (size_t)(need - copy_n) * sizeof(float));
            memset(&dst1[copy_n], 0, (size_t)(need - copy_n) * sizeof(float));
        }
    } else {
        for (uint32_t i = 0; i < copy_n; i++) {
            uint32_t oi = (ctx->out_rd + i) & OUT_FIFO_MASK;
            dst0[i * 2 + 0] = ctx->out_fifo[oi * 2 + 0];
            dst0[i * 2 + 1] = ctx->out_fifo[oi * 2 + 1];
        }
        if (copy_n < need) {
            memset(&dst0[copy_n * 2], 0, (size_t)(need - copy_n) * 2u * sizeof(float));
        }
    }
    ctx->out_rd += copy_n;
    if (copy_n < need && atomic_load_explicit(&ctx->shm->io_running, memory_order_relaxed)) {
        atomic_fetch_add_explicit(&ctx->underruns, 1u, memory_order_relaxed);
    }
    return noErr;
}

static int setup_audio_unit(DaemonCtx *ctx) {
    AudioComponentDescription desc = {
        kAudioUnitType_Output, kAudioUnitSubType_HALOutput, kAudioUnitManufacturer_Apple, 0, 0
    };
    AudioComponent comp = AudioComponentFindNext(NULL, &desc);
    if (!comp) return -1;
    if (AudioComponentInstanceNew(comp, &ctx->au) != noErr) return -2;

    UInt32 en = 1, dis = 0;
    AudioUnitSetProperty(ctx->au, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Output, 0, &en, sizeof(en));
    AudioUnitSetProperty(ctx->au, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Input, 1, &dis, sizeof(dis));

    OSStatus st = AudioUnitSetProperty(ctx->au, kAudioOutputUnitProperty_CurrentDevice,
                                       kAudioUnitScope_Global, 0, &ctx->hw_dev, sizeof(ctx->hw_dev));
    if (st != noErr) {
        fprintf(stderr, "[opd-audioxd] set CurrentDevice(%u) failed st=%d\n", (unsigned)ctx->hw_dev, (int)st);
        AudioComponentInstanceDispose(ctx->au);
        ctx->au = NULL;
        return -3;
    }

    AudioStreamBasicDescription asbd;
    memset(&asbd, 0, sizeof(asbd));
    asbd.mSampleRate       = (Float64)OPD_AUDIOX_SAMPLE_RATE;
    asbd.mFormatID         = kAudioFormatLinearPCM;
    asbd.mFormatFlags      = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
    asbd.mBytesPerPacket   = 8;
    asbd.mFramesPerPacket  = 1;
    asbd.mBytesPerFrame    = 8;
    asbd.mChannelsPerFrame = 2;
    asbd.mBitsPerChannel   = 32;
    st = AudioUnitSetProperty(ctx->au, kAudioUnitProperty_StreamFormat,
                              kAudioUnitScope_Input, 0, &asbd, sizeof(asbd));
    if (st != noErr) {
        fprintf(stderr, "[opd-audioxd] set StreamFormat failed st=%d\n", (int)st);
        AudioComponentInstanceDispose(ctx->au);
        ctx->au = NULL;
        return -4;
    }

    AURenderCallbackStruct cb = { render_callback, ctx };
    st = AudioUnitSetProperty(ctx->au, kAudioUnitProperty_SetRenderCallback,
                              kAudioUnitScope_Input, 0, &cb, sizeof(cb));
    if (st != noErr || AudioUnitInitialize(ctx->au) != noErr) {
        fprintf(stderr, "[opd-audioxd] AudioUnitInitialize failed st=%d\n", (int)st);
        AudioComponentInstanceDispose(ctx->au);
        ctx->au = NULL;
        return -5;
    }
    return 0;
}

static void poll_control_file(DaemonCtx *ctx) {
    FILE *fp = fopen(OPD_AUDIOX_CTRL_PATH, "r");
    if (!fp) return;
    char line[128];
    while (fgets(line, sizeof(line), fp)) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        if (strncmp(line, "scene=", 6) == 0) {
            int s = audiox_parse_scene(line + 6);
            if (s >= 0) ctx->want_scene = (AudioxScene)s;
        } else if (strncmp(line, "bypass=", 7) == 0) {
            ctx->want_bypass = (atoi(line + 7) != 0) ? 1 : 0;
        }
    }
    fclose(fp);
}

static void write_status_file(DaemonCtx *ctx, int vol_idx) {
    FILE *fp = fopen(OPD_AUDIOX_STATUS_PATH ".tmp", "w");
    if (!fp) return;
    uint64_t bok = atomic_load_explicit(&ctx->blocks_ok, memory_order_relaxed);
    uint64_t berr = atomic_load_explicit(&ctx->blocks_err, memory_order_relaxed);
    uint64_t ur = atomic_load_explicit(&ctx->underruns, memory_order_relaxed);
    uint64_t us = atomic_load_explicit(&ctx->total_proc_us, memory_order_relaxed);
    double avg_us = bok ? ((double)us / (double)bok) : 0.0;
    fprintf(fp,
            "alive=1\n"
            "version=0x%08x\n"
            "hw_device=%s\n"
            "io_running=%d\n"
            "scene=%s\n"
            "bypass=%d\n"
            "vol_scalar=%.3f\n"
            "muted=%u\n"
            "vol_idx=%d\n"
            "vol_lvl=%d\n"
            "blocks_ok=%llu\n"
            "blocks_err=%llu\n"
            "underruns=%llu\n"
            "avg_us_per_10ms=%.1f\n",
            audiox_engine_version(ctx->eng),
            ctx->hw_name,
            ctx->au_started,
            audiox_scene_name(ctx->want_scene),
            ctx->want_bypass,
            ctx->cur_vol_scalar,
            ctx->cur_muted,
            vol_idx,
            audiox_vol_index_to_level(vol_idx),
            (unsigned long long)bok,
            (unsigned long long)berr,
            (unsigned long long)ur,
            avg_us);
    fprintf(fp,"volume_mapping=%s\n",ctx->volume_map.warm?"warm":"stock");
    fprintf(fp,"tuning_profile=%s\ncustom_eq=%s\n",
            ctx->tuning == AUDIOX_TUNING_WARM ? "warm" : "stock",
            atomic_load_explicit(&ctx->render_mode,memory_order_relaxed)==AUDIOX_RENDER_WARM ? "on" : "off");
    fclose(fp);
    rename(OPD_AUDIOX_STATUS_PATH ".tmp", OPD_AUDIOX_STATUS_PATH);
    chmod(OPD_AUDIOX_STATUS_PATH, 0644);
}

int main(int argc, char **argv) {
    const char *fw_dir = "/Users/macos/Library/Firmware/audiox";
    AudioxScene init_scene = AUDIOX_SCENE_MUSIC;
    AudioxTuning tuning=AUDIOX_TUNING_STOCK;
    int verbose = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--fw-dir") == 0 && i + 1 < argc) fw_dir = argv[++i];
        else if (strcmp(argv[i], "--scene") == 0 && i + 1 < argc) {
            int s = audiox_parse_scene(argv[++i]);
            if (s >= 0) init_scene = (AudioxScene)s;
        } else if (strcmp(argv[i], "--tuning-profile") == 0) {
            if (i+1>=argc) { fprintf(stderr,"--tuning-profile requires stock or warm\n"); return 2; }
            const char *name=argv[++i];
            if (strcmp(name,"warm")==0) tuning=AUDIOX_TUNING_WARM;
            else if (strcmp(name,"stock")==0) tuning=AUDIOX_TUNING_STOCK;
            else { fprintf(stderr,"Unknown tuning profile: %s\n",name); return 2; }
        } else if (strcmp(argv[i], "--verbose") == 0) verbose = 1;
    }

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    DaemonCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    pthread_mutex_init(&ctx.eng_lock, NULL);
    ctx.want_scene = init_scene;
    ctx.want_bypass = 0;
    ctx.tuning=tuning;
    // Opt-in only. A failed optional EQ must not prevent stock audio startup.
    if (ctx.tuning == AUDIOX_TUNING_WARM && peq_init(&ctx.user_eq)!=0) {
        fprintf(stderr,"[opd-audioxd] warm tuning initialization failed; using stock tuning\n");
        ctx.tuning=AUDIOX_TUNING_STOCK;
    }
    atomic_init(&ctx.render_mode,audiox_render_mode(ctx.tuning,ctx.want_bypass));
    ctx.previous_render_mode=-1;

    ctx.shm = open_shm();
    if (!ctx.shm) {
        fprintf(stderr, "[opd-audioxd] FATAL: failed to open shared memory %s\n", OPD_AUDIOX_SHM_PATH);
        return 1;
    }

    ctx.cur_vol_scalar = bits_to_float(atomic_load(&ctx.shm->vol_scalar_bits));
    if (!isfinite(ctx.cur_vol_scalar) || ctx.cur_vol_scalar < 0.0f || ctx.cur_vol_scalar > 1.0f) ctx.cur_vol_scalar = 0.75f;
    ctx.cur_muted = atomic_load(&ctx.shm->muted) ? 1u : 0u;
    ctx.hw_dev = find_hw_speaker_device(ctx.hw_name, sizeof(ctx.hw_name));
    if (ctx.hw_dev == kAudioObjectUnknown) {
        fprintf(stderr, "[opd-audioxd] FATAL: hardware 'OPPO Pad Mini Speakers' not found\n");
        return 1;
    }
    audiox_volume_map_init(&ctx.volume_map,ctx.tuning,native_db_converter,&ctx.hw_dev);
    if(ctx.tuning==AUDIOX_TUNING_WARM && !ctx.volume_map.warm)
        fprintf(stderr,"[opd-audioxd] native dB conversion unavailable or nonmonotonic; using stock volume mapping\n");
    float hw_scalar=audiox_volume_map_scalar(&ctx.volume_map,ctx.cur_vol_scalar);
    int vol_idx=(int)lroundf(hw_scalar*16.0f);

    ctx.eng = audiox_engine_create(fw_dir, init_scene, vol_idx, verbose);
    if (!ctx.eng) {
        fprintf(stderr, "[opd-audioxd] FATAL: failed to initialize OplusAudioX engine from '%s'\n", fw_dir);
        return 1;
    }

    if (setup_audio_unit(&ctx) != 0) {
        audiox_engine_destroy(ctx.eng);
        return 1;
    }

    // Initialize default control file if missing
    if (access(OPD_AUDIOX_CTRL_PATH, R_OK) != 0) {
        FILE *cf = fopen(OPD_AUDIOX_CTRL_PATH, "w");
        if (cf) {
            fprintf(cf, "scene=%s\nbypass=0\n", audiox_scene_name(init_scene));
            fclose(cf);
            chmod(OPD_AUDIOX_CTRL_PATH, 0666);
        }
    }

    poll_control_file(&ctx);
    atomic_store_explicit(&ctx.render_mode,audiox_render_mode(ctx.tuning,ctx.want_bypass),memory_order_relaxed);
    mirror_hw_volume(ctx.hw_dev, hw_scalar, ctx.cur_muted);
    ctx.last_vol_seq = atomic_load(&ctx.shm->vol_seq);

    fprintf(stderr, "[opd-audioxd] READY: OplusAudioX v0x%08x -> hw='%s' (devID=%u) scene=%s vol_idx=%d (lvl%d)\n",
            audiox_engine_version(ctx.eng), ctx.hw_name, (unsigned)ctx.hw_dev,
            audiox_scene_name(init_scene), vol_idx, audiox_vol_index_to_level(vol_idx));

    uint64_t last_status_us = 0;
    AudioxScene applied_scene = init_scene;
    int applied_vol_idx = vol_idx;

    while (!g_quit) {
        uint64_t now = now_us();
        atomic_store_explicit(&ctx.shm->daemon_alive_us, now, memory_order_relaxed);

        // 1. Poll live control file (scene & bypass)
        poll_control_file(&ctx);
        atomic_store_explicit(&ctx.render_mode,audiox_render_mode(ctx.tuning,ctx.want_bypass),memory_order_relaxed);

        // 2. Poll volume / mute updates from OPDAudioX.driver
        uint32_t vseq = atomic_load_explicit(&ctx.shm->vol_seq, memory_order_acquire);
        if (vseq != ctx.last_vol_seq) {
            ctx.last_vol_seq = vseq;
            ctx.cur_vol_scalar = bits_to_float(atomic_load_explicit(&ctx.shm->vol_scalar_bits, memory_order_relaxed));
            ctx.cur_muted = atomic_load_explicit(&ctx.shm->muted, memory_order_relaxed) ? 1u : 0u;
            hw_scalar=audiox_volume_map_scalar(&ctx.volume_map,ctx.cur_vol_scalar);
            mirror_hw_volume(ctx.hw_dev,hw_scalar,ctx.cur_muted);
            vol_idx=(int)lroundf(hw_scalar*16.0f);
        }

        // 3. Reconfigure OplusAudioX when scene or volume level changes
        if (ctx.want_scene != applied_scene || vol_idx != applied_vol_idx) {
            pthread_mutex_lock(&ctx.eng_lock);
            int rc = audiox_engine_configure(ctx.eng, ctx.want_scene, vol_idx, 0.0f);
            pthread_mutex_unlock(&ctx.eng_lock);
            if (rc == 0) {
                applied_scene = ctx.want_scene;
                applied_vol_idx = vol_idx;
            } else {
                // Retry even if the user returns to the last successful preset.
                applied_vol_idx = -1;
            }
        }

        // 4. Lazy AudioUnit start/stop (zero idle power when io_running == 0!)
        uint32_t running = atomic_load_explicit(&ctx.shm->io_running, memory_order_acquire);
        uint32_t gen = atomic_load_explicit(&ctx.shm->io_gen, memory_order_acquire);
        if (running && !ctx.au_started) {
            uint64_t wr = atomic_load_explicit(&ctx.shm->write_frames, memory_order_acquire);
            audiox_prepare_stream_start(ctx.tuning, &ctx.user_eq, &ctx.rd_pos,
                &ctx.in_accum_frames, &ctx.out_rd, &ctx.out_wr, wr, TARGET_PREFILL_FRAMES);
            if (ctx.tuning == AUDIOX_TUNING_WARM) ctx.render_io_gen = gen;
            ctx.previous_render_mode=-1;
            ctx.last_io_gen = gen;
            mirror_hw_volume(ctx.hw_dev, hw_scalar, ctx.cur_muted);
            if (AudioOutputUnitStart(ctx.au) == noErr) {
                ctx.au_started = 1;
                if (verbose) fprintf(stderr, "[opd-audioxd] AudioUnit STARTED (gen=%u)\n", gen);
            }
        } else if (!running && ctx.au_started) {
            OSStatus st=AudioOutputUnitStop(ctx.au);
            if(st==noErr) {
                ctx.au_started=0;
                ctx.last_stop_error=noErr;
                if(verbose) fprintf(stderr,"[opd-audioxd] AudioUnit STOPPED (idle)\n");
            } else if(st!=ctx.last_stop_error) {
                // Keep running state until quiesced. In particular, never
                // reset callback-owned EQ/FIFO state after a failed stop.
                ctx.last_stop_error=st;
                fprintf(stderr,"[opd-audioxd] AudioUnit stop failed st=%d; will retry\n",(int)st);
            }
        } else if (running && ctx.au_started && gen != ctx.last_io_gen) {
            ctx.last_io_gen = gen;
        }

        if (now - last_status_us >= 500000ull) {
            write_status_file(&ctx, vol_idx);
            last_status_us = now;
        }
        usleep(ctx.au_started ? 20000 : 50000);
    }

    if (ctx.au_started) AudioOutputUnitStop(ctx.au);
    if (ctx.au) {
        AudioUnitUninitialize(ctx.au);
        AudioComponentInstanceDispose(ctx.au);
    }
    audiox_engine_destroy(ctx.eng);
    return 0;
}
