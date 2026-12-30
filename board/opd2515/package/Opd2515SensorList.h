// SPDX-License-Identifier: BSD-2-Clause-Patent
// The temperatures, currents and voltages that programs on macOS can read (s6 tune sensors.macos): which ones, under which names, in which numbers.
// Everything comes from what the drivers know anyway. No kernel dependency: tests/sensor_list_host_test.cpp
//
// Names: monitoring programs look for the names of Apple's own sensors, so the parts that a Mac has too carry those. "pACC"/"eACC/GPU/ANE/SOC MTR Temp
// Sensor%" and "gas gauge battery" are in the list of Stats (github.com/exelban/stats, Modules/Sensors/values.swift). The rest has no name that anybody
// looks for; those say in plain words what they are.
// Units: degrees Celsius, amperes and volts, as Stats labels them. Programs drop what is below zero, so the battery's current is two sensors, one a
// direction. (Stats itself lists the temperatures and voltages of this kind, not the currents.)
#ifndef OPD2515_SENSOR_LIST_H
#define OPD2515_SENSOR_LIST_H

#include <stdint.h>
#include "Opd2515PowerProto.h"
#include "Opd2515TelemetryProto.h"

namespace opd2515_sensor_list {

enum Kind : uint8_t { kTemperature = 0u, kCurrent = 1u, kVoltage = 2u };
// Usage page and usage of the service, type of its event, for a power event also what it measures: AppleHIDUsageTables.h and IOHIDEventTypes.h of Apple's
// published IOHIDFamily-701.60.2.
struct Usage { uint16_t page, usage; uint8_t event, power; };
constexpr Usage kUsages[] = {{0xff00u, 5u, 15u, 0u}, {0xff08u, 2u, 25u, 1u}, {0xff08u, 3u, 25u, 2u}};

enum Id : uint8_t {
    kPrime = 0u, kPerf, kGpu, kNpu, kMemory, kModem, kBattery, kCase, kBoard, kDisplay,   // temperatures
    kOut, kIn, kUsbCurrent,                                                               // currents
    kBatteryVolt, kUsbVolt,                                                               // voltages
    kCount
};
struct Sensor { const char *name; Kind kind; };
constexpr Sensor kSensors[kCount] = {
    {"pACC MTR Temp Sensor0", kTemperature},      // the two prime cores, the hottest spot; so are the next ones
    {"eACC MTR Temp Sensor0", kTemperature},      // the six middle cores
    {"GPU MTR Temp Sensor0", kTemperature},
    {"ANE MTR Temp Sensor0", kTemperature},       // the NPU
    {"SOC MTR Temp Sensor0", kTemperature},       // the memory controller
    {"SOC MTR Temp Sensor1", kTemperature},       // modem, camera and video part
    {"gas gauge battery", kTemperature},
    {"Enclosure", kTemperature},                  // what the thermal policy takes for the case: the hotter one of the next two
    {"Main Board", kTemperature},
    {"Display", kTemperature},
    {"Battery Discharge Current", kCurrent},
    {"Battery Charge Current", kCurrent},
    {"USB-C Input Current", kCurrent},
    {"Battery Voltage", kVoltage},
    {"USB-C Input Voltage", kVoltage},
};

constexpr int32_t  kUnknown  = INT32_MIN;
constexpr uint32_t kFreshMs  = 1000u;             // the values are looked up once a second at most, however many ask
constexpr uint32_t kDieOldMs = 5000u;             // the governor reads the die every 12 ms, asleep every 250 ms; it changes quickly
constexpr uint32_t kOldMs    = 60000u;            // the battery is read every 5 s
constexpr uint32_t kCaseOldMs = OPD_SHELL_TEMP_MAX_AGE_MS; // case, board and display every 5 s, with the screen dark every 100 s

// Thousandths of a degree, an ampere or a volt.
struct Values { int32_t v[kCount]; };

// A die sensor without power reads as all zeros or all ones: 0.0 or -0.1 C.
static inline int32_t die(int32_t deciC, uint32_t age) {
    return age <= kDieOldMs && opd_tsens_is_valid(deciC) && deciC != 0 && deciC != -1 ? deciC * 100 : kUnknown;
}
static inline int32_t aged(int32_t value, uint32_t age) { return age <= kOldMs ? value : kUnknown; }
// Without contact a thermistor reads as -40 C, short-circuited as 127 C. The limits are those of the thermal policy (selectChassisShellTempDeciC).
static inline int32_t thermistor(int32_t deciC, uint32_t age) {
    return deciC >= 50 && deciC <= 950 && age <= kCaseOldMs ? deciC * 100 : kUnknown;
}

static inline Values values(const Opd2515ThermalSeen &t, const Opd2515BatteryTelemetry &b) {
    using namespace opd2515_watch;
    Opd2515TsensZones z;
    opd_tsens_zone_summary(t.dieDeciC, &z);
    Values o;
    o.v[kPrime]   = die(z.primeDeciC, t.dieAgeMs);
    o.v[kPerf]    = die(z.perfDeciC, t.dieAgeMs);
    o.v[kGpu]     = die(z.gpuDeciC, t.dieAgeMs);
    o.v[kNpu]     = die(z.nspDeciC, t.dieAgeMs);
    o.v[kMemory]  = die(z.ddrDeciC, t.dieAgeMs);
    o.v[kModem]   = die(z.mdmDeciC, t.dieAgeMs);
    o.v[kCase]    = thermistor(t.caseDeciC, t.caseAgeMs);
    o.v[kBoard]   = thermistor(t.boardDeciC, t.boardAgeMs);
    o.v[kDisplay] = thermistor(t.displayDeciC, t.displayAgeMs);
    // Without the channel to the charger's processor nothing is known, also when the ages say 0: this is what the struct looks like before the driver runs.
    const BatterySample &w = b.watch;
    const int32_t ma = w.up && w.ageMs[kVolt] != kNever ? aged(b.ibatMa, w.ageMs[kCurr]) : kUnknown;   // set together with the voltage; positive: into the battery
    // The gauge's own number is some 8 C too low while the charge pumps run (Opd2515BatteryWatch.h): this is the one that charging goes by.
    o.v[kBattery]     = w.up && w.tempOk && tempInRange(w.centiC) ? aged(w.centiC * 10, w.ageMs[kTemp]) : kUnknown;
    o.v[kOut]         = ma == kUnknown ? kUnknown : ma < 0 ? -ma : 0;
    o.v[kIn]          = ma == kUnknown ? kUnknown : ma > 0 ? ma : 0;
    o.v[kBatteryVolt] = w.up && b.vbatMv > 0 ? aged(b.vbatMv, w.ageMs[kVolt]) : kUnknown;
    // Without a charger nothing comes in: that is a zero that is known, whatever was measured last, as long as the processor answers at all.
    const bool answers = w.up && w.ageMs[kSoc] <= kOldMs;
    // The processor knows the charger's own input only. While the pumps carry the current that one is held off, and the pumps' numbers count.
    const auto pump = [](uint32_t v) { return v != 0u && v <= INT32_MAX ? static_cast<int32_t>(v) : kUnknown; };
    o.v[kUsbCurrent]  = !answers ? kUnknown : b.pumps ? pump(b.pumpMa) : !w.plug ? 0 : b.ibusMa >= 0 ? aged(b.ibusMa, b.usbAgeMs) : kUnknown;
    o.v[kUsbVolt]     = !answers ? kUnknown : b.pumps ? pump(b.pumpMv) : !w.plug ? 0 : b.vbusMv > 0 ? aged(b.vbusMv, b.usbAgeMs) : kUnknown;
    return o;
}

// The number in the event: 16.16, to the nearest.
static inline int32_t fixed(int32_t milli) {
    const int64_t n = static_cast<int64_t>(milli) * 65536;
    return static_cast<int32_t>((n + (n < 0 ? -500 : 500)) / 1000);
}

// All values are looked up together, when somebody asks and the last time is a second ago. atMs 0 = not yet.
struct Memory {
    Values   last;
    uint64_t atMs;
    bool due(uint64_t now) const { return atMs == 0u || now - atMs >= kFreshMs; }
    void keep(const Values &v, uint64_t now) { last = v; atMs = now != 0u ? now : 1u; }
};

}  // namespace opd2515_sensor_list

#endif  // OPD2515_SENSOR_LIST_H
