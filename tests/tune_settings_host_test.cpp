// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C host test (ASan+UBSan) of tools/tablet/opd-tuned/opd-settings.h: which values the settings daemon sends, against a driver that keeps
// what it was told when the daemon starts again. opdLook() is the step that opd-tuned.c runs for each value.
#undef NDEBUG
#include <cassert>
#include <cstdio>

#include "../tools/tablet/opd-tuned/opd-settings.h"

namespace {

// The driver: one value, whatever run of the daemon sends it.
struct Driver { long v; bool refuses; unsigned writes; } driver;
int setDriver(const char *how, long value) {
    assert(strcmp(how, "s6 tune cpu.temp %ld") == 0);
    driver.writes++;
    if (driver.refuses) return -1;
    driver.v = value;
    return 0;
}

const OpdKnob kTemp = { "cpu.temp", 0, 101, 0, "s6 tune cpu.temp %ld" };

void testRestart() {
    driver = {};
    OpdKept first = {};
    assert(opdLook(&kTemp, &first, "cpu.temp 100\n", 0, setDriver) == 1 && driver.v == 100);
    // It ends; the settings go back to stock meanwhile. The next run used to believe that the driver had the stock value.
    OpdKept second = {};
    assert(opdLook(&kTemp, &second, "", 1, setDriver) == 1 && driver.v == 0);
    const unsigned n = driver.writes;
    assert(opdLook(&kTemp, &second, "", 1, setDriver) == 0 && driver.writes == n);   // once
}

void testBoot() {
    // While the system starts the driver has the stock value for sure and its parts are not all there: only what differs is sent.
    driver = {};
    OpdKept a = {};
    assert(opdLook(&kTemp, &a, "cpu.wall 100\n", 0, setDriver) == 0 && driver.writes == 0u);
    assert(opdLook(&kTemp, &a, "cpu.wall 100\n", 1, setDriver) == 1 && driver.writes == 1u);
}

void testRefused() {
    driver = { 100, true, 0u };
    OpdKept a = { 100, 1 };
    assert(opdLook(&kTemp, &a, "", 1, setDriver) == -1 && driver.v == 100 && driver.writes == 1u);
    driver.refuses = false;
    assert(opdLook(&kTemp, &a, "", 1, setDriver) == 1 && driver.v == 0);              // at the next change of any setting
}

void testFile() {
    // Only a number in the range, alone on its line, after exactly this key; anything else is the stock value.
    driver = {};
    const char *const kBad[] = {
        "cpu.temp 102\n", "cpu.temp -1\n", "cpu.temp 90x\n", "cpu.temp\n",
        "cpu.temperature 90\n", " cpu.temp 90\n", "xcpu.temp 90\n",
        "cpu.temp \n90\n", "cpu.temp \r\n90\n",
    };
    for (const char *text : kBad) {
        OpdKept k = {};
        assert(opdLook(&kTemp, &k, text, 0, setDriver) == 0);
    }
    OpdKept k = {};
    assert(opdLook(&kTemp, &k, "gpu.max 900\ncpu.temp 90", 0, setDriver) == 1 && driver.v == 90);
}

struct MultiDriver {
    long wall = 0, temp = 0;
    bool refuseTemp = false;
    unsigned wallWrites = 0, tempWrites = 0, deferred = 0;
    long lastRefusedWant = -1, lastRefusedNow = -1;
    char order[8][16] = {};
    unsigned orderLen = 0;
} multi;

int setMulti(const char *how, long value) {
    if (strcmp(how, "s6 tune cpu.wall %ld") == 0) {
        multi.wallWrites++;
        if (multi.orderLen < 8) snprintf(multi.order[multi.orderLen++], 16, "wall=%ld", value);
        multi.wall = value;
        return 0;
    }
    assert(strcmp(how, "s6 tune cpu.temp %ld") == 0);
    multi.tempWrites++;
    if (multi.orderLen < 8) snprintf(multi.order[multi.orderLen++], 16, "temp=%ld", value);
    if (multi.refuseTemp) return -1;
    multi.temp = value;
    return 0;
}

void onResultMulti(const OpdKnob *, long, long want, long now, int r) {
    if (r < 0) {
        multi.lastRefusedWant = want;
        multi.lastRefusedNow = now;
    }
}

void onDefer(long wantWall) {
    assert(wantWall == 105);
    multi.deferred++;
}

void testWallTempOrdering() {
    const OpdKnob knobs[2] = {
        { "cpu.wall", 0, 105, 0, "s6 tune cpu.wall %ld" },
        { "cpu.temp", 0, 101, 0, "s6 tune cpu.temp %ld" },
    };

    // Path A (settled == 0): cpu.temp=0 refusal keeps kept[temp].now=101, logs refused want=0, and defers cpu.wall=105.
    multi = {};
    OpdKept keptA[2] = {};
    opdApplyAll(knobs, keptA, 2, "cpu.wall 105\ncpu.temp 101\n", 0, setMulti, onResultMulti, onDefer);
    assert(multi.orderLen == 2 && strcmp(multi.order[0], "wall=105") == 0 && strcmp(multi.order[1], "temp=101") == 0);
    assert(keptA[0].now == 105 && keptA[1].now == 101);

    multi.orderLen = 0; multi.refuseTemp = true;
    opdApplyAll(knobs, keptA, 2, "", 0, setMulti, onResultMulti, onDefer);
    assert(multi.wall == 0 && multi.temp == 101 && keptA[1].now == 101 && keptA[1].taken == 0);
    assert(multi.lastRefusedWant == 0 && multi.lastRefusedNow == 101);

    multi.orderLen = 0;
    opdApplyAll(knobs, keptA, 2, "cpu.wall 105\n", 0, setMulti, onResultMulti, onDefer);
    assert(multi.orderLen == 1 && strcmp(multi.order[0], "temp=0") == 0);
    assert(multi.wall == 0 && multi.temp == 101 && multi.deferred == 1u);

    multi.orderLen = 0; multi.refuseTemp = false;
    opdApplyAll(knobs, keptA, 2, "cpu.wall 105\n", 0, setMulti, onResultMulti, onDefer);
    assert(multi.orderLen == 2 && strcmp(multi.order[0], "temp=0") == 0 && strcmp(multi.order[1], "wall=105") == 0);
    assert(multi.wall == 105 && multi.temp == 0);

    // Path B (settled == 1 restart with stale driver temp=101 and non-stock wantTemp=90): temp=90 runs before wall=105.
    multi = {};
    multi.temp = 101;
    OpdKept keptB[2] = {};
    opdApplyAll(knobs, keptB, 2, "cpu.wall 105\ncpu.temp 90\n", 1, setMulti, onResultMulti, onDefer);
    assert(multi.orderLen == 2 && strcmp(multi.order[0], "temp=90") == 0 && strcmp(multi.order[1], "wall=105") == 0);
    assert(multi.wall == 105 && multi.temp == 90);
    // Second call is a no-op (no duplicate sends).
    multi.orderLen = 0;
    opdApplyAll(knobs, keptB, 2, "cpu.wall 105\ncpu.temp 90\n", 1, setMulti, onResultMulti, onDefer);
    assert(multi.orderLen == 0);

    // Path B refusal: if temp=90 is refused on restart, wall=105 stays deferred and want=90 is reported.
    multi = {};
    multi.temp = 101; multi.refuseTemp = true;
    OpdKept keptC[2] = {};
    opdApplyAll(knobs, keptC, 2, "cpu.wall 105\ncpu.temp 90\n", 1, setMulti, onResultMulti, onDefer);
    assert(multi.orderLen == 1 && strcmp(multi.order[0], "temp=90") == 0 && multi.wall == 0 && multi.deferred == 1u);
    assert(multi.lastRefusedWant == 90 && multi.lastRefusedNow == 0);

    // Early restart (settled == 0, <120 s uptime) with stale temp=101 and config cpu.wall 105 (wantTemp=0):
    // cpu.temp=0 is still sent before cpu.wall=105.
    multi = {};
    multi.temp = 101;
    OpdKept keptD[2] = {};
    opdApplyAll(knobs, keptD, 2, "cpu.wall 105\n", 0, setMulti, onResultMulti, onDefer);
    assert(multi.orderLen == 2 && strcmp(multi.order[0], "temp=0") == 0 && strcmp(multi.order[1], "wall=105") == 0);
    assert(multi.wall == 105 && multi.temp == 0);

    // Cooler/stock walls (80..97) are NEVER blocked by a refused cpu.temp (e.g. invalid cpu.temp=50).
    multi = {};
    multi.refuseTemp = true;
    OpdKept keptE[2] = {};
    opdApplyAll(knobs, keptE, 2, "cpu.wall 80\ncpu.temp 50\n", 1, setMulti, onResultMulti, onDefer);
    assert(multi.wall == 80 && multi.deferred == 0u && multi.lastRefusedWant == 50 && multi.lastRefusedNow == 0);

    // C opdSetting() same-line whitespace & boundary parity
    assert(opdSetting("cpu.wall \t+105\n", "cpu.wall", 0, 105, 0) == 105);
    assert(opdSetting("cpu.wall \v105\n", "cpu.wall", 0, 105, 0) == 105);
    assert(opdSetting("cpu.wall \f105\n", "cpu.wall", 0, 105, 0) == 105);
    assert(opdSetting("cpu.wall \r105\n", "cpu.wall", 0, 105, 0) == 105);
    assert(opdSetting("cpu.wall 105\r\n", "cpu.wall", 0, 105, 0) == 0);
    assert(opdSetting("cpu.wall 999999999999999999999999\n", "cpu.wall", 0, 105, 0) == 0);
}

} // namespace

int main() {
    testRestart();
    testBoot();
    testRefused();
    testFile();
    testWallTempOrdering();
    printf("tune_settings_host_test: ALL PASSED\n");
    return 0;
}
