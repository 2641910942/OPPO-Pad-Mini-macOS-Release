// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): a kernel that stands still restarts by itself. Only with opd-dog=1 in the boot arguments, as board.toml has it.
//
// XNU patch 0048 arms the hypervisor's watchdog with the kernel's first instructions, the thread in here feeds it from then on.
// Without the argument no call is made here, but for the state that `dog` asks for.
// A sleep (Opd2515Sleep.cpp) needs the same timer for its own guard: they take turns, and the first round after a sleep starts this one again.
// It only notices a kernel that runs no threads any more: a hung user space, storage, GPU or display does not stop the feeding.
//   - `dog`:       state and time since the last ping, nothing is changed.
//   - `dog 0|1`:   off | on again.
//   - `dog 2`:     on, but no longer fed (a test: the tablet restarts within 30 s).
#include "Opd2515DogProto.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
void sm8845_usbcon_register_cmd(int (*fn)(const char *line));
void opd2515_dog_init(void);
int opd2515_sleep_has_watchdog(void);
}

using namespace opd2515_dog;

namespace {

Dog gDog;                    // under gLock
IOLock *gLock;               // the sequence "off, time, on"

Answer smc(uint32_t fn, uint64_t a1, uint64_t a2) {
    register uint64_t x0 __asm__("x0") = fn;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x3 __asm__("x3") = 0;
    __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) :
                     : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "cc", "memory");
    return { static_cast<int32_t>(x0), x1, x2 };
}

void feeder(void *, wait_result_t) {
    for (;;) {
        IOLockLock(gLock);
        const bool fed = gDog.round(smc, opd2515_sleep_has_watchdog() != 0);
        const uint32_t mode = gDog.mode;
        IOLockUnlock(gLock);
        if (!fed) IOLog("opd2515 watchdog: cannot be fed, %s\n", mode == 0u ? "switched off" : "and not switched off either");
        IOSleep(kFeedMs);
    }
}

bool startFeeder() {
    thread_t th = nullptr;
    if (!gLock || kernel_thread_start(feeder, nullptr, &th) != KERN_SUCCESS) return false;
    thread_deallocate(th);
    return true;
}

int cmdDog(const char *line) {
    if (strncmp(line, "dog", 3) != 0 || (line[3] != '\0' && line[3] != ' ')) return 0;
    const char *a = line + 3;
    while (*a == ' ') ++a;
    IOLockLock(gLock);
    const bool done = gDog.ask(smc, a);
    const Dog dog = gDog;
    const Answer now = smc(kStatus, 0u, 0u);
    IOLockUnlock(gLock);
    if (!done) sm8845_usbcon_printf("\r\n[dog] needs the boot argument opd-dog=1, written exactly so\r\n");
    sm8845_usbcon_printf("\r\n[dog] mode=%u rc=%d; hypervisor rc=%d ctl=0x%llx, last ping %llu ms ago, bites after %u ms; taken over at %llu ms\r\n",
                         dog.mode, dog.rc, now.rc, now.r1, now.r2, kBiteMs, dog.foundMs);
    return 1;
}

} // namespace

extern "C" void opd2515_dog_init(void) {
    if (gLock) return;
    gLock = IOLockAlloc();
    uint32_t want = 0u;
    const bool wanted = PE_parse_boot_argn("opd-dog", &want, sizeof(want)) && want == 1u;
    if (gLock) IOLockLock(gLock);
    gDog.start(smc, startFeeder, mentioned(PE_boot_args(), BOOT_LINE_LENGTH), wanted);
    const Dog dog = gDog;
    if (gLock) {
        IOLockUnlock(gLock);
        sm8845_usbcon_register_cmd(cmdDog);
    }
    if (dog.allowed) {
        IOLog("opd2515 watchdog: on, rc=%d, %u ms, taken over %llu ms after the kernel's first instructions\n", dog.rc, kBiteMs, dog.foundMs);
    } else if (wanted || dog.mode != 0u) {
        IOLog("opd2515 watchdog: %s\n", dog.mode != 0u ? "cannot be switched off" : "OFF, not armed at the start or no thread");
    }
}
