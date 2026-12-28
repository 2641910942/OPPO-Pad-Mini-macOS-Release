// SPDX-License-Identifier: BSD-2-Clause-Patent
// The two bit-banged I2C drivers that share GPIO 52 and 53. tests/test_i2c20_bus.py cuts BbI2cBus and the lock out of Opd2515FastChg.cpp and BbI2c out
// of Opd2515Rproc.cpp and builds this file with them, so the drivers' own code runs here on a model of the two pins.
//
// The model: each pin has a configuration word (bit 9 = drives) and a level: low while it drives, otherwise pulled up. Nobody answers on the bus, so
// each transfer goes through its retries. The pins remember who has them mapped; a write by another thread meanwhile is an overlap.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>
#include "Opd2515FastChgProto.h"

#define CHECK(x) do { if (!(x)) { std::printf("i2c20_bus_host_test: line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

namespace {

constexpr uint32_t kFound[2] = {0x00000283u & ~0x200u, 0x00000087u};   // what the pins are set to before anybody touches them
struct Pin {
    std::atomic<uint32_t> cfg{0};
    std::atomic<int> user{0};
};
Pin gPins[2];
std::atomic<uint32_t> gOverlaps{0}, gWrites{0}, gDelayUs{0};
std::atomic<uint64_t> gClock{0};
thread_local int tMe = 0;

Pin &pinAt(volatile uint8_t *va) { return *reinterpret_cast<Pin *>(const_cast<uint8_t *>(va)); }

} // namespace

// ---- What the kernel gives the drivers ----
using IOLock = std::timed_mutex;
static std::atomic<int> gLocks{0};
static IOLock *IOLockAlloc() { gLocks++; return new IOLock; }
static void IOLockFree(IOLock *l) { gLocks--; delete l; }
static void IOLockLock(IOLock *l) { l->lock(); }
static void IOLockUnlock(IOLock *l) { l->unlock(); }
static bool IOLockTryLock(IOLock *l) { return l->try_lock(); }
static void IODelay(uint32_t us) { gDelayUs += us; }
static uint64_t mach_absolute_time() { return ++gClock; }
static void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *out) { *out = ns / 1000u; }

extern "C" bool opd2515_i2c20_take(bool urgent);
extern "C" void opd2515_i2c20_give(void);

namespace {

constexpr uint64_t kTlmmPhys = 0xf100000ull;
uint32_t mmioRd32(volatile uint8_t *base, uint64_t off) {
    const uint32_t v = pinAt(base).cfg.load();
    return off == 0u ? v : (v & 0x200u) != 0u ? 0u : 1u;
}
void mmioWr32(volatile uint8_t *base, uint64_t off, uint32_t v) {
    if (pinAt(base).user.load() != tMe) gOverlaps++;
    if (off == 0u) pinAt(base).cfg = v;
    if ((++gWrites & 63u) == 0u) std::this_thread::yield();
}
struct Window {
    volatile uint8_t *va = nullptr;
    bool open(uint64_t phys, uint64_t) {
        const uint64_t pin = (phys - kTlmmPhys) / 0x1000u;
        CHECK(pin == 52u || pin == 53u);
        va = reinterpret_cast<volatile uint8_t *>(&gPins[pin - 52u]);
        if (pinAt(va).user.exchange(tMe) != 0) gOverlaps++;
        return true;
    }
    void close() {
        if (va) pinAt(va).user = 0;
        va = nullptr;
    }
};

using namespace opd2515_fastchg;
#include "i2c20_charge.inc"
#include "i2c20_speaker.inc"

void asFound() {
    for (unsigned i = 0; i < 2; ++i) { gPins[i].cfg = kFound[i]; gPins[i].user = 0; }
    gOverlaps = 0;
}

void charge(unsigned times) {
    tMe = 1;
    for (unsigned i = 0; i < times; ++i) {
        BbI2cBus bus;
        uint8_t v = 0u;
        if (bus.begin(kGpioSwSda, kGpioSwScl, 2500u)) (void)bus.readReg8(kI2cAddrWas4783, kWasRegSwStatus0, &v);
        bus.end();
        std::this_thread::yield();
    }
}
void speakers(unsigned times) {
    tMe = 2;
    for (unsigned i = 0; i < times; ++i) {
        BbI2c bus;
        if (bus.begin()) (void)bus.update16(0x34u, 0x00u, 1u, 1u);
        bus.end();
        std::this_thread::yield();
    }
}

} // namespace

int main() {
    // Each alone: the pins are as they were afterwards.
    asFound();
    charge(3u);
    speakers(3u);
    CHECK(gOverlaps == 0u && gWrites > 1000u);
    CHECK(gPins[0].cfg == kFound[0] && gPins[1].cfg == kFound[1]);

    // Both at once: no session meets another one, and the pins are as they were.
    asFound();
    std::vector<std::thread> all;
    all.emplace_back([] { charge(400u); });
    all.emplace_back([] { speakers(400u); });
    all.emplace_back([] { tMe = 3; for (unsigned i = 0; i < 400u; ++i) { BbI2cBus bus; if (bus.begin(kGpioSwSda, kGpioSwScl)) (void)bus.writeReg8(kI2cAddrWas4783, kWasRegSwEnable, 0u); bus.end(); } });
    for (std::thread &t : all) t.join();
    CHECK(gOverlaps == 0u);
    CHECK(gPins[0].cfg == kFound[0] && gPins[1].cfg == kFound[1]);
    CHECK(gLocks == 1);

    // Before a restart, with a session that never ends: it waits for a while and goes on, and does not give back what it has not got.
    asFound();
    CHECK(opd2515_i2c20_take(false));
    std::thread([] {
        tMe = 1;
        gDelayUs = 0;
        BbI2cBus bus;
        (void)bus.begin(kGpioSwSda, kGpioSwScl, 2500u, true);
        CHECK(!bus.shared && bus.active && gDelayUs >= 200000u && gDelayUs <= 400000u);
        bus.end();
        CHECK(!opd2515_i2c20_take(true));
    }).join();
    opd2515_i2c20_give();

    // The same with a free bus: at once, and it gives it back.
    std::thread([] {
        tMe = 1;
        gDelayUs = 0;
        BbI2cBus bus;
        (void)bus.begin(kGpioSwSda, kGpioSwScl, 2500u, true);
        CHECK(bus.shared && gDelayUs == 0u);
        bus.end();
        bus.end();
        CHECK(!bus.shared);
    }).join();
    CHECK(opd2515_i2c20_take(false));
    opd2515_i2c20_give();

    // A session that forgets its end gives the wires back all the same.
    std::thread([] {
        tMe = 1;
        { BbI2cBus bus; (void)bus.begin(kGpioSwSda, kGpioSwScl); }
        { BbI2c bus; (void)bus.begin(); }
    }).join();
    CHECK(gPins[0].cfg == kFound[0] && gPins[1].cfg == kFound[1]);
    CHECK(opd2515_i2c20_take(true));
    opd2515_i2c20_give();
    std::printf("i2c20_bus_host_test: all passed\n");
    return 0;
}
