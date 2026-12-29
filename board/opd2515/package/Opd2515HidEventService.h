// SPDX-License-Identifier: BSD-2-Clause-Patent
// Apple's class IOHIDEventService as macOS 27.3 (26C5035r) has it: only what a subclass of ours needs. Apple's own header cannot be used here, it wants
// headers that are generated from .iig files. The names and the order of the methods are those of the public IOHIDFamily source; the build script compares
// every entry of our table with the pinned kernel collection (hid-event-service-26C5035r.json) and stops at the first difference. Declarations only,
// nothing of Apple's code (IOHIDFamily is under the APSL 2.0, see THIRD_PARTY_NOTICES.md).
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/IOTypes.h>
#include <libkern/c++/OSObject.h>

struct IOGBounds;
class OSAction;

class IOHIDEvent : public OSObject {
public:
    // 16.16 fixed point both, although the second takes 64 bits. type: 1 current, 2 voltage; subType 0 = as it is now.
    static IOHIDEvent *temperatureEvent(UInt64 time, SInt32 celsius, IOOptionBits options);
    static IOHIDEvent *powerEvent(UInt64 time, int64_t measurement, UInt32 type, UInt32 subType, IOOptionBits options);
};

class IOHIDEventService : public IOService {
    OSDeclareDefaultStructors(IOHIDEventService)
    void *state[8];   // Apple's

public:
    // Apple's versions of what IOService has. One that is missing here would silently be IOService's own in our table; the build script looks for that.
    kern_return_t Dispatch(const IORPC rpc) override;
    bool init(OSDictionary *properties) override;
    void free() override;
    IOReturn setProperties(OSObject *properties) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void close(IOService *client, IOOptionBits options) override;
    bool handleOpen(IOService *client, IOOptionBits options, void *argument) override;
    void handleClose(IOService *client, IOOptionBits options) override;
    bool handleIsOpen(const IOService *client) const override;
    bool matchPropertyTable(OSDictionary *table, SInt32 *score) override;
    IOReturn message(UInt32 type, IOService *provider, void *argument) override;
    IOReturn newUserClient(task_t owner, void *security, UInt32 type, OSDictionary *properties, IOUserClient **handler) override;

    typedef void (*Action)(OSObject *target, OSObject *sender, void *context, OSObject *event, IOOptionBits options);
    using IOService::open;
    using IOService::init;
    using IOService::matchPropertyTable;
    using IOService::newUserClient;

    virtual bool handleStart(IOService *provider);
    virtual void handleStop(IOService *provider);
    virtual OSString *getTransport();
    virtual UInt32 getLocationID();
    virtual UInt32 getVendorID();
    virtual UInt32 getVendorIDSource();
    virtual UInt32 getProductID();
    virtual UInt32 getVersion();
    virtual UInt32 getCountryCode();
    virtual OSString *getManufacturer();
    virtual OSString *getProduct();
    virtual OSString *getSerialNumber();
    virtual OSArray *getReportElements();
    virtual IOReturn setElementValue(UInt32 page, UInt32 usage, UInt32 value);
    virtual UInt32 getElementValue(UInt32 page, UInt32 usage);
    virtual void dispatchKeyboardEvent(UInt64, UInt32, UInt32, UInt32, IOOptionBits);
    virtual void dispatchRelativePointerEvent(UInt64, SInt32, SInt32, UInt32, IOOptionBits);
    virtual void dispatchAbsolutePointerEvent(UInt64, SInt32, SInt32, IOGBounds *, UInt32, bool, SInt32, SInt32, SInt32, IOOptionBits);
    virtual void dispatchScrollWheelEvent(UInt64, SInt32, SInt32, SInt32, IOOptionBits);
    virtual void dispatchTabletPointerEvent(UInt64, UInt32, SInt32, SInt32, SInt32, IOGBounds *, UInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32,
                                            SInt32, SInt32, UInt32, IOOptionBits);
    virtual void dispatchTabletProximityEvent(UInt64, UInt32, bool, bool, UInt32, UInt32, IOOptionBits);
    virtual IOReturn setSystemProperties(OSDictionary *properties);
    virtual OSArray *getDeviceUsagePairs();
    virtual UInt32 getReportInterval();
    virtual void dispatchMultiAxisPointerEvent(UInt64, UInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, IOOptionBits);
    virtual void dispatchDigitizerEvent(UInt64, UInt32, UInt32, bool, UInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, IOOptionBits);
    virtual void dispatchDigitizerEventWithTiltOrientation(UInt64, UInt32, UInt32, bool, UInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32,
                                                           IOOptionBits);
    virtual void dispatchDigitizerEventWithPolarOrientation(UInt64, UInt32, UInt32, bool, UInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32,
                                                            IOOptionBits);
    virtual void dispatchUnicodeEvent(UInt64, UInt8 *, UInt32, UInt32, SInt32, IOOptionBits);
    virtual bool open(IOService *client, IOOptionBits options, void *context, Action action);
    virtual void dispatchEvent(IOHIDEvent *event, IOOptionBits options);
    virtual UInt32 getPrimaryUsagePage();
    virtual UInt32 getPrimaryUsage();
    virtual IOHIDEvent *copyEvent(UInt32 type, IOHIDEvent *matching, IOOptionBits options);
    virtual void dispatchStandardGameControllerEvent(UInt64, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, IOOptionBits);
    virtual void dispatchExtendedGameControllerEvent(UInt64, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32,
                                                     SInt32, SInt32, SInt32, SInt32, IOOptionBits);
    virtual void dispatchBiometricEvent(UInt64, SInt32, UInt32, IOOptionBits);
    virtual IOHIDEvent *copyEventForClient(OSObject *what, IOOptionBits options, void *context);
    virtual OSObject *copyPropertyForClient(const char *key, void *context) const;
    virtual IOReturn setPropertiesForClient(OSObject *properties, void *context);
    virtual bool openForClient(IOService *client, IOOptionBits options, OSDictionary *properties, void **context);
    virtual void closeForClient(IOService *client, void *context, IOOptionBits options);
    virtual void dispatchExtendedGameControllerEventWithThumbstickButtons(UInt64, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32,
        SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, boolean_t, boolean_t, IOOptionBits);
    virtual IOHIDEvent *copyMatchingEvent(OSDictionary *matching);
    virtual void dispatchScrollWheelEventWithFixed(UInt64, SInt32, SInt32, SInt32, IOOptionBits);
    virtual void dispatchKeyboardEvent(UInt64, UInt32, UInt32, UInt32, UInt8, UInt8, UInt8, IOOptionBits);
    virtual void completeCopyEvent(OSAction *action, IOHIDEvent *event, uint64_t context);
    virtual void completeSetProperties(OSAction *action, IOReturn status, uint64_t context);
    virtual void completeSetLED(OSAction *action, IOReturn status, uint64_t context);
    virtual void dispatchExtendedGameControllerEventWithOptionalButtons(UInt64, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32,
        SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, boolean_t, boolean_t, SInt32, SInt32, SInt32, SInt32, IOOptionBits);
    virtual void dispatchExtendedGameControllerEventWithOptionalBottomButtons(UInt64, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32,
        SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, boolean_t, boolean_t, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, IOOptionBits);
    OSMetaClassDeclareReservedUnused(IOHIDEventService, 29);
    OSMetaClassDeclareReservedUnused(IOHIDEventService, 30);
    OSMetaClassDeclareReservedUnused(IOHIDEventService, 31);
};
static_assert(sizeof(IOHIDEventService) == 200, "26C5035r IOHIDEventService layout");
