// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of SoundRest (Opd2515RprocProto.h) with a model of the two graphs. The model knows the one hard rule of the hardware: the microphone
// graph records into the buffer and with the bit clock of the playback chain, so it must never run without it.
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include "../board/opd2515/package/Opd2515RprocProto.h"

using opd2515_rproc::SoundRest;
using opd2515_rproc::SoundStep;

struct Dsp {
    bool play = false, micGraph = false;
    int micMoves = 0;       // calls until the microphone thread is done
    bool micWants = false;
    int failStarts = 0, failMics = 0, steps = 0;
    uint32_t micState() const { return micMoves > 0 ? 1u : (micGraph ? 2u : 0u); }
    void run(SoundRest &r, bool sleeping) {
        const SoundStep s = r.step(sleeping, micState(), play);
        if (s != SoundStep::None) ++steps;
        if (s == SoundStep::StopMic) { assert(micGraph); micWants = false; micMoves = 3; }
        if (s == SoundStep::StartMic) { assert(!micGraph && play); micWants = true; micMoves = 3; }
        if (s == SoundStep::StopPlay) { assert(play && !micGraph && micMoves == 0); play = false; }
        if (s == SoundStep::StartPlay) { assert(!play && !sleeping); if (failStarts > 0) --failStarts; else play = true; }
        if (micMoves > 0 && --micMoves == 0) micGraph = micWants && (failMics == 0 || failMics-- == 0);
        assert(!micGraph || play);
    }
    bool quiet() const { return SoundRest::quiet(micState(), play); }
};

int main() {
    for (int mic = 0; mic < 2; ++mic) {
        for (int play = mic; play < 2; ++play) {   // what ran before runs again, nothing else
            Dsp d;
            SoundRest r = {};
            d.play = play != 0;
            d.micGraph = mic != 0;
            for (int i = 0; i < 20; ++i) d.run(r, true);
            assert(d.quiet() && !d.play && !d.micGraph);
            const int after = d.steps;
            for (int i = 0; i < 20; ++i) d.run(r, true);
            assert(d.steps == after);   // asleep nothing more happens
            for (int i = 0; i < 20; ++i) d.run(r, false);
            assert(d.play == (play != 0) && d.micGraph == (mic != 0));
            const int back = d.steps;
            for (int i = 0; i < 20; ++i) d.run(r, false);
            assert(d.steps == back);
        }
    }
    for (int cut = 0; cut < 12; ++cut) {   // the sleep is called off at any moment
        Dsp d;
        SoundRest r = {};
        d.play = d.micGraph = true;
        for (int i = 0; i < cut; ++i) d.run(r, true);
        for (int i = 0; i < 20; ++i) d.run(r, false);
        assert(d.play && d.micGraph);
        for (int i = 0; i < 20; ++i) d.run(r, true);
        assert(d.quiet());
    }
    {   // the DSP refuses twice: tried again, and the microphone waits for it
        Dsp d;
        SoundRest r = {};
        d.play = d.micGraph = true;
        for (int i = 0; i < 20; ++i) d.run(r, true);
        d.failStarts = 2;
        d.run(r, false);
        assert(!d.play && !d.micGraph);
        for (int i = 0; i < 20; ++i) d.run(r, false);
        assert(d.play && d.micGraph);
    }
    {   // the microphone does not start the first two times: tried again until it records, and then left alone
        Dsp d;
        SoundRest r = {};
        d.play = d.micGraph = true;
        for (int i = 0; i < 20; ++i) d.run(r, true);
        d.failMics = 2;
        for (int i = 0; i < 30; ++i) d.run(r, false);
        assert(d.play && d.micGraph && !r.mic);
        d.micGraph = false;   // stopped by hand later: stays off
        const int steps = d.steps;
        for (int i = 0; i < 20; ++i) d.run(r, false);
        assert(!d.micGraph && d.steps == steps);
    }
    printf("sound_rest_host_test: ALL PASS\n");
    return 0;
}
