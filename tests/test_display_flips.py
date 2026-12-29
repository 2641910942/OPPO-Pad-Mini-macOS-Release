#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The newest picture has to be the one on the screen: the page flips of the panel. The functions are cut out of Opd2515DpuProbe.cpp and compiled for the host.

macOS's flip and the end of a hold (the display is back after a deep sleep, or a sleep gave up switching it off) come from two threads. The test runs one of
them and lets the other one in at every point where it could come: each time a hold or the gate is looked at, each register access, each lock. Whatever the point,
afterwards both pipes must show macOS's newest picture. A thread that takes a lock twice, takes the two locks in the wrong order or never gives one back fails too.
"""

from __future__ import annotations

import pathlib
import shutil
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
PACKAGE = ROOT / "board/opd2515/package"

PANEL = r"""
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>

#define CHECK(x) do { if (!(x)) { std::printf("%s, point %u: line %d: %s\n", gCase, gAt, __LINE__, #x); std::exit(1); } } while (0)
static const char *gCase = "";
static unsigned gAt, gCount;
static std::function<void()> gOther;   // the other thread, all of it at one point
static bool gInside, gDue;

struct IOLock { bool held; };
static IOLock gLockMemory, gDsiMemory, *gDsiLock = &gDsiMemory;
[[maybe_unused]] static IOLock *gCb3Lock = &gLockMemory;
static void comeIn() {
    if (!gOther || gInside || gLockMemory.held) return;   // it waits for the lock: its turn is after the unlock
    gInside = true;
    gOther();
    gOther = nullptr;
    gInside = false;
}
static void point() {
    if (gInside) return;
    if (gCount++ == gAt) gDue = true;
    if (gDue) comeIn();
}
static void IOLockLock(IOLock *l) { point(); CHECK(!l->held && !gLockMemory.held); l->held = true; }   // the pipes' lock is the inner one
static void IOLockUnlock(IOLock *l) { CHECK(l->held); l->held = false; point(); }
static void IOSleep(unsigned) {}
static void IODelay(unsigned) {}
template <class T> static T loaded(const volatile T *p) { const T v = *p; point(); return v; }
template <class T> static T exchanged(volatile T *p, T v) { const T was = *p; *p = v; point(); return was; }
#define __atomic_load_n(p, order) loaded(p)
#define __atomic_exchange_n(p, v, order) exchanged(p, v)
#include "Opd2515DispGate.h"

constexpr uint32_t kFsrFault = 0x1feu, kPanelStride = 6720u, kFlushMask = 3u, kCtl0FlushOff = 0x20018u, kRecAddr = 0x4cu, kRecStride = 0x5cu, kVigRec0[2] = {0x2d000u, 0x36000u};
struct Direct { volatile uint8_t *mdss, *smmu; bool live; uint32_t flipCount, lastIova, lastStride, cbOff, bank, faultCount; };
static Direct gDir;
static volatile uint32_t gFlipHold, gColourKelvin;
static opd2515_dispgate::Gate gMdss;
struct MdssUse : opd2515_dispgate::Use { MdssUse() : Use(gMdss) {} };
static uint32_t gStaged[2], gShown[2], gFault, gWrites;
static uint32_t mmioRd32(volatile uint8_t *, uint32_t) { point(); return gFault; }   // the state of the translation
static void mmioWr32(volatile uint8_t *, uint32_t off, uint32_t v) {
    CHECK(!opd2515_dispgate::isClosed(gMdss));
    ++gWrites;
    for (uint32_t p = 0u; p < 2u; ++p) if (off == kVigRec0[p] + kRecAddr) gStaged[p] = v;
    if (off == kCtl0FlushOff) { gShown[0] = gStaged[0]; gShown[1] = gStaged[1]; }
    point();
}
static void arefSet(bool) { point(); }
[[maybe_unused]] static void noteFlip() {}   // a driver that counts the pictures for the refresh rate calls it here
static int sm8845_usbcon_printf(const char *, ...) { return 0; }
static void opd2515_dpu_direct_undo(void) { CHECK(!gLockMemory.held); gDir.live = false; }
static bool colourWrite(uint32_t) { point(); return true; }
static void panelMaskBack(void) { point(); }
static bool gPanelAsleep = true;
static volatile uint32_t gUlpsActive = 31u;
static volatile uint32_t gAlsRampGen, gAlsRampBusy;   // no brightness ramp here
static int gSaves;                       // what the switching off answers
static bool externalIdle(void) { return true; }
static int opd2515_dispcold_save(void) { point(); return gSaves; }
static uint32_t bankBack(void) { return 0u; }
static int opd2515_dispcold_restore(void) { return 1; }

FLIP
SAVE
POWER_BACK
#undef __atomic_load_n
#undef __atomic_exchange_n

constexpr uint32_t kOld = 0x80000000u, kNew = 0x82000000u, kNewest = 0x84000000u;
static void begin() {
    gDir = {nullptr, nullptr, true, 1u, kOld, kPanelStride, 0u, 0u, 0u};
    gFlipHold = 0u;
    gMdss.closed = 0u;
    for (uint32_t p = 0u; p < 2u; ++p) gStaged[p] = gShown[p] = kOld;
    gOther = nullptr;
    gWrites = 0u;
}
// `first` runs, `second` comes in at each point in turn.
static void race(const char *name, const std::function<void()> &before, const std::function<void()> &first, const std::function<void()> &second) {
    gCase = name;
    for (gAt = 0u;; ++gAt) {
        begin();
        before();
        gOther = second;
        gCount = 0u;
        gDue = false;
        first();
        const bool over = !gDue;
        gDue = true;
        comeIn();       // it came after all of it
        CHECK(gDir.lastIova == kNewest && gShown[0] == kNewest && gShown[1] == kNewest);
        CHECK(!gLockMemory.held && !gDsiMemory.held && opd2515_dispgate::isEmpty(gMdss));
        if (over) break;
    }
    std::printf("%s: %u points\n", name, gAt);
    CHECK(gAt >= 4u);
}

int main() {
    uint32_t words = 0u;
    const auto newest = [] { CHECK(opd2515_dpu_flip(kNewest, kPanelStride)); };
    const auto wake = [&] { IOLockLock(gDsiLock); CHECK(powerBackLocked(&words) >= 0); IOLockUnlock(gDsiLock); };
    const auto off = [] { gFlipHold = 1u; opd2515_dispgate::close(gMdss); CHECK(opd2515_dpu_flip(kNew, kPanelStride)); CHECK(gShown[0] == kOld); };
    race("a wake", off, wake, newest);
    race("a flip during a wake", off, newest, wake);
    for (int answer : {-2, -3}) {            // nothing was switched off, or it was off and on again: nobody calls the wake's part after that
        gSaves = answer;
        const auto refused = [&] {           // -6: the flip is still under way after 100 ms
            const int rc = opd2515_dpu_power_save();
            CHECK((rc == answer || rc == -6) && gFlipHold == 0u && !opd2515_dispgate::isClosed(gMdss));
        };
        race("a sleep that does not switch the display off", [] {}, refused, newest);
        race("a flip during a sleep that does not switch the display off", [] {}, newest, refused);
        gCase = "no new picture during such a sleep";
        begin();
        refused();
        CHECK(gWrites == 0u && gDir.flipCount == 1u && gDir.lastIova == kOld);
    }

    // `dpu direct off`, or a restart: from then on the scan-out addresses are not translated. That end takes no lock, for it has to work at a restart too:
    // it can still come within the lock, which is not tried here.
    gCase = "the end of direct scan-out during a flip";
    for (gAt = 0u;; ++gAt) {
        begin();
        uint32_t written = 0u;
        gOther = [&] { opd2515_dpu_direct_undo(); written = gWrites; };
        gCount = 0u;
        gDue = false;
        (void)opd2515_dpu_flip(kNewest, kPanelStride);
        if (!gDue) break;
        CHECK(!gDir.live && gWrites == written);
    }

    gCase = "a fault of the translation";
    begin();
    gFault = 2u;
    gFlipHold = 1u;                          // nothing goes to the pipes: it is looked at when something does
    CHECK(opd2515_dpu_flip(kNew, kPanelStride) && gShown[0] == kOld && gDir.faultCount == 0u && gDir.lastIova == kNew);
    gFlipHold = 0u;
    CHECK(!opd2515_dpu_flip(kNewest, kPanelStride) && !gDir.live && gDir.faultCount == 1u && gShown[0] == kOld);
    CHECK(!opd2515_dpu_flip(kNewest, kPanelStride) && gShown[0] == kOld && !gLockMemory.held);
    std::puts("panel: ok");
    return 0;
}
"""


def cut(text: str, begin: str, end: str, after: bool = False) -> str:
    if text.count(begin) != 1:
        raise AssertionError(f"{begin!r}: {text.count(begin)} times")
    at = text.index(begin)
    stop = text.index(end, at)
    return text[at + (len(begin) if after else 0):stop]


class DisplayFlipTests(unittest.TestCase):
    def test_panel(self) -> None:
        cxx = shutil.which("clang++") or shutil.which("g++")
        if cxx is None:
            self.skipTest("no C++ compiler")
        driver = (PACKAGE / "Opd2515DpuProbe.cpp").read_text(encoding="utf-8")
        source = PANEL
        for name, text in {
            "FLIP\n": cut(driver, "    return kSlotBase + slot * kSlotBytes;\n}\n", "bool opd2515_dpu_flushed(void)", after=True),
            "SAVE\n": cut(driver, "int opd2515_dpu_power_save(void) {", "// The translation setup of the display's own bank."),
            "POWER_BACK\n": cut(driver, "static int powerBackLocked(uint32_t *bankWords) {", "int opd2515_dpu_power_back(void) {"),
        }.items():
            self.assertEqual(source.count("\n" + name), 1, name)
            source = source.replace("\n" + name, "\n" + text)
        with tempfile.TemporaryDirectory() as folder:
            cpp, exe = pathlib.Path(folder) / "test.cpp", pathlib.Path(folder) / "test"
            cpp.write_text(source, encoding="utf-8")
            build = subprocess.run([cxx, "-std=c++17", "-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined", "-Wall", "-Wextra",
                                    "-Werror", "-I", str(PACKAGE), str(cpp), "-o", str(exe)], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main()
