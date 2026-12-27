// SPDX-License-Identifier: BSD-2-Clause-Patent
// What powerd of macOS 27.3 needs in a pack's BatteryData before it keeps a health record. The list is not ours:
// commit bc56bc28 of yzddmr6/onepluspad-2pro-macos names it (a non-empty Serial, CycleCount, MaxCapacity in mAh,
// AverageCurrent, InstantAmperage, and FullyCharged as the number 0 or 1).
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <initializer_list>
#include <map>
#include <string>

#include "../board/opd2515/package/Opd2515BatteryPack.h"

using namespace opd2515_battery;

namespace {

struct Dict {
    std::map<std::string, int64_t> numbers;
    std::map<std::string, std::string> strings;
    void operator()(const char *key, int64_t v) { assert(numbers.emplace(key, v).second); }
    void operator()(const char *key, const char *v) { assert(strings.emplace(key, v).second); }
};

Dict describe(const PackReading &r) {
    Dict d;
    describePack(r, d);
    return d;
}

// 72 %, on battery: 850 mA flow out.
constexpr PackReading kOnBattery = {72, 3915, -850, 3300, 5869, 8131, 8152, 3, false};
constexpr PackReading kCharged   = {100, 4450, 0, 2950, 8131, 8131, 8152, 4, true};

void testHealthRecordHasASerialNumber() {
    const Dict a = describe(kOnBattery), b = describe(kCharged);
    assert(a.strings.count("Serial") == 1 && !a.strings.at("Serial").empty());
    assert(a.strings.at("Serial") == b.strings.at("Serial")); // another one would start another record
}

void testWhatPowerdNeeds() {
    const Dict a = describe(kOnBattery), b = describe(kCharged);
    assert(a.numbers.at("CycleCount") == 3);
    assert(a.numbers.at("MaxCapacity") == 8131);      // mAh, not percent
    assert(a.numbers.at("DesignCapacity") == 8152);
    assert(a.numbers.at("RemainingCapacity") == 5869 && a.numbers.at("AppleRawCurrentCapacity") == 5869);
    assert(a.numbers.at("StateOfCharge") == 72 && a.numbers.at("Voltage") == 3915);
    assert(a.numbers.at("DesignCycleCount9C") == 1000);
    assert(a.numbers.at("AverageCurrent") == -850);   // drawn from the battery: stays negative
    assert(a.numbers.at("InstantAmperage") == -850);
    assert(a.numbers.at("FullyCharged") == 0 && b.numbers.at("FullyCharged") == 1);
    assert(a.numbers.at("PermanentFailureStatus") == 0);
}

// A temperature outside -20..80 C (the power source's own range) leaves out Temperature and VirtualTemperature, and only those.
void testTemperatureOutOfRange() {
    for (const int64_t bad : {int64_t{-2000}, int64_t{8000}, int64_t{-27315}, int64_t{65535}}) {
        PackReading r = kOnBattery;
        r.centiC = bad;
        const Dict d = describe(r), all = describe(kOnBattery);
        assert(d.numbers.count("Temperature") == 0 && d.numbers.count("VirtualTemperature") == 0);
        assert(d.numbers.size() == all.numbers.size() - 2u && d.strings == all.strings);
        assert(d.numbers.at("StateOfCharge") == 72 && d.numbers.at("CycleCount") == 3 && d.numbers.at("FullyCharged") == 0);
    }
    for (const int64_t good : {int64_t{3300}, int64_t{-1999}, int64_t{7999}}) {
        PackReading r = kOnBattery;
        r.centiC = good;
        const Dict d = describe(r);
        assert(d.numbers.at("Temperature") == good && d.numbers.at("VirtualTemperature") == good);
    }
}

} // namespace

int main() {
    testTemperatureOutOfRange();
    testWhatPowerdNeeds();
    testHealthRecordHasASerialNumber();
    std::printf("  PASS: battery_host_test\n");
    return 0;
}
