// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): stand-in for Apple's SMC, so that System Settings > Battery offers all three energy modes and its charge
// limit works. What it answers and why: Opd2515SmcProto.h. macOS keeps the chosen mode itself; opd-tuned passes it on (kern.opd2515.power_mode).
// The charge limit goes to the battery driver, which holds it together with the user's own one (chargeLimitApply in Opd2515AuxProto.h).
//
// IOUSBHostFamily would take any AppleSMC for Apple's own class when the device tree's product node has "usb-c-smc-pwr" (ours has not);
// then nothing is published.
#include "Opd2515SmcProto.h"

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/OSKextLib.h>
#include <mach/kmod.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
void opd2515_smc_static_init(void) __asm__("__GLOBAL__sub_I_Opd2515Smc.cpp");
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
void opd2515_smc_publish(void);
void opd2515_battery_set_macos_limit(uint32_t percent, uint32_t flags);
uint32_t opd2515_battery_get_macos_limit(void);
}

// powerd has it (apple-oss-distributions/PowerManagement, pmconfigd/entitlements.plist). Without it the limit can be read, not written.
static const char kMayLimit[] = "com.apple.private.iokit.soc-limit";
static const char kMayAsk[] = "com.apple.private.applesmc.user-access";   // thermalmonitord; it reads only, here as well

class AppleSMC : public IOService {
    OSDeclareDefaultStructors(AppleSMC)
};
OSDefineMetaClassAndStructors(AppleSMC, IOService)

class AppleSMCClient : public IOUserClient {
    OSDeclareDefaultStructors(AppleSMCClient)

    static IOReturn sNothing(OSObject *, void *, IOExternalMethodArguments *) { return kIOReturnSuccess; }
    static IOReturn sCall(OSObject *target, void *, IOExternalMethodArguments *a) {
        using namespace opd2515_smc;
        const uint32_t now = opd2515_battery_get_macos_limit();
        ChargeLimit limit = { static_cast<uint8_t>(now), static_cast<uint8_t>(now >> 8) };
        const Answer done = answer(static_cast<const uint8_t *>(a->structureInput), a->structureInputSize, static_cast<uint8_t *>(a->structureOutput),
                                   a->structureOutputSize, limit, static_cast<AppleSMCClient *>(target)->mayLimit);
        if (done == kNobodySendsThis) return kIOReturnBadArgument;
        if (done == kLimitWritten) opd2515_battery_set_macos_limit(limit.percent, limit.flags);
        const uint8_t *in = static_cast<const uint8_t *>(a->structureInput), *out = static_cast<const uint8_t *>(a->structureOutput);
        if (in[kAtCommand] == kCmdWrite && out[kAtResult] != kOk) {
            static uint32_t refused = 0;
            const uint32_t n = __atomic_add_fetch(&refused, 1u, __ATOMIC_RELAXED);
            if ((n & (n - 1u)) == 0u) sm8845_usbcon_printf("[smc] write to key 0x%08x refused: 0x%02x (#%u)\r\n", getWord(in + kAtKey), out[kAtResult], n);
        }
        return kIOReturnSuccess;
    }

    bool mayLimit;   // zeroed by OSObject

public:
    bool initWithTask(task_t owner, void *token, UInt32 type) override {
        OSObject *right = copyClientEntitlement(owner, kMayLimit);
        mayLimit = right == kOSBooleanTrue;
        OSSafeReleaseNULL(right);
        right = copyClientEntitlement(owner, kMayAsk);
        const bool mayAsk = right == kOSBooleanTrue;
        OSSafeReleaseNULL(right);
        if (!opd2515_smc::mayOpen(type, mayLimit, mayAsk) || !IOUserClient::initWithTask(owner, token, type)) return false;
        setProperty("IOUserClientDefaultLocking", kOSBooleanTrue);
        return true;
    }
    bool start(IOService *provider) override { return OSDynamicCast(AppleSMC, provider) != nullptr && IOUserClient::start(provider); }
    IOReturn clientClose(void) override {
        if (getProvider() != nullptr) terminate();
        return kIOReturnSuccess;
    }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *, void *) override {
        static const IOExternalMethodDispatch kMethods[3] = {
            { &AppleSMCClient::sNothing, 0, 0, 0, 0 },   // open
            { &AppleSMCClient::sNothing, 0, 0, 0, 0 },   // close
            { &AppleSMCClient::sCall, 0, kIOUCVariableStructureSize, 0, kIOUCVariableStructureSize },
        };
        if (selector >= 3u) return kIOReturnUnsupported;
        return IOUserClient::externalMethod(selector, args, const_cast<IOExternalMethodDispatch *>(&kMethods[selector]), this, nullptr);
    }
};
OSDefineMetaClassAndStructors(AppleSMCClient, IOUserClient)

extern "C" void opd2515_smc_publish(void) {
    static bool tried = false;
    if (tried) return;
    tried = true;
    IORegistryEntry *product = IORegistryEntry::fromPath("/product", gIODTPlane);
    const bool taken = product && product->getProperty("usb-c-smc-pwr") != nullptr;
    OSSafeReleaseNULL(product);
    IOService *parent = IOService::getResourceService();
    void *handle = (taken || !parent) ? nullptr : OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) { sm8845_usbcon_printf("[smc] not published (%s)\r\n", taken ? "usb-c-smc-pwr" : "no parent"); return; }
    opd2515_smc_static_init();
    if (OSMetaClass::postModLoad(handle) != 0) { sm8845_usbcon_printf("[smc] postModLoad failed\r\n"); return; }
    AppleSMC *svc = OSTypeAlloc(AppleSMC);
    bool attached = false;
    if (svc && svc->init() && (attached = svc->attach(parent)) && svc->start(parent)) {
        svc->setProperty("IOUserClientClass", "AppleSMCClient");
        svc->registerService();
        sm8845_usbcon_printf("[smc] High Power and the charge limit offered to macOS\r\n");
    } else {
        if (attached) svc->detach(parent);
        sm8845_usbcon_printf("[smc] publish failed\r\n");
    }
    OSSafeReleaseNULL(svc);
}
