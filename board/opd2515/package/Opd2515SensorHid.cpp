// SPDX-License-Identifier: BSD-2-Clause-Patent
// Temperatures, currents and voltages for programs on macOS (s6 tune sensors.macos, on by default, 0 = none). A Mac offers each of its sensors as an
// object of the class IOHIDEventService on the vendor pages 0xff00/5 and 0xff08/2, /3; monitoring programs read them through
// IOHIDEventSystemClientCopyServices and IOHIDServiceClientCopyEvent, and some crash where there is not one (found by yzddmr6 with the OnePlus port, issue
// #541 of UniXNU). Opd2515SensorList.h says which there are.
//
// Nothing is measured for this and nothing runs in the background: when a program asks, it gets what the thermal governor and the battery driver have in
// memory, looked up once a second at most. No register is read, so it does not matter whether a part of the chip has power. The sensors send no events
// by themselves. Who may open them is decided by Apple's class and Apple's event system as on a Mac; nothing of that is changed here.
//
// One reader is not known: thermalmonitord may look at the temperature sensors of the same page. A Mac's sensors carry the four letters of their SMC key
// as LocationID; ours carry small numbers that are no key, so that nothing takes them for a sensor of a Mac that it has limits for.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include "Opd2515HidEventService.h"
#include "Opd2515SensorList.h"

namespace list = opd2515_sensor_list;

extern kmod_info_t g_kernel_kmod_info;
extern "C" {
void opd2515_sensor_hid_classes(void) __asm__("__GLOBAL__sub_I_Opd2515SensorHid.cpp");
kern_return_t OSKextLoadKextWithIdentifier(const char *);
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
void opd2515_thermal_seen(Opd2515ThermalSeen *out);
void opd2515_battery_get_telemetry(Opd2515BatteryTelemetry *out);
}

namespace {

IOLock *gReadLock;                               // for the values; nothing is waited for under it
list::Memory gMemory;
uint32_t gAsked, gRead, gUnknown;

int32_t ask(uint32_t id) {
    if (id >= list::kCount || !gReadLock) return list::kUnknown;
    IOLockLock(gReadLock);
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_continuous_time(), &ns);   // runs on in sleep: afterwards the values are looked up anew
    const uint64_t now = ns / 1000000ULL;
    ++gAsked;
    if (gMemory.due(now)) {
        Opd2515ThermalSeen t = {};
        Opd2515BatteryTelemetry b = {};
        opd2515_thermal_seen(&t);
        opd2515_battery_get_telemetry(&b);
        gMemory.keep(list::values(t, b), now);
        ++gRead;
    }
    const int32_t v = gMemory.last.v[id];
    if (v == list::kUnknown) ++gUnknown;
    IOLockUnlock(gReadLock);
    return v;
}

}  // namespace

class Opd2515SensorHid final : public IOHIDEventService {
    OSDeclareDefaultStructors(Opd2515SensorHid)
    IOWorkLoop *loop;
    uint32_t id;

    const list::Usage &usage() const { return list::kUsages[list::kSensors[id].kind]; }

public:
    bool initSensor(uint32_t which, IOWorkLoop *shared, OSDictionary *properties) {
        if (!IOHIDEventService::init(properties)) return false;
        id = which;
        loop = shared;                           // one for all of them
        loop->retain();
        return true;
    }
    void free() override {
        OSSafeReleaseNULL(loop);                 // Apple's part holds its own reference
        IOHIDEventService::free();
    }
    IOWorkLoop *getWorkLoop() const override { return loop; }
    // No event at all where the value is not known: Apple's sensors do the same when they cannot be read, and programs leave those out.
    IOHIDEvent *copyEvent(UInt32 type, IOHIDEvent *, IOOptionBits) override {
        const list::Usage &u = usage();
        if (type != u.event) return nullptr;
        const int32_t v = ask(id);
        if (v == list::kUnknown) return nullptr;
        const uint64_t now = mach_absolute_time();
        return u.power == 0u ? IOHIDEvent::temperatureEvent(now, list::fixed(v), 0u) : IOHIDEvent::powerEvent(now, list::fixed(v), u.power, 0u, 0u);
    }
    IOHIDEvent *copyMatchingEvent(OSDictionary *wanted) override {
        OSNumber *type = wanted ? OSDynamicCast(OSNumber, wanted->getObject("EventType")) : nullptr;
        return copyEvent(type ? type->unsigned32BitValue() : usage().event, nullptr, 0);
    }
};
OSDefineMetaClassAndStructors(Opd2515SensorHid, IOHIDEventService)

namespace {

IOLock *gLock;                                   // for the objects: one switch at a time
IOService *gNub[list::kCount];                   // the providers; each holds its sensor
uint32_t gThere;
volatile uint32_t gWant;                         // the switch; whoever comes under the lock last finds it as it is now

struct Number { const char *key; uint32_t value; };
bool numbers(OSDictionary *d, const Number *n, unsigned count) {
    bool ok = true;
    for (unsigned i = 0; ok && i < count; ++i) {
        OSNumber *v = OSNumber::withNumber(n[i].value, 32);
        ok = v && d->setObject(n[i].key, v);
        OSSafeReleaseNULL(v);
    }
    return ok;
}
bool text(OSDictionary *d, const char *key, const char *value) {
    OSString *s = OSString::withCString(value);
    const bool ok = s && d->setObject(key, s);
    OSSafeReleaseNULL(s);
    return ok;
}

// Apple's class copies these from its provider.
OSDictionary *nubProperties(uint32_t id) {
    const list::Usage &u = list::kUsages[list::kSensors[id].kind];
    const Number use[] = {{"DeviceUsagePage", u.page}, {"DeviceUsage", u.usage}};
    const Number others[] = {{"LocationID", id + 1u}, {"VendorID", 0u}, {"ProductID", 0u}, {"ReportInterval", list::kFreshMs * 1000u}};
    OSDictionary *d = OSDictionary::withCapacity(8), *pair = OSDictionary::withCapacity(2);
    OSArray *pairs = OSArray::withCapacity(1);
    const bool ok = d && pair && pairs && numbers(pair, use, 2u) && pairs->setObject(pair) && d->setObject("DeviceUsagePairs", pairs) && numbers(d, others, 4u) &&
                    d->setObject("Built-In", kOSBooleanTrue) && text(d, "Product", list::kSensors[id].name) && text(d, "Manufacturer", "OPPO");
    OSSafeReleaseNULL(pair);
    OSSafeReleaseNULL(pairs);
    if (!ok) OSSafeReleaseNULL(d);
    return d;
}
// "HIDServiceSupport": IOHIDEventSystemCreate of IOKit.framework matches only services that have it.
OSDictionary *sensorProperties() {
    OSDictionary *d = OSDictionary::withCapacity(2);
    if (d && !(d->setObject("Built-In", kOSBooleanTrue) && d->setObject("HIDServiceSupport", kOSBooleanTrue))) OSSafeReleaseNULL(d);
    return d;
}

const char *registerClass() {
    static bool done, tried;
    if (done) return nullptr;
    if (tried) return "the class was refused";   // its constructors must not run twice
    if (OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily") != KERN_SUCCESS) return "no IOHIDFamily";
    const OSSymbol *name = OSSymbol::withCString("IOHIDEventService");
    const OSMetaClass *apple = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    OSSafeReleaseNULL(name);
    if (!apple || apple->getClassSize() != sizeof(IOHIDEventService)) return "another IOHIDEventService";
    void *load = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!load) return "preModLoad";
    tried = true;
    opd2515_sensor_hid_classes();
    if (OSMetaClass::postModLoad(load) != KERN_SUCCESS) return "postModLoad";
    done = true;
    return nullptr;
}

// One sensor and its provider, both started.
bool appear(uint32_t id, IOWorkLoop *loop) {
    IOService *const root = IOService::getResourceService();
    OSDictionary *np = nubProperties(id), *sp = sensorProperties();
    IOService *nub = np && sp ? new IOService : nullptr;
    Opd2515SensorHid *s = nub && nub->init(np) ? new Opd2515SensorHid : nullptr;
    if (s && !s->initSensor(id, loop, sp)) s = nullptr;   // not released: Apple's free() would look into memory that only a complete init() has made
    bool ok = false;
    if (s) {
        nub->setName("OPD2515 Sensor");
        if (nub->attach(root)) {
            if (nub->start(root) && s->attach(nub)) {
                ok = s->start(nub);              // registers itself when all is well
                if (!ok) s->detach(nub);
            }
            if (!ok) nub->detach(root);
        }
    }
    OSSafeReleaseNULL(np);
    OSSafeReleaseNULL(sp);
    OSSafeReleaseNULL(s);                        // attached, its provider keeps it
    if (ok) gNub[id] = nub;
    else OSSafeReleaseNULL(nub);
    return ok;
}

// Makes the objects follow the switch.
void follow() {
    if (!gLock) return;
    const char *trouble = nullptr;
    IOLockLock(gLock);
    const bool on = __atomic_load_n(&gWant, __ATOMIC_ACQUIRE) != 0u;
    if (on && gThere == 0u) {
        trouble = registerClass();
        IOWorkLoop *loop = trouble ? nullptr : IOWorkLoop::workLoop();
        for (uint32_t i = 0u; loop && i < list::kCount; ++i) if (appear(i, loop)) ++gThere;
        OSSafeReleaseNULL(loop);
        if (!trouble && gThere != list::kCount) trouble = "not all could be made";
    } else if (!on) {
        // A program that is just reading one keeps the object until it is done; what the object reads from is never freed.
        for (IOService *&nub : gNub) {
            if (nub) (void)nub->terminate(kIOServiceRequired);   // takes the sensor along
            OSSafeReleaseNULL(nub);
        }
        gThere = 0u;
    }
    const uint32_t there = gThere;
    IOLockUnlock(gLock);
    sm8845_usbcon_printf("\r\n[sensors] %u of %u there%s%s\r\n", there, static_cast<unsigned>(list::kCount), trouble ? ", trouble: " : "", trouble ? trouble : "");
}

void followOnce(void *, wait_result_t) {
    follow();
    thread_terminate(current_thread());
}

}  // namespace

extern "C" {

void opd2515_sensor_hid_init(void) {
    if (!gReadLock) gReadLock = IOLockAlloc();
    if (!gLock) gLock = IOLockAlloc();
}

void opd2515_sensor_hid_set(uint32_t on) {
    __atomic_store_n(&gWant, on, __ATOMIC_RELEASE);
    follow();
}

// The battery driver starts: from now on there are values. On a thread of its own, the start of the charger's processor must not wait for fifteen objects.
void opd2515_sensor_hid_start(void) {
    __atomic_store_n(&gWant, 1u, __ATOMIC_RELEASE);
    thread_t th = nullptr;
    if (kernel_thread_start(followOnce, nullptr, &th) == KERN_SUCCESS) thread_deallocate(th);
    else sm8845_usbcon_printf("\r\n[sensors] no thread\r\n");   // the switch still works
}

// The values as a program would get them, also while there are no objects.
void opd2515_sensor_hid_print(void) {
    static constexpr const char *kUnit[] = {"C", "A", "V"};
    sm8845_usbcon_printf("\r\n[sensors] %u of %u there, asked=%u looked up=%u not known=%u\r\n", gThere, static_cast<unsigned>(list::kCount), gAsked, gRead, gUnknown);
    for (uint32_t i = 0u; i < list::kCount; ++i) {
        const int32_t v = ask(i);
        if (v == list::kUnknown) {
            sm8845_usbcon_printf("[sensors] %-26s not known\r\n", list::kSensors[i].name);
            continue;
        }
        const int32_t a = v < 0 ? -v : v;
        sm8845_usbcon_printf("[sensors] %-26s %s%d.%03d %s\r\n", list::kSensors[i].name, v < 0 ? "-" : "", a / 1000, a % 1000, kUnit[list::kSensors[i].kind]);
    }
}

}  // extern "C"
