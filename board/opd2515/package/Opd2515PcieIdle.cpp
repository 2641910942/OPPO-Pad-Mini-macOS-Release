// SPDX-License-Identifier: BSD-2-Clause-Patent
// The PCIe power state manager (0x1d07000). This tablet has nothing on PCIe, but until the manager's power control override is set, the PCIe
// voter never tells the always-on processor that it needs nothing, and the SoC's main supply (CX) never goes off in a sleep. Qualcomm's driver
// writes these two words when it loads, with or without a PCIe device: pci-msm.c, "If the override is not done then CX Power Collapse won't
// happen", module parameter pcie_sm_regs=0x1D07000,0x1040,0x1048,0x3000,0x1.
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>

extern "C" int opd2515_pcie_idle(void);   // 0 = both words are set, negative = not

namespace {
constexpr uint64_t kPcieSm = 0x01d08000ULL;
constexpr uint32_t kPowerControl = 0x40u, kPowerMask = 0x48u;

uint32_t rd(volatile uint8_t *base, uint32_t off) {
    uint32_t v = 0;
    __asm__ volatile("ldr %w0, [%1]\n\tdsb ld" : "=r"(v) : "r"(base + off) : "memory");
    return v;
}
void wr(volatile uint8_t *base, uint32_t off, uint32_t v) {
    __asm__ volatile("dsb st\n\tstr %w0, [%1]\n\tdsb sy" : : "r"(v), "r"(base + off) : "memory");
}
}  // namespace

extern "C" int opd2515_pcie_idle(void) {
    IODeviceMemory *mem = IODeviceMemory::withRange(kPcieSm, 0x1000u);
    IOMemoryMap *map = mem ? mem->map(static_cast<IOOptionBits>(kIOMapAnywhere) | kIOMapInhibitCache) : nullptr;
    if (mem) mem->release();
    if (!map) return -1;
    volatile uint8_t *va = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
    wr(va, kPowerControl, 1u);
    wr(va, kPowerMask, 1u);
    const bool set = (rd(va, kPowerControl) & 1u) != 0u && (rd(va, kPowerMask) & 1u) != 0u;
    map->release();
    return set ? 0 : -2;
}
