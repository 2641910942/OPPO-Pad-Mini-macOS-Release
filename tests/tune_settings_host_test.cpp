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
    const char *const kBad[] = { "cpu.temp 102\n", "cpu.temp -1\n", "cpu.temp 90x\n", "cpu.temp\n", "cpu.temperature 90\n", " cpu.temp 90\n", "xcpu.temp 90\n" };
    for (const char *text : kBad) {
        OpdKept k = {};
        assert(opdLook(&kTemp, &k, text, 0, setDriver) == 0);
    }
    OpdKept k = {};
    assert(opdLook(&kTemp, &k, "gpu.max 900\ncpu.temp 90", 0, setDriver) == 1 && driver.v == 90);
}

} // namespace

int main() {
    testRestart();
    testBoot();
    testRefused();
    testFile();
    printf("tune_settings_host_test: ALL PASSED\n");
    return 0;
}
