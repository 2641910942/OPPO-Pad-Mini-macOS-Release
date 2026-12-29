// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C host test (ASan+UBSan) of Opd2515SensorList.h. What is expected comes from outside: the usage pages, event types and the 16.16 format from
// Apple's published IOHIDFamily-701.60.2 (AppleHIDUsageTables.h, IOHIDEventTypes.h, IOHIDEvent.cpp), the names and the numbers that are dropped from Stats
// (github.com/exelban/stats, Modules/Sensors: values.swift HIDSensorsList, readers.swift read()). The driver's units are written out by hand.
#undef NDEBUG
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>

#include "../board/opd2515/package/Opd2515SensorList.h"

using namespace opd2515_sensor_list;

namespace {

constexpr uint32_t kNever = 0xffffffffu;

double asProgram(int32_t fixed16) { return fixed16 / 65536.0; }   // IOHIDEventGetFloatValue
bool near(double a, double b) { return std::fabs(a - b) < 1e-5; }

struct Drivers { Opd2515ThermalSeen t; Opd2515BatteryTelemetry b; };
Values of(const Drivers &d) { return values(d.t, d.b); }

// On battery at rest. The die's places: 5 + 12 of the middle cores, 7 + 4 of the prime cores, 5 of the NPU, 8 of the GPU, memory, 4 of the modem, 2 of the
// cameras, video.
Drivers usual() {
    Drivers d = {};
    for (auto &x : d.t.dieDeciC) x = 350;
    d.t.dieDeciC[16] = 412;                         // last middle core: 41.2 C
    d.t.dieDeciC[17] = 455;                         // first of the prime cores: 45.5 C
    d.t.dieDeciC[28] = 361;                         // NPU
    d.t.dieDeciC[40] = 387;                         // last of the GPU
    d.t.dieDeciC[41] = 372;                         // memory
    d.t.dieDeciC[48] = 366;                         // video
    d.t.caseDeciC = 341; d.t.boardDeciC = 340; d.t.displayDeciC = 305;
    d.b.batCentiC = 2512;                           // 25.12 C
    d.b.watch.centiC = 2512; d.b.watch.tempOk = true;
    d.b.vbatMv = 3889; d.b.ibatMa = -1423;          // out of the battery
    d.b.vbusMv = 5010; d.b.ibusMa = 440;            // left over from the last charger
    d.b.usbAgeMs = kNever;
    d.b.watch.up = true;
    return d;
}

void testApplesNumbers() {
    const Usage &t = kUsages[kTemperature], &c = kUsages[kCurrent], &v = kUsages[kVoltage];
    assert(t.page == 0xff00 && t.usage == 0x0005 && t.event == 15);                      // kHIDPage_AppleVendor, _TemperatureSensor
    assert(c.page == 0xff08 && c.usage == 0x0002 && c.event == 25 && c.power == 1);      // kHIDPage_AppleVendorPowerSensor, _Current; kIOHIDPowerTypeCurrent
    assert(v.page == 0xff08 && v.usage == 0x0003 && v.event == 25 && v.power == 2);
    assert(t.power == 0);                                                                // no power event
    assert(fixed(40700) == 2667315 && fixed(25000) == 25 * 65536 && fixed(0) == 0);      // 40.7 C: 407 * 65536 / 10
    assert(fixed(3889) == 254870 && near(asProgram(fixed(3889)), 3.889));                // 254869.5: to the nearest
    assert(fixed(-1423) == -93258 && fixed(-1000) == -65536 && fixed(160000) == 160 * 65536);
}

void testNames() {
    std::set<std::string> names;
    int kinds[3] = {};
    for (const Sensor &s : kSensors) {
        assert(s.name && std::strlen(s.name) > 3 && names.insert(s.name).second);        // programs keep them by name
        kinds[s.kind]++;
    }
    assert(kinds[0] == 10 && kinds[1] == 3 && kinds[2] == 2);
    // Which part has which of Apple's names.
    assert(!std::strcmp(kSensors[kPrime].name, "pACC MTR Temp Sensor0") && !std::strcmp(kSensors[kPerf].name, "eACC MTR Temp Sensor0"));
    assert(!std::strcmp(kSensors[kGpu].name, "GPU MTR Temp Sensor0") && !std::strcmp(kSensors[kNpu].name, "ANE MTR Temp Sensor0"));
    assert(!std::strcmp(kSensors[kMemory].name, "SOC MTR Temp Sensor0") && !std::strcmp(kSensors[kModem].name, "SOC MTR Temp Sensor1"));
    assert(!std::strcmp(kSensors[kBattery].name, "gas gauge battery"));
    for (int i : {kOut, kIn, kUsbCurrent}) assert(std::strstr(kSensors[i].name, "Current") && kSensors[i].kind == kCurrent);
    for (int i : {kBatteryVolt, kUsbVolt}) assert(std::strstr(kSensors[i].name, "Voltage") && kSensors[i].kind == kVoltage);
}

void testValues() {
    Drivers d = usual();
    Values v = of(d);
    const double want[kCount] = {45.5, 41.2, 38.7, 36.1, 37.2, 36.6, 25.12, 34.1, 34.0, 30.5, 1.423, 0, 0, 3.889, 0};   // no charger: 0, whatever was measured last
    for (int i = 0; i < kCount; ++i) {
        const double x = asProgram(fixed(v.v[i]));
        assert(near(x, want[i]) && x >= 0 && x < 300);                                   // Stats takes nothing else
    }
    d.b.watch.plug = true; d.b.usbAgeMs = 300; d.b.vbusMv = 9120; d.b.ibusMa = 2210; d.b.ibatMa = 825;
    v = of(d);
    assert(v.v[kOut] == 0 && v.v[kIn] == 825 && v.v[kUsbVolt] == 9120 && v.v[kUsbCurrent] == 2210);
    d.b.ibusMa = 0;                                                                      // full, or paused: nothing comes in
    assert(of(d).v[kUsbCurrent] == 0);
    // Seen on the tablet with the stock charger: 9.2 A into the battery, the charger's own input at 0, the two pumps with 2572 and 2581 mA at 8760 mV, and
    // the gauge's temperature 7 C too low.
    d.b.ibatMa = 9167; d.b.vbusMv = 8938; d.b.pumps = 1; d.b.pumpMv = 8760; d.b.pumpMa = 5153; d.b.batCentiC = 2100; d.b.watch.centiC = 2800;
    v = of(d);
    assert(v.v[kIn] == 9167 && v.v[kUsbCurrent] == 5153 && v.v[kUsbVolt] == 8760 && v.v[kBattery] == 28000);
    d.b.pumpMa = d.b.pumpMv = 0;                                                         // they have just begun
    v = of(d);
    assert(v.v[kUsbCurrent] == kUnknown && v.v[kUsbVolt] == kUnknown);
    d.b.watch.tempOk = false;                                                            // the two sensors of the battery contradict each other
    assert(of(d).v[kBattery] == kUnknown);
}

void testNothingKnown() {
    // Before the drivers run: all zero, the ages too.
    for (int32_t x : of(Drivers{}).v) assert(x == kUnknown);
    // They run and have measured nothing yet.
    Drivers d = {};
    for (auto &x : d.t.dieDeciC) x = -1000;
    d.t.caseDeciC = d.t.boardDeciC = d.t.displayDeciC = -1000;
    d.t.dieAgeMs = d.t.caseAgeMs = d.t.boardAgeMs = d.t.displayAgeMs = d.b.usbAgeMs = kNever;
    d.b.watch.up = true;
    for (uint32_t &a : d.b.watch.ageMs) a = kNever;
    for (int32_t x : of(d).v) assert(x == kUnknown);
    // The channel to the charger's processor is lost: nothing of the battery, the rest stays.
    d = usual();
    d.b.watch.up = false;
    const Values v = of(d);
    for (int i = 0; i < kCount; ++i) assert((v.v[i] == kUnknown) == (i == kBattery || i >= kOut));
}

void testOld() {
    using namespace opd2515_watch;
    const auto onlyUnknown = [](const Drivers &d, std::set<int> which) {
        const Values v = of(d);
        for (int i = 0; i < kCount; ++i) assert((v.v[i] == kUnknown) == (which.count(i) != 0));
    };
    Drivers all = usual();
    all.b.watch.plug = true;
    all.t.dieAgeMs = 5000;
    all.t.caseAgeMs = all.t.boardAgeMs = all.t.displayAgeMs = 110000;                    // read every 100 s with the screen dark
    all.b.usbAgeMs = 60000;
    for (uint32_t &a : all.b.watch.ageMs) a = 60000;
    onlyUnknown(all, {});
    Drivers d = all; d.t.dieAgeMs++;             onlyUnknown(d, {kPrime, kPerf, kGpu, kNpu, kMemory, kModem});
    d = all; d.t.caseAgeMs++;                    onlyUnknown(d, {kCase});
    d = all; d.t.boardAgeMs++;                   onlyUnknown(d, {kBoard});
    d = all; d.t.displayAgeMs++;                 onlyUnknown(d, {kDisplay});
    d = all; d.b.watch.ageMs[kTemp]++;           onlyUnknown(d, {kBattery});
    d = all; d.b.watch.ageMs[kVolt]++;           onlyUnknown(d, {kBatteryVolt});
    d = all; d.b.watch.ageMs[kCurr]++;           onlyUnknown(d, {kOut, kIn});
    d = all; d.b.watch.ageMs[kSoc]++;            onlyUnknown(d, {kUsbCurrent, kUsbVolt});
    d = all; d.b.usbAgeMs++;                     onlyUnknown(d, {kUsbCurrent, kUsbVolt});
    // The driver sets the current only together with the voltage: without that it is 0 and means nothing.
    d = all; d.b.vbatMv = d.b.ibatMa = 0; d.b.watch.ageMs[kVolt] = 0xffffffffu;
    onlyUnknown(d, {kBatteryVolt, kOut, kIn});
}

// What a sensor without power, without contact or with a short circuit reads as is no number for a program.
void testEmptyReadings() {
    for (int raw : {0, -1, -1000, -2048, 2047, -32768, 32767}) {                         // zeros, ones, invalid, the ends of 12 and 16 bits
        Drivers d = usual();
        for (int i = 33; i < 41; ++i) d.t.dieDeciC[i] = static_cast<int16_t>(raw);
        assert(of(d).v[kGpu] == kUnknown && of(d).v[kPrime] == 45500);
        d.t.dieDeciC[36] = 387;                                                          // one of the eight still has power
        assert(of(d).v[kGpu] == 38700);
    }
    Drivers d = usual();
    d.t.dieDeciC[41] = 1;  assert(of(d).v[kMemory] == 100);
    d.t.dieDeciC[41] = -2; assert(of(d).v[kMemory] == -200);
    for (int32_t raw : {-400, 0, 49, 951, 1270, -32768, 32768}) {
        d.t.caseDeciC = d.t.boardDeciC = d.t.displayDeciC = raw;
        const Values v = of(d);
        assert(v.v[kCase] == kUnknown && v.v[kBoard] == kUnknown && v.v[kDisplay] == kUnknown);
    }
    d.t.boardDeciC = 50; d.t.displayDeciC = 950;
    assert(of(d).v[kBoard] == 5000 && of(d).v[kDisplay] == 95000);
    for (int32_t raw : {-4000, -2000, 12000}) { d.b.watch.centiC = raw; assert(of(d).v[kBattery] == kUnknown); }
    d.b.watch.centiC = -512; assert(of(d).v[kBattery] == -5120);                            // a cold day
    d.b.vbatMv = 0; assert(of(d).v[kBatteryVolt] == kUnknown);
    d.b.watch.plug = true; d.b.usbAgeMs = 0; d.b.vbusMv = 0; d.b.ibusMa = -5;
    assert(of(d).v[kUsbVolt] == kUnknown && of(d).v[kUsbCurrent] == kUnknown);
}

void testOnceASecond() {
    Memory m = {};
    assert(m.due(0) && m.due(500));                                                      // the first one gets a value, however young the system is
    m.keep(Values{}, 0);
    assert(!m.due(999));
    m = {};
    int looks = 0;
    // Three programs that ask for everything ten times a second, for a minute.
    for (uint64_t now = 100; now <= 60000; now += 100)
        for (int asks = 0; asks < 3 * kCount; ++asks)
            if (m.due(now)) { Values v = {}; v.v[kGpu] = static_cast<int32_t>(now); m.keep(v, now); ++looks; assert(m.last.v[kGpu] == v.v[kGpu]); }
    assert(looks == 60);
    assert(!m.due(m.atMs + 999) && m.due(m.atMs + 1000) && m.due(3600000));
}

}  // namespace

int main() {
    testApplesNumbers();
    testNames();
    testValues();
    testNothingKnown();
    testOld();
    testEmptyReadings();
    testOnceASecond();
    std::puts("sensor_list_host_test: ok");
    return 0;
}
