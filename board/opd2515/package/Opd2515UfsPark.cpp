/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// OPPO Pad Mini (OPD2515): the storage controller during a platform sleep.
//
// In a deep sleep the bus votes go and the main rail (CX) sinks. The UFS clocks kept running at full speed then, and in one of the
// sleeps the controller lost its link: no disk any more, the whole system stood still after the wake. So the link hibernates and the clocks
// stop first (Opd2515UfsParkProto.h). The link, its gear and the registers stay as the boot firmware made them, the power domain is not touched.
//
// park and unpark run on the boot core with interrupts masked and every other core off: polling only, no locks, no prints.
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include "Opd2515UfsPark.h"
#include "Opd2515UfsParkProto.h"

namespace {

constexpr uint64_t kHcPhys = 0x01d84000ULL, kGccPhys = 0x00177000ULL;

volatile uint8_t *gHc, *gGcc;
void (*gBeforeWake)(void);
opd2515_ufs_park_proto::State gState;

uint32_t rd(volatile uint8_t *b, uint32_t off) {
    uint32_t v = 0;
    __asm__ volatile("ldr %w0, [%1]\n\tdsb ld" : "=r"(v) : "r"(b + off) : "memory");
    return v;
}
void wr(volatile uint8_t *b, uint32_t off, uint32_t v) {
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" : : "r"(v), "r"(b + off) : "memory");
}
struct Io {
    uint32_t hc(uint32_t off) { return rd(gHc, off); }
    void hc(uint32_t off, uint32_t v) { wr(gHc, off, v); }
    uint32_t gcc(uint32_t off) { return rd(gGcc, off); }
    void gcc(uint32_t off, uint32_t v) { wr(gGcc, off, v); }
    uint64_t us() {   // the counter runs at 19.2 MHz
        uint64_t t = 0;
        __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(t));
        return t * 5u / 96u;
    }
    void waitUs(uint32_t n) { const uint64_t t0 = us(); while (us() - t0 <= n) {} }
    void beforeWake() { if (gBeforeWake) gBeforeWake(); }
};
volatile uint8_t *mapDevice(uint64_t phys, uint32_t size) {
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, size);
    IOMemoryMap *map = mem ? mem->map(static_cast<IOOptionBits>(kIOMapAnywhere) | kIOMapInhibitCache) : nullptr;
    if (mem) mem->release();
    return map ? reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress()) : nullptr;   // kept for good
}

} // namespace

extern "C" int opd2515_ufs_park_init(void) {
    if (!gHc) gHc = mapDevice(kHcPhys, 0x3000u);
    if (!gGcc) gGcc = mapDevice(kGccPhys, 0x1000u);
    return gHc && gGcc ? 0 : -1;
}

extern "C" void opd2515_ufs_park_before_wake(void (*fn)(void)) { gBeforeWake = fn; }

extern "C" uint32_t opd2515_ufs_link(void) { return !gHc ? ~0u : gState.parked ? 0u : rd(gHc, opd2515_ufs_park_proto::kHcs); }

extern "C" int opd2515_ufs_park(uint32_t groups) {
    Io io;
    return gHc && gGcc ? opd2515_ufs_park_proto::park(io, gState, groups) : -10;
}

extern "C" int opd2515_ufs_unpark(void) {
    Io io;
    return opd2515_ufs_park_proto::unpark(io, gState);
}
