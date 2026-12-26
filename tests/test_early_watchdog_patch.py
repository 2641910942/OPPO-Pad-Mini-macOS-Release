#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Same-source test of XNU patch 0048 (which SMC calls the kernel's first instructions make, and only with opd-dog=1) and of
the driver that takes the watchdog over, Opd2515Dog.cpp.

The C functions are taken out of the patch and compiled for the host; the `smc #0` instruction becomes a call of the
test's own firmware. Expected values: Linux drivers/watchdog/gunyah_wdt.c (watchdog calls 5, 7, 8 of SMCCC owner 6,
enable 3, disable 2), Linux drivers/firmware/qcom/qcom_scm.c (IO read/write = service 5 command 1/2, SDI_CONFIG =
service 1 command 9 with {1, 0}, download mode mask bits 5:4, an interrupted call answers 1 and is resumed with its session in x6). Download mode register: the stock device tree,
qcom,dload-mode = <&tcsr 0x19000> with tcsr at 0x01fc0000. Of several opd-dog arguments the last one counts, as in
XNU's PE_parse_boot_argn_internal() (pexpert/gen/bootargs.c).
"""

import os
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PATCH = ROOT / "board/opd2515/patches/xnu/0048-opd2515-early-watchdog.patch"
SERIES = PATCH.parent / "series"
PROTO = ROOT / "board/opd2515/package/Opd2515DogProto.h"

HARNESS = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define __startup_func
struct call { uint64_t fn, a1, a2, a3, x6; };
static struct call calls[32];
static unsigned n_calls, interruptions;
static bool refuse_time, no_watchdog;
static uint64_t refuse;                 /* this call answers an error */
static void
fake_smc(uint64_t *x0, uint64_t *x1, uint64_t *x2, uint64_t *x3, uint64_t *x6)
{
	if (n_calls == 32) { abort(); }
	calls[n_calls++] = (struct call){ *x0, *x1, *x2, *x3, *x6 };
	const uint64_t fn = *x0;
	*x0 = 0;
	if ((fn == 0x42000501u || fn == 1) && interruptions) { --interruptions; *x0 = 1; *x6 = 0x5e55u + interruptions; return; }
	if (fn == 0x42000501u || fn == 1) { *x1 = 0x8000f0fbu; }
	if (fn == 0x42000109u) { *x1 = refuse == 1 ? 1 : 0; }
	if (fn == refuse && fn != 1) { *x0 = (uint64_t)-22; }
	if (fn == 0x86000008u && refuse_time) { *x0 = 1; }
	if ((fn >> 24) == 0x86 && no_watchdog) { *x0 = 0xffffffffu; }    /* SMCCC: not supported */
}
@FUNCTIONS@
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); exit(1); } } while (0)
static void
run(const char *text)
{
	const unsigned size = 1024;
	char *line = malloc(size);              /* its own block: a read past the end is an ASan error */
	memset(line, 0, size);
	memcpy(line, text, strlen(text) < size ? strlen(text) : size);
	n_calls = 0;
	opd2515_early_watchdog(line, size);
	free(line);
}
static void
is(unsigned i, uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3)
{
	CHECK(i < n_calls && calls[i].fn == fn && calls[i].a1 == a1 && calls[i].a2 == a2 && calls[i].a3 == a3);
}
int
main(void)
{
	static const char *const off[] = { "", "cpus=8 smp=1", "opd-dog=0", "opd-dog", "opd-dog=", "opd-dog=10", "xopd-dog=1", "a=opd-dog=1", "opd-dog=1x",
		"opd-dog=1 opd-dog=0", "opd-dog=1 cpus=8 opd-dog=2", "opd-dog=1 opd-dog", "opd-dog=1 opd-dog=1x", "opd-dog=0x1", "opd-dog=01" };
	static const char *const on[] = { "opd-dog=1", "cpus=8 opd-dog=1", "opd-dog=1 cpus=8", "cpus=8\topd-dog=1\tsmp=1",
		"opd-dog=0 opd-dog=1", "opd-dog=1 opd-dogs=0", "opd-dog=1 opd-dog-x" };
	for (unsigned i = 0; i < sizeof(off) / sizeof(off[0]); ++i) { run(off[i]); CHECK(n_calls == 0); }
	for (unsigned i = 0; i < sizeof(on) / sizeof(on[0]); ++i) {
		run(on[i]);
		CHECK(n_calls == 8);
		is(0, 0x86000006u, 0, 0, 0);                            /* is there one at all? */
		is(1, 0x86000005u, 2, 0, 0);
		is(2, 0x86000008u, 30000, 30000, 0);
		is(3, 0x42000501u, 0x1, 0x01fc0000u + 0x19000u, 0);
		is(4, 0x42000502u, 0x2, 0x01fc0000u + 0x19000u, 0x8000f0cau);   /* 0xfb without 0x30 (Linux) and 0x01 */
		is(5, 0x42000109u, 0x2, 1, 0);
		is(6, 0x86000005u, 3, 0, 0);
		is(7, 0x86000007u, 0, 0, 0);
	}
	char full[1025];                        /* a line that fills the field, no terminating zero */
	memset(full, 'a', 1024); full[1024] = 0;
	run(full); CHECK(n_calls == 0);
	memcpy(full + 1024 - 10, " opd-dog=1", 10);
	run(full); CHECK(n_calls == 8);
	memset(full, 'a', 1024);
	memcpy(full + 1024 - 9, " opd-dog=", 9);
	run(full); CHECK(n_calls == 0);

	memset(full, 'a', 1024);
	memcpy(full, "opd-dog=1", 9); full[9] = ' ';
	memcpy(full + 1024 - 8, " opd-dog", 8);
	run(full); CHECK(n_calls == 0);

	interruptions = 2;                      /* resumed twice, with the session it was given */
	run("opd-dog=1");
	CHECK(n_calls == 10 && calls[4].fn == 1 && calls[4].x6 == 0x5e56u && calls[5].fn == 1 && calls[5].x6 == 0x5e55u);
	is(6, 0x42000502u, 0x2, 0x01fd9000u, 0x8000f0cau);

	/* The memory dump cannot be switched off for certain: then no watchdog, its bite would leave the tablet dark. */
	static const struct { uint64_t refuse; unsigned calls; } dump[] = { { 0x42000501u, 4 }, { 0x42000502u, 5 }, { 0x42000109u, 6 }, { 1, 6 } };
	for (unsigned i = 0; i < 4; ++i) {
		refuse = dump[i].refuse;
		run("opd-dog=1");
		CHECK(n_calls == dump[i].calls);
		for (unsigned k = 0; k < n_calls; ++k) { CHECK(calls[k].fn != 0x86000005u || calls[k].a1 == 2); }
	}
	refuse = 0;
	refuse_time = true;        /* without a time it is not switched on, and the dump mode stays as it was */
	run("opd-dog=1");
	CHECK(n_calls == 3); is(2, 0x86000008u, 30000, 30000, 0);
	refuse_time = false; no_watchdog = true;        /* another hypervisor: one question, nothing changed */
	run("opd-dog=1");
	CHECK(n_calls == 1); is(0, 0x86000006u, 0, 0, 0);
	printf("PASS: early_watchdog\n");
	return 0;
}
"""


DRIVER_MODEL = r"""
#pragma once
#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#undef __printflike
#define __printflike(a, b)                      /* uint64_t is no "unsigned long long" on Linux */
#define BOOT_LINE_LENGTH 1024
#define KERN_SUCCESS 0
typedef void *thread_t; typedef int wait_result_t; typedef int kern_return_t;
struct IOLock { int held; };
inline IOLock theLock; inline bool lockFails, threadFails;
inline IOLock *IOLockAlloc() { return lockFails ? nullptr : &theLock; }
inline void IOLockLock(IOLock *l) { if (!l || l->held++) abort(); }
inline void IOLockUnlock(IOLock *l) { if (!l || --l->held) abort(); }
inline void (*thread)(void *, wait_result_t);
inline kern_return_t kernel_thread_start(void (*fn)(void *, wait_result_t), void *, thread_t *) { if (threadFails) return 5; thread = fn; return 0; }
inline void thread_deallocate(thread_t) {}
inline void IOLog(const char *, ...) {}
extern "C" { inline void sm8845_usbcon_printf(const char *, ...) {} }
inline int taken;                               // a sleep has the timer (Opd2515Sleep.cpp)
extern "C" { inline int opd2515_sleep_has_watchdog() { return taken; } }
inline int (*console)(const char *);
extern "C" { inline void sm8845_usbcon_register_cmd(int (*fn)(const char *)) { console = fn; } }
inline char line[BOOT_LINE_LENGTH]; inline uint32_t parsed; inline bool found;
inline char *PE_boot_args() { return line; }
inline bool PE_parse_boot_argn(const char *name, uint32_t *v, int) {
    if (strcmp(name, "opd-dog") != 0) { const bool there = strstr(line, "platform-sleep=1") != nullptr; if (there) *v = 1u; return there; }
    if (found) *v = parsed;
    return found;
}
// The hypervisor: calls and answers as in dog_host_test.cpp.
inline bool on, bitten, noPing; inline uint64_t biteMs, sinceMs, nowMs, endMs; inline unsigned smcs; inline jmp_buf over;
inline void model_smc(uint64_t *x0, uint64_t *x1, uint64_t *x2, uint64_t *) {
    ++smcs;
    const uint64_t fn = *x0, a = *x1;
    *x0 = 0;
    if (fn == 0x86000005u && a == 3u) { if (biteMs) on = true; else *x0 = 1; }
    else if (fn == 0x86000005u) { *x0 = on ? 0 : 1; on = false; }
    else if (fn == 0x86000006u) { *x1 = on ? 0x80000001u : 0x80000000u; *x2 = sinceMs; }
    else if (fn == 0x86000007u) { *x0 = on && !noPing ? 0 : 1; if (!noPing) sinceMs = 0; }
    else if (fn == 0x86000008u) { if (on || a > 0x8000u) *x0 = 1; else biteMs = *x2; }
    else abort();
}
inline void pass(uint64_t ms) {
    nowMs += ms;
    if (on && (sinceMs += ms) >= biteMs) { bitten = true; longjmp(over, 1); }
    if (nowMs >= endMs) longjmp(over, 2);
}
inline void (*asleep)(void);                    // what else happens while the feeder sleeps
inline void IOSleep(unsigned ms) { if (theLock.held) abort(); if (asleep) asleep(); pass(ms); }
"""

DRIVER_CASES = r"""
static void begin(const char *args, bool early, bool isFound, uint32_t value) {
    memset(line, 0, sizeof(line)); strcpy(line, args);
    found = isFound; parsed = value; on = early; biteMs = early ? 30000u : 0u; sinceMs = early ? 4000u : 0u;
    bitten = false; nowMs = 0; smcs = 0; thread = nullptr; console = nullptr; theLock.held = 0; gLock = nullptr; gDog = {};
    opd2515_dog_init();
}
// One hour with the driver's own thread, or without one if it has none. true = the tablet has not been restarted.
static bool alive() {
    endMs = nowMs + 3600000u;
    if (setjmp(over) == 0) { if (thread) thread(nullptr, 0); for (;;) pass(1000u); }
    return !bitten;
}
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL driver line %d: %s\n", __LINE__, #c); exit(1); } } while (0)
static unsigned sleeps;
static void offAndOn() { if (++sleeps == 3u) console("dog 0"); if (sleeps == 6u) console("dog 1"); }
// A sleep: it starts the timer for itself and switches it off when the system is up again. Every fifth one hangs in between if told to.
static bool hangs;
static void fallAsleep() {
    ++sleeps;
    if (sleeps % 10u == 3u) { taken = 1; on = true; sinceMs = 0; }
    if (sleeps % 10u == 4u && !(hangs && sleeps > 50u)) { taken = 0; on = false; }
    if (sleeps % 10u == 6u && taken == 0 && !on) { fprintf(stderr, "FAIL not on again after a sleep\n"); exit(1); }
}
static void oneBadMeal() { ++sleeps; noPing = sleeps == 3u; if (sleeps == 6u) console("dog 1"); }
int main() {
    begin("cpus=8", false, false, 0u);          CHECK(smcs == 0u && !on && alive() && smcs == 0u);
    begin("opd-dog=1", true, true, 1u);         CHECK(on && alive() && on);
    CHECK(console("dog") == 1 && on && console("dogs") == 0 && console("do") == 0);
    CHECK(console("dog 0") == 1 && !on && alive());
    CHECK(console("dog 1") == 1 && on && alive() && on);
    CHECK(console("dog 2") == 1 && on && !alive());
    begin("opd-dog=1 opd-dog=0", true, true, 0u); CHECK(!on && alive());        // the two readings disagree
    begin("opd-dog=0x1", false, true, 1u);      CHECK(!on && console("dog 1") == 1 && !on && alive());
    begin("opd-dog=1 platform-sleep=1", true, true, 1u); sleeps = 0u; asleep = fallAsleep; CHECK(on && alive() && sleeps > 300u);   // they take turns
    begin("opd-dog=1 platform-sleep=1", true, true, 1u); sleeps = 0u; hangs = true; CHECK(on && !alive() && taken == 1);   // a hang on the way up
    asleep = nullptr; taken = 0; hangs = false;
    // The same thread goes on for ever, also after the watchdog was off: by the console, or because it could not be fed.
    begin("opd-dog=1", true, true, 1u);         sleeps = 0u; asleep = offAndOn; CHECK(alive() && on && sleeps > 300u);
    begin("opd-dog=1", true, true, 1u);         sleeps = 0u; asleep = oneBadMeal; CHECK(alive() && on && sleeps > 300u);
    asleep = nullptr;
    threadFails = true;
    begin("opd-dog=1", true, true, 1u);         CHECK(!on && console("dog 1") == 1 && !on && alive());
    threadFails = false; lockFails = true;
    begin("opd-dog=1", true, true, 1u);         CHECK(!on && !console && alive());
    puts("PASS: driver");
    return 0;
}
"""


def _added(patch: str) -> str:
    return "\n".join(ln[1:] for ln in patch.splitlines() if ln.startswith("+") and not ln.startswith("+++ "))


class EarlyWatchdogPatchTests(unittest.TestCase):
    def test_calls_of_the_first_instructions(self) -> None:
        added = _added(PATCH.read_text(encoding="utf-8"))
        code = added[added.index("__startup_func\n"): added.index("\topd2515_early_watchdog(args->CommandLine, sizeof(args->CommandLine));")]
        code = code[: code.rindex("}") + 1]      # diff cuts the comment block of arm_init() in two
        code, regs = re.subn(r'register uint64_t (x\d) __asm__\("x\d"\)', r"uint64_t \1", code)
        code, smcs = re.subn(r'__asm__ volatile \("smc #0".*?;', "(void)x4; (void)x5; (void)x7; fake_smc(&x0, &x1, &x2, &x3, &x6);", code, flags=re.S)
        self.assertEqual((regs, smcs), (8, 1))
        with tempfile.TemporaryDirectory(prefix="opd-dog-") as td:
            src, exe = Path(td) / "t.c", Path(td) / "t"
            src.write_text(HARNESS.replace("@FUNCTIONS@", code), encoding="utf-8")
            built = subprocess.run(
                [os.environ.get("CC", "clang"), "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", "-fno-sanitize-recover=all", str(src), "-o", str(exe)],
                capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stderr)
            ran = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
            self.assertIn("PASS: early_watchdog", ran.stdout)

    def test_armed_before_the_image_is_relocated(self) -> None:
        body = [ln[1:].strip() for ln in PATCH.read_text(encoding="utf-8").splitlines() if ln[:1] in ("+", " ")]
        call = body.index("opd2515_early_watchdog(args->CommandLine, sizeof(args->CommandLine));")
        self.assertLess(call, body.index("arm_slide_rebase_and_sign_image();"))
        self.assertIn(PATCH.name, SERIES.read_text(encoding="utf-8").split())

    def test_kernel_and_driver_use_the_same_time(self) -> None:
        self.assertIn("0x86000008u, 30000, 30000,", PATCH.read_text(encoding="utf-8"))
        self.assertIn("kBiteMs = 30000u;", PROTO.read_text(encoding="utf-8"))

    def test_driver_with_a_model_of_the_hypervisor(self) -> None:
        """Opd2515Dog.cpp itself, compiled for the host. Its thread runs on made-up time, one hour or until the tablet restarts."""
        driver = PROTO.with_name("Opd2515Dog.cpp").read_text(encoding="utf-8")
        driver, regs = re.subn(r'register uint64_t (x\d) __asm__\("x\d"\)', r"uint64_t \1", driver)
        driver, smcs = re.subn(r'__asm__ volatile\("smc #0".*?;', "model_smc(&x0, &x1, &x2, &x3);", driver, flags=re.S)
        self.assertEqual((regs, smcs), (4, 1))
        with tempfile.TemporaryDirectory(prefix="opd-dog-") as td:
            for header in ("IOKit/IOLib.h", "IOKit/IOLocks.h", "pexpert/pexpert.h"):
                (Path(td) / header).parent.mkdir(exist_ok=True)
                (Path(td) / header).write_text('#include "model.h"\n', encoding="utf-8")
            (Path(td) / "model.h").write_text(DRIVER_MODEL, encoding="utf-8")
            src, exe = Path(td) / "t.cpp", Path(td) / "t"
            src.write_text('#include "model.h"\n' + driver + DRIVER_CASES, encoding="utf-8")
            built = subprocess.run(
                [os.environ.get("CXX", "clang++"), "-std=c++17", "-g", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                 "-fno-sanitize-recover=all", f"-I{td}", f"-I{PROTO.parent}", str(src), "-o", str(exe)], capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stderr)
            ran = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
            self.assertEqual((ran.returncode, ran.stderr), (0, ""), ran.stdout)
            self.assertIn("PASS: driver", ran.stdout)

    def test_driver_is_started_before_anything_else(self) -> None:
        """Whatever returns early or waits in the other drivers must not keep the watchdog from its feeder."""
        probe = PROTO.with_name("LegacyDisplayProbe.cpp").read_text(encoding="utf-8")
        self.assertRegex(probe, r"void native_legacy_display_late_probe\(void\) \{\n\s+opd2515_dog_init\(\);")


if __name__ == "__main__":
    unittest.main()
