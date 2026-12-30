// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef OPD_AUDIOX_TUNING_H
#define OPD_AUDIOX_TUNING_H
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef enum { AUDIOX_TUNING_STOCK = 0, AUDIOX_TUNING_WARM = 1 } AudioxTuning;
typedef enum { AUDIOX_RENDER_STOCK, AUDIOX_RENDER_BYPASS, AUDIOX_RENDER_WARM } AudioxRenderMode;

static inline AudioxRenderMode audiox_render_mode(AudioxTuning profile, int bypass) {
    if (bypass) return AUDIOX_RENDER_BYPASS;
    return profile == AUDIOX_TUNING_WARM ? AUDIOX_RENDER_WARM : AUDIOX_RENDER_STOCK;
}

// First keyboard step is -37.5 dB. Smooth ease-out grows faster at low
// volume, leaves fine control at high volume, and preserves full scale.
// Below the first step the caller blends native scalar to exact zero.
static inline float audiox_warm_target_db(float ui) {
    const float first=1.0f/16.0f;
    if (!isfinite(ui)) return -37.5f;
    float t=fmaxf(0.0f,fminf(1.0f,(ui-first)/(1.0f-first)));
    return -37.5f+37.5f*(t+0.55f*t*(1.0f-t));
}
// Resolve all 15 interior native scalars once before starting the AU. A
// partial or nonmonotonic conversion must never mix native and warm mappings.
typedef int (*AudioxDbConverter)(void *opaque, float db, float *scalar);
typedef struct { float points[17]; int warm; } AudioxVolumeMap;

static inline void audiox_volume_map_init(AudioxVolumeMap *m, AudioxTuning tuning,
                                          AudioxDbConverter convert, void *opaque) {
    m->warm=0;
    for (unsigned i=0;i<=16;i++) m->points[i]=(float)i/16.0f;
    if (tuning!=AUDIOX_TUNING_WARM || !convert) return;
    float proposed[17]={0};
    proposed[16]=1.0f;
    for (unsigned i=1;i<16;i++) {
        float v=0;
        if (convert(opaque,audiox_warm_target_db((float)i/16.0f),&v)!=0 ||
            !isfinite(v) || v<=0 || v>=1 || v<proposed[i-1]) return;
        proposed[i]=v;
    }
    memcpy(m->points,proposed,sizeof(proposed));
    m->warm=1;
}
static inline float audiox_volume_map_scalar(const AudioxVolumeMap *m, float ui) {
    if (!isfinite(ui) || ui<=0) return 0;
    if (ui>=1) return 1;
    if (!m->warm) return ui;
    float step=ui*16.0f;
    unsigned i=(unsigned)step;
    if (i>=16) return 1;
    return m->points[i]+(step-i)*(m->points[i+1]-m->points[i]);
}

// Local 48 kHz stereo graphic EQ. Targets are the optional warm preset dB
// at its ten centers; solve cascade overlap before use, never on RT thread.
#define PEQ_N 10
#define PEQ_FS 48000.0
#define PEQ_PI 3.14159265358979323846
#define PEQ_PREAMP_DB (-3.0)
static const double eq_hz[PEQ_N] = {31,62,125,250,500,1000,2000,4000,8000,16000};
static const double eq_db[PEQ_N] = {0.5,2,0,-0.5,1,-3,-5.5,-8.5,-9,-8};
typedef struct { double b0,b1,b2,a1,a2; } EqBiquad;
typedef struct { EqBiquad b[PEQ_N]; double z[2][PEQ_N][2], preamp; } PersonalEq;

static inline EqBiquad peq_biquad(double hz, double db) {
    const double w=2*PEQ_PI*hz/PEQ_FS, a=pow(10,db/40.0);
    const double c=cos(w), alpha=sin(w)/(2*1.4142135623730951), den=1+alpha/a;
    return (EqBiquad){(1+alpha*a)/den,-2*c/den,(1-alpha*a)/den,-2*c/den,(1-alpha/a)/den};
}
static inline double peq_response(const PersonalEq *e, double hz) {
    const double w=2*PEQ_PI*hz/PEQ_FS, c=cos(w), s=sin(w), c2=cos(2*w), s2=sin(2*w);
    double db=0;
    for(int i=0;i<PEQ_N;i++) {
        const EqBiquad *b=&e->b[i];
        double nr=b->b0+b->b1*c+b->b2*c2, ni=-b->b1*s-b->b2*s2;
        double dr=1+b->a1*c+b->a2*c2, di=-b->a1*s-b->a2*s2;
        db+=10*log10((nr*nr+ni*ni)/(dr*dr+di*di));
    }
    return db;
}
static inline void peq_reset(PersonalEq *e) { memset(e->z,0,sizeof(e->z)); }
static inline int peq_init(PersonalEq *e) {
    memset(e,0,sizeof(*e));
    double gains[PEQ_N];
    memcpy(gains,eq_db,sizeof(gains));
    for(int n=0;n<100;n++){
        for(int i=0;i<PEQ_N;i++)e->b[i]=peq_biquad(eq_hz[i],gains[i]);
        double err[PEQ_N], worst=0;
        for(int i=0;i<PEQ_N;i++){err[i]=eq_db[i]-peq_response(e,eq_hz[i]);worst=fmax(worst,fabs(err[i]));}
        if(worst<0.015){e->preamp=pow(10,PEQ_PREAMP_DB/20);return 0;}
        for(int i=0;i<PEQ_N;i++){gains[i]+=0.65*err[i];if(!isfinite(gains[i])||fabs(gains[i])>24)return -1;}
    }
    return -1;
}
static inline double peq_sample(PersonalEq *e, unsigned ch, double x){
    x=isfinite(x)?x*e->preamp:0;
    for(int i=0;i<PEQ_N;i++){
        const EqBiquad *b=&e->b[i]; double *z=e->z[ch][i];
        const double y=b->b0*x+z[0];
        z[0]=b->b1*x-b->a1*y+z[1];z[1]=b->b2*x-b->a2*y;
        x=y;
    }
    // Safety clamp for unusually hot streams/transient overshoot.
    return isfinite(x)?fmax(-1,fmin(1,x)):0;
}
static inline void peq_block(PersonalEq *e, const float *in, float *out, size_t frames){
    for(size_t i=0;i<frames;i++)
        for(unsigned ch=0;ch<2;ch++)out[2*i+ch]=(float)peq_sample(e,ch,in[2*i+ch]);
}

// A new epoch invalidates all data queued for the previous audio stream, and
// the IIR history. Caller owns these fields on the render thread, or only
// while the AudioUnit is stopped successfully.
static inline void audiox_reset_warm_stream(PersonalEq *eq, uint64_t *rd_pos,
        uint32_t *in_frames, uint32_t *out_rd, uint32_t *out_wr, uint64_t write_pos) {
    *rd_pos=write_pos;
    *in_frames=*out_rd=*out_wr=0;
    peq_reset(eq);
}

// Initialize the stopped AudioUnit's stream cursor and discard stale FIFO
// data. Both profiles start with the same target prefill; only warm clears EQ.
static inline void audiox_prepare_stream_start(AudioxTuning profile, PersonalEq *eq,
        uint64_t *rd_pos, uint32_t *in_frames, uint32_t *out_rd, uint32_t *out_wr,
        uint64_t write_pos, uint32_t prefill_frames) {
    *rd_pos = write_pos > prefill_frames ? write_pos - prefill_frames : 0;
    *in_frames = *out_rd = *out_wr = 0;
    if (profile == AUDIOX_TUNING_WARM)
        audiox_reset_warm_stream(eq, rd_pos, in_frames, out_rd, out_wr, *rd_pos);
}

// Return 1 when the selected route processed the block. The stock path is
// handled by the original DSP engine; bypass must be an exact copy.
static inline int audiox_process_tuning(PersonalEq *eq, AudioxRenderMode mode,
                                         const float *in,float *out,size_t frames) {
    if (mode==AUDIOX_RENDER_WARM) peq_block(eq,in,out,frames);
    else if (mode==AUDIOX_RENDER_BYPASS) memcpy(out,in,frames*2*sizeof(float));
    else return 0;
    return 1;
}

#endif
