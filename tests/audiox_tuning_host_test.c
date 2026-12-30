// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "audiox_tuning.h"
#include <assert.h>
#include <stdio.h>

typedef struct { int policy; unsigned calls; } MockConversion;
static int mock_db(void *opaque,float db,float *scalar) {
    MockConversion *m=opaque;
    m->calls++;
    if(m->policy==1 && db< -30) return -1; // device accepts only a subrange
    if(m->policy==2 && db> -20) { *scalar=0.01f; return 0; } // nonmonotonic
    if(m->policy==3 && m->calls==8) return -1; // intermittent failure
    *scalar=(db+40)/40;
    return 0;
}
static void test_map(void) {
    AudioxVolumeMap map;
    for(int policy=0;policy<=3;policy++) {
        MockConversion mock={policy,0};
        audiox_volume_map_init(&map,AUDIOX_TUNING_WARM,mock_db,&mock);
        assert(map.warm==(policy==0));
        float last=0;
        unsigned calls=mock.calls;
        for(int i=0;i<=1000;i++){
            float ui=i/1000.0f,v=audiox_volume_map_scalar(&map,ui);
            assert(v>=last && v>=0 && v<=1);
            if(policy!=0) assert(v==ui);
            last=v;
        }
        assert(mock.calls==calls && last==1);
    }
    MockConversion m={0,0};
    audiox_volume_map_init(&map,AUDIOX_TUNING_STOCK,mock_db,&m);
    assert(!map.warm && m.calls==0);
    assert(audiox_volume_map_scalar(&map,NAN)==0);
    assert(audiox_volume_map_scalar(&map,-1)==0 && audiox_volume_map_scalar(&map,2)==1);
}
static void test_start_prefill(void) {
    // At 48 kHz, the daemon's 20 ms prefill is 960 frames. These expected
    // cursor values are independent of the implementation under test.
    static const struct { uint64_t write, expected; } cases[] = {
        {0,0}, {479,0}, {959,0}, {960,0}, {961,1}, {1500,540},
        {UINT64_MAX,UINT64_MAX-960}
    };
    for (int profile=AUDIOX_TUNING_STOCK; profile<=AUDIOX_TUNING_WARM; ++profile) {
        for (size_t i=0;i<sizeof(cases)/sizeof(cases[0]);++i) {
            PersonalEq eq;
            assert(peq_init(&eq)==0);
            (void)peq_sample(&eq,0,0.5);
            (void)peq_sample(&eq,1,-0.25);
            PersonalEq before=eq;
            uint64_t rd=123;
            uint32_t acc=60,out_rd=22,out_wr=400;
            audiox_prepare_stream_start((AudioxTuning)profile,&eq,&rd,&acc,
                &out_rd,&out_wr,cases[i].write,960);
            assert(rd==cases[i].expected);
            assert(acc==0 && out_rd==0 && out_wr==0);
            if (profile==AUDIOX_TUNING_WARM) peq_reset(&before);
            assert(memcmp(&eq,&before,sizeof(eq))==0);
        }
    }
}

int main(void) {
    test_start_prefill();
    test_map();
    // Independent expected values: opt-in profile specification and the
    // measured, rounded dB values of the OPD2515 17-step prototype.
    const double hz[] = {31,62,125,250,500,1000,2000,4000,8000,16000};
    const double expected[] = {0.5,2,0,-0.5,1,-3,-5.5,-8.5,-9,-8};
    assert(audiox_render_mode(AUDIOX_TUNING_STOCK,0)==AUDIOX_RENDER_STOCK);
    assert(audiox_render_mode(AUDIOX_TUNING_STOCK,1)==AUDIOX_RENDER_BYPASS);
    assert(audiox_render_mode(AUDIOX_TUNING_WARM,0)==AUDIOX_RENDER_WARM);
    assert(audiox_render_mode(AUDIOX_TUNING_WARM,1)==AUDIOX_RENDER_BYPASS);
    assert(fabs(audiox_warm_target_db(1.0f/16)+37.5)<0.001);
    assert(fabs(audiox_warm_target_db(0.25f)+26.7)<0.2);
    assert(fabs(audiox_warm_target_db(0.50f)+14.9)<0.2);
    assert(fabs(audiox_warm_target_db(0.75f)+6.0)<0.2);
    assert(audiox_warm_target_db(1.0f)==0);
    assert(audiox_warm_target_db(NAN)==-37.5f);
    assert(audiox_warm_target_db(-1)==-37.5f);
    assert(audiox_warm_target_db(2)==0);
    for(int i=2;i<=16;i++)
        assert(audiox_warm_target_db(i/16.0f)>audiox_warm_target_db((i-1)/16.0f));
    assert(audiox_warm_target_db(2/16.0f)-audiox_warm_target_db(1/16.0f)>
           2*(audiox_warm_target_db(1)-audiox_warm_target_db(15/16.0f)));

    PersonalEq eq;
    assert(peq_init(&eq)==0);
    for(int band=0;band<10;band++) {
        peq_reset(&eq);
        double input_energy=0, output_energy=0;
        for(unsigned base=0;base<144000;base+=480) {
            float in[960],out[960];
            for(unsigned j=0;j<480;j++) {
                in[2*j]=(float)(0.1*sin(2*3.14159265358979323846*hz[band]*(base+j)/48000));
                in[2*j+1]=0;
            }
            peq_block(&eq,in,out,480);
            for(unsigned j=0;j<480;j++) {
                assert(isfinite(out[2*j]) && out[2*j+1]==0);
                if(base>=96000) {
                    input_energy+=(double)in[2*j]*in[2*j];
                    output_energy+=(double)out[2*j]*out[2*j];
                }
            }
        }
        // Actual rendered signal RMS gain, accounting for fixed headroom.
        const double measured=10*log10(output_energy/input_energy)+3;
        printf("%5.0f Hz: expected %+5.1f, measured %+6.2f dB\n",hz[band],expected[band],measured);
        assert(fabs(measured-expected[band])<0.1);
    }
    double peak=-100;
    for(int i=0;i<=2400;i++){
        double freq=20*pow(23900.0/20,i/2400.0);
        peak=fmax(peak,peq_response(&eq,freq)-3);
    }
    assert(peak<=0);
    peq_reset(&eq);
    float in[960]={0}, out[960];
    peq_block(&eq,in,out,480);
    for(unsigned i=0;i<960;i++)assert(out[i]==0);
    // Invalid and hot input are finite and bounded, either channel independent.
    in[0]=NAN;in[1]=INFINITY;in[2]=1.0f;in[3]=-1.0f;
    peq_block(&eq,in,out,480);
    for(unsigned i=0;i<960;i++)assert(isfinite(out[i]) && fabsf(out[i])<=1);
    peq_reset(&eq);
    memset(in,0,sizeof(in));peq_block(&eq,in,out,480);
    for(unsigned i=0;i<960;i++)assert(out[i]==0);
    // Exercise the exact route used by the daemon, including bypass and a
    // generation reset with old queued frames and nonzero IIR history.
    in[0]=0.5f;in[1]=-0.5f;
    assert(audiox_process_tuning(&eq,AUDIOX_RENDER_BYPASS,in,out,480)==1);
    assert(memcmp(in,out,sizeof(in))==0);
    assert(audiox_process_tuning(&eq,AUDIOX_RENDER_STOCK,in,out,480)==0);
    assert(audiox_process_tuning(&eq,AUDIOX_RENDER_WARM,in,out,480)==1);
    assert(memcmp(in,out,sizeof(in))!=0);
    uint64_t rd=123;uint32_t acc=60,out_rd=22,out_wr=400;
    audiox_reset_warm_stream(&eq,&rd,&acc,&out_rd,&out_wr,1500);
    assert(rd==1500 && acc==0 && out_rd==0 && out_wr==0);
    memset(in,0,sizeof(in));
    assert(audiox_process_tuning(&eq,AUDIOX_RENDER_WARM,in,out,480)==1);
    for(unsigned i=0;i<960;i++)assert(out[i]==0);
    puts("PASS: optional profile routing, volume anchors/monotonicity, measured ten-band gain, stereo isolation, reset and bounds");
    return 0;
}
