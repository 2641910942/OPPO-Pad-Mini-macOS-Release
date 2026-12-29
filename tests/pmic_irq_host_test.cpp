// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of Opd2515PmicIrqProto.h. The expected words are written down from the Linux drivers of the same hardware, not computed with the
// code under test: drivers/spmi/spmi-pmic-arb.c (pmic_arb_fmt_cmd_v2, pmic_arb_read_apid_map_v5), drivers/irqchip/qcom-pdc.c (enum pdc_irq_config_bits,
// IRQ_i_CFG_IRQ_ENABLE), drivers/rtc/rtc-pm8xxx.c (pmk8350 registers).
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include "../board/opd2515/package/Opd2515PmicIrqProto.h"

using namespace opd2515_pmic_irq;

int main() {
    // PMIC_ARB_OP_EXT_READL = 1, _EXT_WRITEL = 0: (opc << 27) | (addr & 0xff) << 4 | (bytes - 1)
    assert(cmdRead(0x10u, 1u) == 0x08000100u);
    assert(cmdRead(0xc0u, 6u) == 0x08000c05u);
    assert(cmdRead(0x00u, 8u) == 0x08000007u);
    assert(cmdWrite(0x15u) == 0x00000150u);

    // The same peripheral has a channel for each processor; only one of them owns the interrupts.
    assert(channelServes(0x80000013u, 0x013u, true));
    assert(!channelServes(0x00000013u, 0x013u, true) && channelServes(0x00000013u, 0x013u, false));
    assert(!channelServes(0x80000062u, 0x013u, true));
    assert(!channelServes(0u, 0u, false) && !channelServes(0xffffffffu, 0xfffu, true));   // unused, and a bus that answers with ones

    // Power key and volume up (bits 7 and 6, high while pressed): rising edge. The resin and warm reset bits of the same registers stay.
    EdgeSetup s = edgeSetup({0x03u, 0x03u, 0x01u}, 0xc0u, false);
    assert(s.type == 0xc3u && s.high == 0xc3u && s.low == 0x01u);
    s = edgeSetup({0xc0u, 0x00u, 0xc0u}, 0xc0u, false);   // the boot loader had both keys on release
    assert(s.type == 0xc0u && s.high == 0xc0u && s.low == 0x00u);
    // Volume down (a pin, low while pressed): falling edge only.
    s = edgeSetup({0x01u, 0x01u, 0x01u}, 0x01u, true);
    assert(s.type == 0x01u && s.high == 0x00u && s.low == 0x01u);

    // PDC_LEVEL_HIGH 0b100, PDC_EDGE_FALLING 0b010, PDC_EDGE_DUAL 0b111, enable bit 3 (v3.2); whatever else is in the word stays.
    assert(pdcConfig(0u, kPdcLevelHigh) == 0xcu && pdcConfig(0u, kPdcFalling) == 0xau && pdcConfig(0u, kPdcBothEdges) == 0xfu);
    assert(pdcConfig(0x00000407u, kPdcLevelHigh) == 0x0000040cu);

    // IRQ_i_CFG = 0x110 + 4 * pin. Linux pinctrl-alor.c: GPIO 88 (the cover) is wake pin 136, GPIO 61 (the charge pump) is 139, GPIO 55 (the touch
    // controller) is 182; the live device tree's qcom,pdc-ranges <0 745 38> .. <130 717 12> .. <180 504 9> names their SPIs, the GIC counts those from 32.
    assert(pdcConfigReg(1u) == 0x114u && pdcConfigReg(136u) == 0x330u && pdcConfigReg(139u) == 0x33cu && pdcConfigReg(182u) == 0x3e8u);
    assert(pdcIntid(1u) == 778u && pdcIntid(136u) == 755u && pdcIntid(139u) == 758u && pdcIntid(182u) == 538u);

    // 999 strange interrupts in a row are borne, one of ours in between starts the count again.
    Storm storm;
    for (uint32_t i = 0u; i < 999u; ++i) assert(!storm.step(false));
    assert(!storm.step(true));
    for (uint32_t i = 0u; i < 999u; ++i) assert(!storm.step(false));
    assert(storm.step(false));

    // Two hours later, lowest byte first; and across the end of the counter.
    AlarmBytes a = alarmAt(0x0001f000u, 7200u);   // 0x1f000 + 0x1c20 = 0x20c20
    assert(a.b[0] == 0x20u && a.b[1] == 0x0cu && a.b[2] == 0x02u && a.b[3] == 0x00u);
    a = alarmAt(0xffffffffu, 1u);
    assert(a.b[0] == 0u && a.b[1] == 0u && a.b[2] == 0u && a.b[3] == 0u);

    printf("pmic_irq_host_test: ALL PASS\n");
    return 0;
}
