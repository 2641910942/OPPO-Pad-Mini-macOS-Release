// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C: a jump after a drain gets a new decoder session, a player that waits for every picture keeps its own, and one that is let go answers every frame and goes on (qcom_iris/kernel/VtHost.cpp, the driver's own source, over tests/host_shims/vt_host).
#include <chrono>
#include "VtModel.h"

extern volatile uint32_t vt_host_anew;

namespace {
// A film that stands still for a moment is drained. Played on from there it stays in its device session; after a jump (the tablet, 2026-12-26:
// no more pictures) it gets a new one.
void jumpsAfterAPause() {
    gDisplayOrder = gKeepsBack = true;
    Guest g;
    gOpenings = 0;
    assert(!g.start(1, 1920, 1080));
    int64_t n = 0;
    for (const unsigned openings : {1u, 2u, 2u, 3u, 4u}) {
        const int64_t from = n;
        const bool jump = !n || gOpenings != openings;
        for (int64_t k = 0; k < 16; ++k, ++n) g.give(1, n, n, !k && jump);
        assert(g.handed(from, n - 2, 0));
        ahead(250);
        assert(g.handed(from, n, 0) && gOpenings == openings);
    }
    gDisplayOrder = gKeepsBack = false;
}

// A jump while the drain is under way waits for its end: nothing is cut short.
void jumpsBeforeTheDrainIsOver() {
    gDisplayOrder = gKeepsBack = gStopWaits = true;
    Guest g;
    gOpenings = gStops = gCutShort = 0;
    assert(!g.start(1, 1920, 1080));
    int64_t n = 0;
    for (; n < 16; ++n) g.give(1, n, n, !n);
    assert(g.handed(0, 14, 0));
    ahead(250);
    for (unsigned ms = 0; ms < 2000 && !stops(); ++ms) usleep(1000);
    std::thread end([] { usleep(30000); endStops(); });
    for (; n < 32; ++n) g.give(1, n, n, n == 16);
    end.join();
    assert(g.handed(0, 30, 0) && gOpenings == 2 && !gCutShort);
    gDisplayOrder = gKeepsBack = gStopWaits = false;
}

// The same in decode order, where the drain is a dfin's, and the jump is quicker than its answer: it is answered all the same.
void jumpsBeforeTheFinishIsAnswered() {
    gKeepsBack = gStopWaits = true;
    gBackTakes = 5000;
    Guest g;
    gOpenings = gStops = gCutShort = 0;
    assert(!g.start(1, 1920, 1080));
    int64_t n = 0;
    for (; n < 16; ++n) g.give(1, n, n, !n);
    const uint64_t r = g.send(1, cc("dfin"), {});
    for (unsigned ms = 0; ms < 600 && !stops(); ++ms) usleep(1000);
    assert(stops() == 1);   // nothing came by itself: drained soon, not at the next second
    std::thread end([] { usleep(30000); endStops(); });
    g.give(1, n, n, true);
    end.join();
    assert(g.soon(r, 0) && g.handed(0, 16, 0) && gOpenings == 2 && !gCutShort);
    gKeepsBack = gStopWaits = false;
    gBackTakes = 0;
}

// A jump while the worker waits for the guest to answer for a picture of the drain (here a synchronous frame's Demt; a Dbuf is the same). The
// answer comes on the thread that brings the jump, so waiting for the drain there would only stop every session of the program for half a second.
void jumpsWhileTheWorkerWaitsForTheGuest() {
    gKeepsBack = true;
    Guest g;
    gOpenings = 0;
    assert(!g.start(1, 1920, 1080));
    int64_t n = 0;
    for (; n < 14; ++n) g.give(1, n, n, !n);
    assert(g.handed(0, 12, 0));   // it registers only so many frames whose dfrm is not answered yet
    for (; n < 16; ++n) g.give(1, n, n, false, false);
    assert(g.handed(0, 14, 0));
    g.busy = true;
    const uint64_t r = g.send(1, cc("dfin"), {});
    assert(g.waiting(1));
    const auto from = std::chrono::steady_clock::now();
    g.give(1, n, n, true);
    assert(std::chrono::steady_clock::now() - from < std::chrono::milliseconds(400) && gOpenings == 2);
    g.work();
    assert(g.soon(r, 0) && g.handed(0, 16, 0));
    gKeepsBack = false;
}

// The drain never ends: the jump gets a new device session after half a second, with what the old one kept handed over as dropped.
void jumpsWhenTheDrainHangs() {
    gDisplayOrder = gKeepsBack = gStopHangs = true;
    Guest g;
    gOpenings = gStops = gCutShort = 0;
    assert(!g.start(1, 1920, 1080));
    int64_t n = 0;
    for (; n < 16; ++n) g.give(1, n, n, !n);
    assert(g.handed(0, 14, 0));
    ahead(250);
    for (unsigned ms = 0; ms < 2000 && !stops(); ++ms) usleep(1000);
    assert(stops() == 1);
    for (; n < 32; ++n) g.give(1, n, n, n == 16);
    assert(g.handed(0, 30, 0) && gOpenings == 2 && gCutShort == 1 && lastFed() == 31);
    gDisplayOrder = gKeepsBack = gStopHangs = false;
}

// A jump in a session whose start message could not be kept, for want of memory: it cannot begin anew, and goes on in the old one.
void jumpsWithoutAStartMessage() {
    gDisplayOrder = gKeepsBack = true;
    Guest g;
    assert(!g.start(1, 1920, 1080));
    g.end(1);
    gOpenings = gStops = 0;
    opdHostShortTimes = 1;
    opdHostShortOf = g.startBytes;
    assert(!g.start(1, 1920, 1080) && !opdHostShortTimes);
    int64_t n = 0;
    for (; n < 16; ++n) g.give(1, n, n, !n);
    assert(g.handed(0, 14, 0));
    ahead(250);
    assert(g.handed(0, 16, 0) && stops() == 1);
    g.give(1, n, n, true);
    for (unsigned ms = 0; ms < 2000 && lastFed() != n; ++ms) usleep(1000);
    assert(lastFed() == n && gOpenings == 1);
    opdHostShortOf = 0;
    gDisplayOrder = gKeepsBack = false;
}

// A player that gives a picture, waits for it, and gives the next (ffmpeg's VTDecompressionSessionWaitForAsynchronousFrames after each):
// every picture goes to the one device session, once, over a sync sample in the stream and over a pause.
void waitsForEveryPicture(bool times) {
    Guest g;
    g.saysTimes = times;
    size_t at = fed();
    gOpenings = 0;
    assert(!g.start(1, 1920, 1080));
    const auto one = [&](int64_t n, bool sync) {
        const uint64_t given = g.give(1, n, n, sync, false);
        assert(g.soon(given, 0) && g.soon(g.send(1, cc("dfin"), {}), 0));
    };
    int64_t n = 0;
    for (; n < 100; ++n) {
        if (n == 60) { ahead(5000); usleep(50000); }
        one(n, n == 0 || n == 48);
        assert(gOpenings == 1);
    }
    assert(g.handed(0, n, 0) && fedOnce(at, 0, n) && openSessions() == 1);
    at = fed();
    // A jump far away begins anew. Without times nobody sees it is one.
    const int64_t far = 5000;
    for (int64_t k = far; k < far + 40; ++k) one(k, k == far);
    assert(g.handed(far, far + 40, 0) && fedOnce(at, far, far + 40) && gOpenings == (times ? 2u : 1u));
    g.end(1);
    assert(closed(0));
}

// A clip read in at once, to its end: its device session goes a second after the finish, and comes back with a sync sample.
void readsToTheEnd() {
    Guest g;
    const size_t at = fed();
    gOpenings = 0;
    assert(!g.start(1, 1920, 1080));
    int64_t n = 0;
    for (; n < 40; ++n) g.give(1, n, n, !n);
    assert(g.soon(g.send(1, cc("dfin"), {}), 0) && g.handed(0, n, 0));
    usleep(50000);
    assert(openSessions() == 1);
    ahead(1100);
    assert(closed(0));
    for (; n < 80; ++n) g.give(1, n, n, n == 40);
    assert(g.handed(40, n, 0) && gOpenings == 2);
    // Finished again and played from its start at once (a loop): anew, as after a pause.
    assert(g.soon(g.send(1, cc("dfin"), {}), 0));
    for (; n < 120; ++n) g.give(1, n, n, n == 80, true, 16, n - 80);
    assert(g.handed(80, n, 0) && gOpenings == 3 && fedOnce(at, 0, n));
}

// Pictures 1/30 s apart. `frame` and time go up on their own, so that a jump back does not use a frame twice.
struct Film {
    Guest &g;
    int64_t frame = 0, time = 0;
    void give(bool sync, int64_t step = 8, bool asynchronous = true) { time += step; g.give(1, frame, frame * 8, sync, asynchronous, 16, time); ++frame; }
    bool finish() { return g.soon(g.send(1, cc("dfin"), {}), 0); }
};

// Given without waiting, and waited for after every few: the pictures come late, but by themselves, and the device is not stopped for them.
void waitsForPicturesThatComeLate() {
    gSlow = 3;
    Guest g;
    const size_t at = fed();
    gOpenings = gStops = 0;
    assert(!g.start(1, 1920, 1080));
    Film f{g};
    for (unsigned k = 0; k < 40; ++k) {
        for (unsigned i = 0; i < 3; ++i) f.give(!(f.frame % 30));
        assert(f.finish());
    }
    // Ten at once: the last comes long after it was given, but one comes all the time
    gSlow = 40;
    for (unsigned i = 0; i < 10; ++i) f.give(false);
    assert(f.finish() && g.handed(0, f.frame, 0) && gOpenings == 1 && !stops() && fedOnce(at, 0, f.frame));
    gSlow = 0;
}

// Every picture a sync sample, every one waited for.
void waitsForSyncSamples(bool times) {
    Guest g;
    g.saysTimes = times;
    const size_t at = fed();
    gOpenings = 0;
    assert(!g.start(1, 1920, 1080));
    Film f{g};
    for (unsigned k = 0; k < 40; ++k) { f.give(true); assert(f.finish()); }
    ahead(5000);
    usleep(50000);
    assert(g.handed(0, f.frame, 0) && gOpenings == 1 && openSessions() == 1 && fedOnce(at, 0, f.frame));
}

// Without times a sync sample after a finish is the next clip, or a jump, when so much was given before it that this was no waiting.
void beginsAnewWithoutTimes() {
    Guest g;
    g.saysTimes = false;
    gOpenings = 0;
    assert(!g.start(1, 1920, 1080));
    Film f{g};
    for (unsigned k = 0; k < 40; ++k) f.give(!k);
    assert(f.finish());
    f.give(true);
    assert(f.finish() && g.handed(0, f.frame, 0) && gOpenings == 2);
}

// Which sync sample after a dfin is a jump: any that is not later, and one far away; not one at an odd step.
void tellsAJump() {
    Guest g;
    gOpenings = 0;
    assert(!g.start(1, 1920, 1080));
    Film f{g};
    const auto some = [&](int64_t step, unsigned openings) {
        f.give(true, step);
        for (unsigned i = 0; i < 11; ++i) f.give(false);
        assert(f.finish() && gOpenings == openings);
    };
    some(0, 1);
    some(8, 1);
    f.give(false, 1);                       // once a step of 1/240 s
    assert(f.finish());
    some(8, 1);
    some(200, 1);                           // less than a second
    some(-80, 2);                           // ten pictures back
    some(8, 2);
    some(0, 3);
    some(2400, 4);                          // ten seconds on
    vt_host_anew = 0;                       // the switch is for jumps after a drain
    some(-80, 5);
    vt_host_anew = 1;
    assert(g.handed(0, f.frame, 0));
    ahead(1100);                            // what came after a jump was no waiting: at its end the device session goes
    assert(closed(0));
    f.give(true, 8);
    assert(g.handed(0, f.frame, 0) && gOpenings == 6);
    f.give(true, -80);                      // no finish before it: as ever
    assert(g.handed(0, f.frame, 0) && gOpenings == 6);
    // One picture every two seconds: a step of that length goes on
    Guest slow;
    gOpenings = 0;
    assert(!slow.start(1, 1920, 1080));
    Film s{slow};
    for (unsigned k = 0; k < 20; ++k) s.give(!k, 200);
    assert(s.finish());
    s.give(true, 480);
    assert(s.finish() && slow.handed(0, s.frame, 0) && gOpenings == 1);
}

// It waited once near the start, then the clip was read to its end: that is the end all the same.
void waitsOnceAndReadsToTheEnd() {
    Guest g;
    gOpenings = 0;
    assert(!g.start(1, 1920, 1080));
    Film f{g};
    f.give(true);
    assert(f.finish());
    for (unsigned k = 0; k < 17; ++k) f.give(false);
    assert(f.finish() && g.handed(0, f.frame, 0));
    ahead(700);
    usleep(50000);
    assert(openSessions() == 1);
    ahead(400);
    assert(closed(0) && gOpenings == 1);
}

// A player that waited, then the session started again for a short clip: that begins from nothing.
void startsAgain() {
    Guest g;
    assert(!g.start(1, 1920, 1080));
    Film f{g};
    for (unsigned k = 0; k < 5; ++k) { f.give(!k); assert(f.finish()); }
    assert(!g.start(1, 1920, 1080));
    for (unsigned k = 0; k < 5; ++k) f.give(!k);
    assert(f.finish() && g.handed(0, f.frame, 0) && openSessions() == 1);
    ahead(1100);
    assert(closed(0));
}

// Room for a sixth session comes from the one that was given nothing for longest, not from a player that paused after its last picture.
void keepsAWaitingPlayer() {
    Guest g;
    gOpenings = 0;
    for (uint8_t id = 2; id < 6; ++id) {
        assert(!g.start(id, 1920, 1080));
        g.give(id, 1000 * id, 0, true);
        assert(g.handed(1000 * id, 1000 * id + 1, 0));
    }
    ahead(3000);
    assert(!g.start(1, 1920, 1080));
    Film f{g};
    for (unsigned k = 0; k < 40; ++k) { f.give(!k); assert(f.finish()); }
    ahead(600);
    assert(!g.start(6, 1920, 1080) && gOpenings == 6 && closed(5));
    const size_t at = fed();
    f.give(false);
    assert(f.finish() && g.handed(0, f.frame, 0) && gOpenings == 6 && fed() == at + 1);
    // Another sync sample, a few pictures, and now it is the one that has to go. It comes back from those, and still is a player that waits.
    for (unsigned k = 0; k < 3; ++k) { f.give(!k); assert(f.finish()); }
    ahead(600);
    for (uint8_t id = 3; id < 7; ++id) {
        g.give(id, 1000 * id + 1, 0, true);
        assert(g.handed(1000 * id + 1, 1000 * id + 2, 0));
    }
    assert(!g.start(7, 1920, 1080) && gOpenings == 7 && closed(5));
    g.end(7);
    g.end(6);
    f.give(false);
    assert(f.finish() && g.handed(0, f.frame, 0) && gOpenings == 8);
    const size_t open = openSessions();
    ahead(5000);
    usleep(50000);
    assert(openSessions() == open);
}

// In display order a finish is the end, as before.
void finishesInDisplayOrder() {
    gDisplayOrder = true;
    Guest g;
    assert(!g.start(1, 1920, 1080));
    Film f{g};
    for (unsigned k = 0; k < 20; ++k) f.give(!k);
    assert(f.finish() && g.handed(0, f.frame, 0));
    usleep(300000);
    assert(!openSessions());
    gDisplayOrder = false;
}

// --- A device session let go while the film goes on: the firmware failed it, or another player's film needs its place -------------------------
// The errors go to every session, `times` each: IrisMedia.cpp passes two on for a stream that turns into one the decoder does not take.
void deviceFails(unsigned times = 1) {
    std::lock_guard<std::recursive_mutex> l(gDevice);
    for (auto &open : gOpen) {
        open.second.failed = true;
        for (unsigned i = 0; i < times; ++i) tell(0, open.first, nullptr, 0);
    }
}
// A film whose first picture is inside the device.
void begins(Guest &g, uint32_t width = 1920, uint32_t height = 1080) {
    const size_t at = fed();
    assert(!g.start(1, width, height));
    g.give(1, 0, 0, true);
    for (unsigned ms = 0; ms < 2000 && fed() == at; ++ms) usleep(1000);
    assert(fed() == at + 1);
}

// What the device was given since `at` (fed's then): exactly `frames`, soon.
bool given(size_t at, const std::vector<int64_t> &frames) {
    for (unsigned ms = 0; ms < 2000; ++ms, usleep(1000)) {
        std::lock_guard<std::recursive_mutex> l(gDevice);
        std::vector<int64_t> have;
        for (size_t i = at; i < gFed.size(); ++i) have.push_back(gFed[i].first);
        if (have == frames) return true;
    }
    return false;
}

// It goes while the player's thread gives a frame: after the look whether there is one, before the frame is there for the worker, which is gone
// then. The frame comes back all the same, and is answered; the next one starts a device session, from the frames before it.
Guest *gPlayer;
void givesAFrameAsItGoes(bool asynchronous) {
    gHolds = true;
    Guest g;
    gOpenings = 0;
    begins(g);
    const size_t at = fed();
    gPlayer = &g;
    opdHostAtMalloc = [] { deviceFails(); assert(closed(0)); gPlayer->busy = true; };   // the guest's own thread, the one that gives, takes what comes later
    const auto from = std::chrono::steady_clock::now();
    const uint64_t request = g.give(1, 8, 8, false, asynchronous);
    assert(!opdHostAtMalloc && std::chrono::steady_clock::now() - from < std::chrono::milliseconds(1500));   // a wait for it would be two seconds
    g.work();
    gHolds = false;
    assert(g.handed(0, 1, 0) && g.handed(8, 9, 0) && g.soon(request, 0));
    g.give(1, 12, 12, false);
    assert(g.handed(12, 13, 0) && gOpenings == 2 && given(at, {0, 8, 12}));
}
// And is closed then: nothing is handed over a second time.
void givesAFrameAsItGoesAndEnds() {
    gHolds = true;
    Guest g;
    begins(g);
    opdHostAtMalloc = [] { deviceFails(); assert(closed(0)); };
    g.give(1, 8, 8, false);
    gHolds = false;
    g.end(1);
    assert(!opdHostAtMalloc && g.handed(0, 1, 0) && g.handed(8, 9, 0));
}

// The same with a sound device: four films of 4K are one too many, and the fourth takes the place of the one fed longest ago.
Guest *gOthers[3];
void givesAFrameAsItsPlaceIsTaken() {
    Guest g, second(2), third(3), fourth(4);
    begins(g, 3840, 2160);
    begins(second, 3840, 2160);
    begins(third, 3840, 2160);
    gOthers[0] = &second; gOthers[1] = &third; gOthers[2] = &fourth;
    opdHostAtMalloc = [] {
        for (Guest *other : {gOthers[0], gOthers[1]}) other->give(1, 1, 1, false);
        assert(!gOthers[2]->start(1, 3840, 2160) && closed(3));
    };
    g.give(1, 8, 8, false);
    assert(!opdHostAtMalloc && g.handed(0, 1, 0) && g.handed(8, 9, 0) && second.handed(0, 2, 0) && third.handed(0, 2, 0));
}

// A frame given at each place where the worker lets go of a lock, from the error to its end: one place a round.
std::atomic<int> gPlaces;             // till the one where it is given
thread_local bool tPlayersThread;     // not the worker
std::atomic<bool> gGiven;
void givesThere() {
    if (tPlayersThread || gPlaces.fetch_sub(1) != 1) return;
    std::thread([] { tPlayersThread = true; gPlayer->give(1, 8, 8, false); gGiven = true; }).detach();
    for (unsigned ms = 0; ms < 20 && !gGiven; ++ms) usleep(1000);   // no longer: it may wait for the worker
}
void givesAFrameWhereverTheWorkerIs() {
    tPlayersThread = true;
    int places = 0;
    for (bool reached = true; reached; ++places) {
        gHolds = true;
        Guest g;
        begins(g);
        usleep(5000);   // the worker rests: the places are the same ones each round
        gHolds = gGiven = false;
        gPlayer = &g;
        gPlaces = places + 1;
        opdHostAtUnlock = givesThere;
        deviceFails();
        assert(g.handed(0, 1, 0));
        for (unsigned ms = 0; ms < 100 && gPlaces > 0; ++ms) usleep(1000);
        reached = gPlaces.exchange(0) <= 0;   // none any more
        opdHostAtUnlock = nullptr;
        if (!reached) continue;
        for (unsigned ms = 0; ms < 2000 && !gGiven; ++ms) usleep(1000);
        assert(gGiven && g.handed(8, 9, 0));
    }
    assert(places > 10);
}

// The next device session is let go as well, at once, while the player's thread is still busy with its start: the frame comes back, and the
// film goes on with the next one. `sync`: started with a sync sample, or from the frames kept.
void failsAsItStarts() {
    if (!openSessions()) { opdHostAtMalloc = failsAsItStarts; return; }
    deviceFails();
    usleep(5000);   // the worker lets it go; the close takes 20 ms
}
void goesAgainAsItStarts(bool sync) {
    gHolds = true;
    Guest g;
    gOpenings = 0;
    begins(g);
    gHolds = false;
    deviceFails();
    assert(closed(0));
    opdHostAtMalloc = failsAsItStarts;
    g.give(1, 8, 8, sync);
    assert(!opdHostAtMalloc && g.handed(0, 1, 0) && g.handed(8, 9, 0));
    for (int64_t n = 9; n < 40; ++n) g.give(1, n, n, n == 32);
    assert(g.handed(9, 40, 0) && gOpenings == 3 && openSessions() == 1);
}

// It is gone altogether when the player's thread goes on, at each place where that one lets go of a lock while it gives such a frame.
void goesThere() {
    if (!tPlayersThread || gPlaces.fetch_sub(1) != 1) return;
    deviceFails();
    for (unsigned ms = 0; ms < 100 && openSessions(); ++ms) usleep(1000);
}
void goesAgainWhereverThePlayerIs() {
    tPlayersThread = true;
    int places = 0;
    for (bool reached = true; reached; ++places) {
        gHolds = true;
        Guest g;
        begins(g);
        gHolds = false;
        deviceFails();
        assert(closed(0));
        gPlaces = places + 1;
        opdHostAtUnlock = goesThere;
        g.give(1, 8, 8, false);
        opdHostAtUnlock = nullptr;
        reached = gPlaces <= 0;
        for (int64_t n = 9; n < 24; ++n) g.give(1, n, n, false);
        assert(g.handed(0, 1, 0) && g.handed(8, 24, 0) && openSessions() == 1);
    }
    assert(places > 5);
}

// The second of two errors is the old device session's too, not the next one's.
void outlivesTwoErrors() {
    gHolds = true;
    Guest g;
    gOpenings = 0;
    begins(g);
    gHolds = false;
    deviceFails(2);
    assert(closed(0));
    for (int64_t n = 1; n < 16; ++n) g.give(1, n, n, false);
    assert(g.handed(0, 16, 0) && gOpenings == 2 && openSessions() == 1);
}

// Nor is one that comes later, at each place where the thread that closes the old session lets go of a lock: the worker after an error, or the
// player's at a jump after a pause.
uint32_t gOld;
bool gAtAJump;
void failsLate() {
    if (tPlayersThread != gAtAJump || gPlaces.fetch_sub(1) != 1) return;
    std::lock_guard<std::recursive_mutex> l(gDevice);
    if (gOpen.count(gOld)) tell(0, gOld, nullptr, 0);
}
void outlivesALateError(bool atAJump) {
    tPlayersThread = true;
    gAtAJump = atAJump;
    int places = 0;
    for (bool reached = true; reached; ++places) {
        gHolds = !atAJump;
        gDisplayOrder = gKeepsBack = atAJump;
        Guest g;
        gOpenings = 0;
        begins(g);
        int64_t n = 1;
        if (atAJump) {
            for (; n < 16; ++n) g.give(1, n, n, false);
            ahead(250);
            assert(g.handed(0, n, 0));
        }
        usleep(5000);   // the worker rests: the places are the same ones each round
        gHolds = false;
        gOld = gOpen.begin()->first;
        gPlaces = places + 1;
        opdHostAtUnlock = failsLate;
        if (!atAJump) { deviceFails(); assert(closed(0)); usleep(5000); }
        g.give(1, n, n, atAJump);
        opdHostAtUnlock = nullptr;
        reached = gPlaces.exchange(0) <= 0;
        const int64_t last = n + 8;
        for (++n; n < last; ++n) g.give(1, n, n, false);
        usleep(5000);
        assert(g.handed(0, last - 2, 0) && gOpenings == 2 && openSessions() == 1);
    }
    gDisplayOrder = gKeepsBack = false;
    assert(places > 5);
}

// Picture `n` of a film in one temporal layer: HEVC, or AV1, where a key frame has the sequence header in front.
void giveOf(Guest &g, bool av1, int64_t n, bool key) {
    if (!av1) { g.give(1, n, 0, key, true, 16, n * 8); return; }
    std::vector<uint8_t> number(8), flags(4, 0), data;
    put64(number.data(), uint64_t(n));
    put32(flags.data(), 1);
    if (key) data = {0x0a, 4, 0, 0, 0, 0};
    data.insert(data.end(), {0x32, 6, 0x10, 0, 0, 0, 0, 0});
    std::vector<uint8_t> body = atom(cc("stia"), std::vector<uint8_t>(72)), sample = atom(cc("sdat"), data);
    body.insert(body.end(), sample.begin(), sample.end());
    g.send(1, cc("dfrm"), {{cc(",frm"), number}, {cc(",dfl"), flags}, {cc(",sbf"), atom(cc("sbuf"), body)}});
}

// Whatever becomes of the next device session as it starts, the one after it begins with the film's sync sample and leaves no frame out.
enum class Start { Fails, IsGone, IsRefused };
void isGoneAsItStarts() {
    if (!openSessions()) { opdHostAtMalloc = isGoneAsItStarts; return; }
    deviceFails();
    assert(closed(0));
}
void beginsWithTheSyncSample(bool av1, Start how) {
    gHolds = true;
    Guest g;
    size_t at = fed();
    assert(!g.start(1, 1920, 1080, av1 ? cc("av01") : cc("hvc1")));
    giveOf(g, av1, 0, true);
    giveOf(g, av1, 1, false);
    assert(given(at, {0, 1}));
    gHolds = false;
    deviceFails();
    assert(closed(0));
    at = fed();
    gOpenings = 0;
    gRefuses = how == Start::IsRefused;
    if (!gRefuses) opdHostAtMalloc = how == Start::Fails ? failsAsItStarts : isGoneAsItStarts;
    giveOf(g, av1, 2, false);
    assert(!opdHostAtMalloc && g.handed(0, 3, 0));
    if (gRefuses) {   // not tried again for a second; what comes in it is missing then
        gRefuses = false;
        giveOf(g, av1, 3, false);
        assert(g.handed(3, 4, 0) && !gOpenings);
        ahead(1100);
        giveOf(g, av1, 4, false);
        assert(g.handed(4, 5, 0) && gOpenings == 1 && given(at, {0, 1, 4}));
        return;
    }
    assert(closed(0));
    at = fed();
    giveOf(g, av1, 3, false);
    assert(g.handed(3, 4, 0) && gOpenings == 2 && given(at, {0, 1, 2, 3}));
}

// The same when it goes as the film's first frame is given.
void goesAtTheFirstFrame(bool av1) {
    Guest g;
    assert(!g.start(1, 1920, 1080, av1 ? cc("av01") : cc("hvc1")));
    const size_t at = fed();
    opdHostAtMalloc = [] { deviceFails(); assert(closed(0)); };
    giveOf(g, av1, 0, true);
    giveOf(g, av1, 1, false);
    assert(!opdHostAtMalloc && g.handed(0, 2, 0) && given(at, {0, 1}));
}

// The first frame of all finds no device session, and the device opens none: what comes next is no sync sample for that, AV1's neither.
void isRefusedAtTheFirstFrame(bool av1) {
    Guest g;
    assert(!g.start(1, 1920, 1080, av1 ? cc("av01") : cc("hvc1")));
    deviceFails();
    assert(closed(0));
    gRefuses = true;
    giveOf(g, av1, 0, true);
    gRefuses = false;
    ahead(1100);
    const size_t at = fed();
    for (int64_t n = 1; n < 6; ++n) giveOf(g, av1, n, n == 4);
    assert(given(at, {4, 5}) && g.handed(0, 6, 0));
}

// Frames of a film with one sync sample, each to a device session of its own that fails before it gives one back: three failures.
void fails() { deviceFails(); assert(closed(0)); }
void failsThreeTimes(Guest &g) {
    gHolds = true;
    gOpenings = 0;
    begins(g);
    fails();
    for (int64_t n = 1; n < 3; ++n) {
        const size_t at = fed();
        g.give(1, n, 0, false);
        assert(given(at, n == 1 ? std::vector<int64_t>{0, 1} : std::vector<int64_t>{0, 1, 2}));
        fails();
    }
}

// It goes on with what the device does not take: from the third failure on a device session is tried only when the frames kept have doubled, and
// with a sync sample. Once a picture came back, decoded or not, each frame gets one again.
void triesLessOften(bool decodes) {
    gDecodes = decodes;
    Guest g;
    failsThreeTimes(g);
    std::vector<int64_t> all = {0, 1, 2};
    int64_t n = 3;
    for (; n < 24; ++n) {
        const size_t at = fed();
        all.push_back(n);
        g.give(1, n, 0, false);
        if (n != 4 && n != 8 && n != 16) { assert(!openSessions()); continue; }
        assert(given(at, all));
        fails();
    }
    assert(g.handed(0, 24, 0) && gOpenings == 6);
    size_t at = fed();
    g.give(1, n++, 0, true);
    assert(given(at, {24}));
    fails();
    gHolds = false;
    at = fed();
    g.give(1, n++, 0, false);
    assert(given(at, {24, 25}) && g.handed(24, 26, 0));
    for (; n < 27; ++n) g.give(1, n, 0, false);
    assert(g.handed(26, 27, 0));
    fails();
    at = fed();
    g.give(1, n++, 0, false);   // three are kept
    assert(given(at, {24, 25, 26, 27}) && g.handed(27, 28, 0) && gOpenings == 9);
    gDecodes = false;
}

// The failures were another film's: a firmware that crashes takes every session with it. This one goes on, without a sync sample.
void goesOnAfterAnothersFailures() {
    Guest g;
    failsThreeTimes(g);
    gHolds = false;
    for (int64_t n = 3; n < 40; ++n) g.give(1, n, 0, false);
    assert(g.handed(0, 40, 0) && gOpenings == 4 && openSessions() == 1 && lastFed() == 39);
}

// VideoToolbox starts the session anew: what failed before does not count.
void countsFromTheStart() {
    Guest g;
    failsThreeTimes(g);
    assert(!g.start(1, 1920, 1080));
    size_t at = fed();
    for (int64_t n = 3; n < 6; ++n) g.give(1, n, 0, n == 3);
    assert(given(at, {3, 4, 5}));
    fails();
    gHolds = false;
    at = fed();
    g.give(1, 6, 0, false);
    assert(given(at, {3, 4, 5, 6}) && g.handed(0, 7, 0));
}

// The same for AV1, whose first frame is a sync sample whatever it looks like: this one has no sequence header, the first start's had.
void beginsAnewWithoutAHeader() {
    Guest g;
    assert(!g.start(1, 1920, 1080, cc("av01")));
    giveOf(g, true, 0, true);
    assert(g.handed(0, 1, 0));
    gHolds = true;
    assert(!g.start(1, 1920, 1080, cc("av01")));
    size_t at = fed();
    giveOf(g, true, 1, false);
    giveOf(g, true, 2, false);
    assert(given(at, {1, 2}));
    fails();
    gHolds = false;
    at = fed();
    giveOf(g, true, 3, false);
    assert(given(at, {1, 2, 3}) && g.handed(0, 4, 0));
}

// In display order it is asked to drain first, which a failed one refuses: gone at once. Failing while it drains for a pause it has half a second
// for it. Either way that is one failure, however many errors came. The time the first takes, in ms.
int64_t countsOnceInDisplayOrder(bool drains) {
    gDisplayOrder = gHolds = true;
    gStopHangs = drains;
    gStops = 0;
    Guest g;
    gOpenings = 0;
    size_t at = fed();
    begins(g);
    for (int64_t n = 1; n < 3; ++n) g.give(1, n, 0, false);
    assert(given(at, {0, 1, 2}));
    usleep(5000);
    if (drains) {
        ahead(250);
        for (unsigned ms = 0; ms < 2000 && !stops(); ++ms) usleep(1000);
        assert(stops() == 1);
    }
    const auto from = std::chrono::steady_clock::now();
    deviceFails(drains ? 3 : 1);
    assert(closed(0));
    const int64_t took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - from).count();
    gStopHangs = gHolds = false;
    at = fed();
    g.give(1, 3, 0, false);
    assert(given(at, {0, 1, 2, 3}) && g.handed(0, 4, 0) && gOpenings == 2);
    gDisplayOrder = false;
    return took;
}
// At once: not after the half second. In one of five, for a busy computer's sake.
bool goesAtOnce() {
    for (unsigned tries = 0; tries < 5; ++tries) if (countsOnceInDisplayOrder(false) < 300) return true;
    return false;
}
}

int main() {
    jumpsAfterAPause();
    jumpsBeforeTheDrainIsOver();
    jumpsBeforeTheFinishIsAnswered();
    jumpsWhileTheWorkerWaitsForTheGuest();
    jumpsWhenTheDrainHangs();
    jumpsWithoutAStartMessage();
    waitsForEveryPicture(true);
    waitsForEveryPicture(false);
    readsToTheEnd();
    waitsForPicturesThatComeLate();
    waitsForSyncSamples(true);
    waitsForSyncSamples(false);
    beginsAnewWithoutTimes();
    tellsAJump();
    waitsOnceAndReadsToTheEnd();
    startsAgain();
    keepsAWaitingPlayer();
    finishesInDisplayOrder();
    givesAFrameAsItGoes(true);
    givesAFrameAsItGoes(false);
    givesAFrameAsItGoesAndEnds();
    givesAFrameAsItsPlaceIsTaken();
    givesAFrameWhereverTheWorkerIs();
    goesAgainAsItStarts(true);
    goesAgainAsItStarts(false);
    goesAgainWhereverThePlayerIs();
    outlivesTwoErrors();
    outlivesALateError(false);
    outlivesALateError(true);
    for (const bool av1 : {false, true}) for (const Start how : {Start::Fails, Start::IsGone, Start::IsRefused}) beginsWithTheSyncSample(av1, how);
    goesAtTheFirstFrame(false);
    goesAtTheFirstFrame(true);
    isRefusedAtTheFirstFrame(false);
    isRefusedAtTheFirstFrame(true);
    triesLessOften(false);
    triesLessOften(true);
    goesOnAfterAnothersFailures();
    countsFromTheStart();
    beginsAnewWithoutAHeader();
    assert(goesAtOnce());
    countsOnceInDisplayOrder(true);
    printf("PASS: vt_host_jump_host_test (a jump after a drain, during one that ends, one with a finish, one that waits for the guest and one that never ends, and without a start message; every picture waited for, also late ones and sync samples alone; a clip read to its end; what counts as a jump; who makes room; a frame given while the device session is let go, at every place, and one let go again as it starts; with what the next one begins, and when)\n");
}
