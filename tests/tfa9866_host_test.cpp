// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
//
// Gate C real-source host test for board/opd2515/package/Opd2515Tfa9866Proto.h.
// Regression coverage for Issue #105: dual TFA9866 speakers MUST map to distinct
// play slots. Expected values come from two sources outside this repository:
//   - field positions: tfa986x_tfafieldnames.h in OPPO's GPL source of this tablet (codecs/tfa98xx-v6)
//   - slots: the stock ColorOS tfa98xx.cnt, also quoted in the issue (0x34: 0x21[11:8] = 0, 0x35: 0x21[11:8] = 1)

#include <cstdio>
#include <cstdlib>
#include <initializer_list>

#include "../board/opd2515/package/Opd2515Tfa9866Proto.h"

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            std::exit(1);                                                        \
        }                                                                        \
    } while (0)

// OPPO's header writes a field as 0xRRPL: register RR, lowest bit P, length L + 1.
constexpr unsigned kTDMSLOTS  = 0x2061u; // slots per frame
constexpr unsigned kTDMSLLN   = 0x2081u; // slot length
constexpr unsigned kTDMSSIZE  = 0x20a1u; // sample size
constexpr unsigned kTDMNBCK   = 0x20c3u; // bit clocks per frame
constexpr unsigned kTDMSRC0E  = 0x2140u; // sending on the bus
constexpr unsigned kTDMSPKS   = 0x2183u; // slot the speaker plays
constexpr unsigned kTDMSRC0S  = 0x2203u; // slot the chip sends on

static unsigned field(const opd2515_tfa9866::Tfa9866TdmConfig &c, unsigned f) {
    const unsigned reg = f >> 8, v = reg == 0x20u ? c.reg20 : reg == 0x21u ? c.reg21 : c.reg22;
    return (v >> ((f >> 4) & 0xfu)) & ((2u << (f & 0xfu)) - 1u);
}

static void testDualTfa9866StereoSlotMapping() {
    using namespace opd2515_tfa9866;

    Tfa9866TdmConfig left{};
    Tfa9866TdmConfig right{};

    CHECK(tdmConfigForAddr(kLeftAddr, &left));
    CHECK(tdmConfigForAddr(kRightAddr, &right));
    CHECK(left.i2cAddr == 0x34u && left.rxSlot == 0u);
    CHECK(right.i2cAddr == 0x35u && right.rxSlot == 1u);

    // Fail-before-Fix invariant (240f12d): the two amplifiers must never play the same slot.
    CHECK(field(left, kTDMSPKS) != field(right, kTDMSPKS));
    CHECK(field(left, kTDMSPKS) == 0u);
    CHECK(field(right, kTDMSPKS) == 1u);
    CHECK(field(left, kTDMSRC0S) == 0u);
    CHECK(field(right, kTDMSRC0S) == 1u);

    // Both slots must fit into the frame. Stock: 64 clocks (code 2) and 32-bit slots (code 3). Our bus has 32 clocks
    // (48 kHz x 2 x 16 bit = 1.536 MHz, code 0), which leaves 16 bits for each of the two slots (code 0).
    for (const Tfa9866TdmConfig *c : {&left, &right}) {
        CHECK(field(*c, kTDMNBCK) == 0u);
        CHECK(field(*c, kTDMSLOTS) == 0u);
        CHECK(field(*c, kTDMSLLN) == 0u);
        CHECK(field(*c, kTDMSSIZE) == 0u);
        CHECK(field(*c, kTDMSRC0E) == 0u);
        CHECK((c->reg20 & 1u) == 1u);
    }

    // The whole values, as read back from both chips on the tablet.
    CHECK(left.reg20 == 0x0021u && left.reg21 == 0x0007u);
    CHECK(right.reg20 == 0x0021u && right.reg21 == 0x0107u);
}

static void testFailClosedOnInvalidInputs() {
    using namespace opd2515_tfa9866;

    Tfa9866TdmConfig cfg{};
    CHECK(!tdmConfigForAddr(kLeftAddr, nullptr));
    CHECK(!tdmConfigForAddr(0x00u, &cfg));
    CHECK(!tdmConfigForAddr(0x36u, &cfg));
    CHECK(!tdmConfigForAddr(0x42u, &cfg)); // WAS4783 shares I2C20 bus; must never match TFA9866
}

int main() {
    testDualTfa9866StereoSlotMapping();
    testFailClosedOnInvalidInputs();
    std::printf("PASS: tfa9866_host_test (2/2 suites: stereo L/R play slot 0x34->0 / 0x35->1, fail-closed invalid addr)\n");
    return 0;
}
