// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C host test of Opd2515PonLogProto.h. The numbers are those of the tables in OPPO's public drivers/soc/qcom/pmic-pon-log.c, set by hand.
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>

#include "../board/opd2515/package/Opd2515PonLogProto.h"

using namespace opd2515_ponlog;

namespace {
struct Ring {
    uint8_t byte[kRing] = {};
    uint32_t at = 0;
    void put(uint8_t state, uint8_t event, uint16_t data) {
        for (const uint8_t b : {state, event, static_cast<uint8_t>(data >> 8), static_cast<uint8_t>(data)}) { byte[at] = b; at = (at + 1u) % kRing; }
    }
    uint8_t push() const { return static_cast<uint8_t>(0x4b + at % 117u); }
    uint8_t block() const { return static_cast<uint8_t>(at / 117u); }
};

// What the log at the start says: the entries of the last turn that tell something, one after the other.
void expectTurn(const Ring &r, std::initializer_list<const char *> lines) {
    Entry e[kMaxEntries];
    char text[128];
    const int n = read(r.byte, 1u, r.push(), r.block(), e);
    int from = 0, to = 0;
    assert(n > 0 && lastTurn(e, n, &from, &to));
    auto want = lines.begin();
    for (int i = from; i < to; ++i) {
        if (!tells(e[i])) continue;
        say(e[i], text, sizeof(text));
        if (want == lines.end() || std::strcmp(text, *want) != 0) { std::printf("got \"%s\", not \"%s\"\n", text, want == lines.end() ? "(end)" : *want); assert(false); }
        ++want;
    }
    assert(want == lines.end());
}
constexpr const char *kLetGo = "off by power hold let go (a restart or power-off that was asked for, or a hang: the chip cannot tell)";
}

int main() {
    assert(kPerBlock == 117u && kRing == 234u && kMaxEntries == 58u);
    assert(kRegBlocks == 0x45u && kRegPush == 0x46u && kRegPushBlock == 0x47u);
    char text[256];
    Entry e[kMaxEntries];

    // An ordinary restart after one with the power key held; the entries lie across the seam of the two blocks and across the end of the ring.
    for (uint32_t start = 0u; start < kRing; ++start) {
        Ring r;
        r.at = start;
        r.put(3, 0x06, 0x0080); r.put(4, 0x07, 0x0007); r.put(1, 0x01, 0x0085); r.put(1, 0x0d, 0); r.put(1, 0x0e, 0);
        r.put(3, 0x06, 0x0084); r.put(4, 0x07, 0x0001); r.put(1, 0x01, 0x0084); r.put(1, 0x09, 0); r.put(1, 0x0e, 0);
        const int n = read(r.byte, 1u, r.push(), r.block(), e);
        assert(n == 10 && e[0].event == 0x06 && e[0].data == 0x0080 && e[0].state == 3 && e[9].event == 0x0e);
        int from = 0, to = 0;
        assert(lastTurn(e, n, &from, &to) && from == 5 && to == 9);
        expectTurn(r, {kLetGo, "warm reset", "start by power hold"});
        // The place and the block of the next byte cannot be taken for each other.
        assert(read(r.byte, 1u, r.block(), r.push(), e) == -1);
    }

    // An ordinary restart as the tablet logs it, twice; then a warm reset. It is no way down: what came before it is told as well.
    const auto hard = [](Ring &r) {
        r.put(4, 0x06, 0x0084); r.put(4, 0x07, 0x0007); r.put(5, 0x03, 0x0078); r.put(5, 0x05, 0x01eb); r.put(5, 0x01, 0x0085); r.put(5, 0x01, 0x71c2);
        r.put(1, 0x0d, 0); r.put(1, 0x05, 0x01eb); r.put(1, 0x0f, 0); r.put(1, 0x08, 0); r.put(3, 0x0e, 0);
    };
    const auto warm = [](Ring &r, uint16_t count) { r.put(4, 0x06, 0x0084); r.put(4, 0x07, 0x0001); r.put(7, 0x0f, 0); r.put(7, 0x08, count); r.put(3, 0x0e, 0); };
    Ring restarts;
    hard(restarts); hard(restarts);
    expectTurn(restarts, {kLetGo, "hard reset", "start by restart", "start by charger"});
    Ring dip;
    hard(dip);
    dip.put(0, 0x09, 0x0040); dip.put(5, 0x01, 0x71c2); dip.put(1, 0x08, 0); dip.put(3, 0x0e, 0);
    warm(dip, 1);
    expectTurn(dip, {"faults undervoltage", "start by charger", kLetGo, "warm reset"});
    warm(dip, 2);
    expectTurn(dip, {"faults undervoltage", "start by charger", kLetGo, "warm reset", kLetGo, "warm reset"});
    hard(dip);
    expectTurn(dip, {kLetGo, "hard reset", "start by restart", "start by charger"});
    // What came after the last finished start is not its reason.
    dip.put(3, 0x06, 0x0080);
    expectTurn(dip, {kLetGo, "hard reset", "start by restart", "start by charger"});

    // A full ring: 58 entries, the two bytes that are left over belong to nobody.
    Ring full;
    for (uint32_t i = 0; i < 200u; ++i) full.put(3, 0x08, static_cast<uint16_t>(i + 1u));
    int n = read(full.byte, 1u, full.push(), full.block(), e);
    assert(n == 58 && e[57].data == 200u && e[0].data == 143u);
    int from = 0, to = 0;
    assert(!lastTurn(e, n, &from, &to));

    // Registers that cannot be: no log.
    assert(read(full.byte, 1u, 0x4a, 0, e) == -1 && read(full.byte, 1u, 0xc0, 0, e) == -1 && read(full.byte, 1u, 0x4b, 2, e) == -1);
    assert(read(full.byte, 0u, 0x4b, 0, e) == -1 && read(full.byte, 2u, 0x4b, 0, e) == -1);
    const uint8_t none[kRing] = {};
    assert(read(none, 1u, 0x4b, 0, e) == 0);

    // The reasons one looks for.
    const struct { Entry e; bool tells; const char *is; } kCases[] = {
        {{3, 0x06, 0x0080}, true, "off by power key held"},
        {{3, 0x06, 0x0081}, true, "off by volume key held"},
        {{3, 0x06, 0x0082}, true, "off by power and volume key held"},
        {{3, 0x06, 0x0083}, true, "off by watchdog of the power chip"},
        {{3, 0x06, 0x0085}, true, "off by software reset"},
        {{3, 0x06, 0x0086}, true, "off by volume key"},
        {{3, 0x06, 0x0087}, true, "off by power key"},
        {{3, 0x06, 0x31f5}, true, "off by battery current alarm (chip 3)"},
        {{3, 0x06, 0x11d0}, true, "off by overcurrent (chip 1)"},
        {{3, 0x06, 0x21d0}, true, "off by overcurrent (chip 2)"},
        {{3, 0x06, 0x41d0}, true, "off by overcurrent (chip 4)"},
        {{3, 0x06, 0x51d0}, true, "off by overcurrent (chip 5)"},
        {{3, 0x06, 0x21e3}, true, "off by battery current alarm (chip 2)"},
        {{3, 0x06, 0x71c5}, true, "off by chip 0x07 block 0x1c line 0x5"},
        {{3, 0x06, 0x12fa}, true, "off by chip 0x11 block 0x2f line 0x2"},   // bit 3 is the chip's fifth bit
        {{1, 0x01, 0x0084}, true, "start by power hold"},
        {{1, 0x01, 0x0085}, true, "start by restart"},
        {{1, 0x01, 0x0086}, true, "start by volume key"},
        {{1, 0x01, 0x0087}, true, "start by power key"},
        {{1, 0x01, 0x0202}, true, "start by charger"},
        {{1, 0x01, 0x0621}, true, "start by clock alarm"},
        {{1, 0x01, 0x18a0}, true, "start by charger"},
        {{1, 0x01, 0x18c0}, true, "start by GPIO 5 (chip 1)"},
        {{1, 0x01, 0x2763}, true, "start by charger"},
        {{1, 0x01, 0x31c2}, true, "start by charger"},
        {{1, 0x01, 0x8732}, true, "start by charger"},
        {{1, 0x01, 0x0640}, true, "start by sudden power loss"},
        {{1, 0x01, 0x71c2}, true, "start by charger"},
        {{4, 0x07, 0x0001}, true, "warm reset"},
        {{4, 0x07, 0x0007}, true, "hard reset"},
        {{4, 0x07, 0x0004}, true, "power off"},
        {{4, 0x07, 0x0002}, true, "reset of kind 0x02"},
        {{0, 0x09, 0x0000}, false, "faults none"},
        {{0, 0x09, 0x0040}, true, "faults undervoltage"},
        {{0, 0x09, 0x8040}, true, "faults undervoltage, too hot"},
        {{0, 0x09, 0x0100}, true, "faults bit 0x0"},
        {{0, 0x09, 0x00ff}, true, "faults GP0+GP1+GP2+GP3+bandgap+overvoltage+undervoltage+analog supply"},
        {{0, 0x09, 0xff00}, true, "faults bit 0x0+bit 0x1+power chip not ready+FAULT_N+watchdog+sequence refused+start repeated+too hot"},
        {{0, 0x0a, 0x00ff}, true, "faults GP4+GP5+GP6+GP7+GP8+GP9+GP10+GP11"},
        {{0, 0x0a, 0x0100}, false, "faults none"},
        {{0, 0x0a, 0x0081}, true, "faults GP4+GP11"},
        {{0, 0x0c, 0x0020}, true, "full reset watchdog"},
        {{0, 0x0c, 0x00f0}, true, "full reset FAULT_N+watchdog+sequence refused+keys held"},
        {{0, 0x0c, 0x8000}, true, "full reset DVDD"},
        {{0, 0x0c, 0x4080}, true, "full reset keys held, XVDD"},
        {{0, 0x10, 0x0020}, true, "chip 0x01 bus 0x0 faults overvoltage"},
        {{0, 0x36, 0x0400}, true, "chip 0x07 bus 0x1 faults power chip not ready"},
        {{0, 0x8f, 0x0001}, false, "event 0x8f 0x0001"},
        {{3, 0x05, 0x01ff}, false, "event 0x05 0x01ff"},
    };
    for (const auto &c : kCases) {
        say(c.e, text, sizeof(text));
        if (std::strcmp(text, c.is) != 0) { std::printf("got \"%s\", not \"%s\"\n", text, c.is); return 1; }
        assert(tells(c.e) == c.tells);
    }

    assert(std::strcmp(stateName(3), "on") == 0 && std::strcmp(stateName(7), "warm reset") == 0 && std::strcmp(stateName(8), "?") == 0);
    assert(kPpid[0] == 0x074u && kPpid[1] == 0x075u);   // sdam@7400, sdam@7500: the order of the device tree

    // Too little room: cut, with dots at the end, never written past the end.
    char small[9];
    std::memset(small, 'x', sizeof(small));
    say(Entry{3, 0x06, 0x0080}, small, 8u);
    assert(std::strcmp(small, "off ...") == 0 && small[8] == 'x');
    say(Entry{3, 0x06, 0x0080}, small, 2u);
    assert(std::strcmp(small, ".") == 0);
    char line[128];
    say(Entry{0, 0x10, 0xffff}, line, sizeof(line));   // the longest there is does not fit the line of the log
    assert(std::strlen(line) == sizeof(line) - 1u && std::strcmp(line + sizeof(line) - 4u, "...") == 0);
    std::puts("pon_log_host_test: ok");
    return 0;
}
