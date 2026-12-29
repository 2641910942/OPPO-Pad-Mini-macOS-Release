// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): Ethernet interface of the hotspot (`s6 wifi ap on`, access point on vdev 2 in Opd2515Wifi.cpp).
//
// An ordinary IOEthernetController, so that macOS lists it as an Ethernet adapter and Internet Sharing can put it into its
// bridge like any other. It is published with the first start of the hotspot and not before; then it stays, and its link
// follows the hotspot. macOS chooses its number (enN); en0 and en1 are not touched.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <libkern/c++/OSMetaClass.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <sys/kpi_mbuf.h>
#include <net/kpi_interface.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-anon-enum-enum-conversion"
#define __PRIVATE_SPI__
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/network/IOEthernetInterface.h>
#include <IOKit/network/IONetworkMedium.h>
#include <IOKit/network/IOOutputQueue.h>
#pragma clang diagnostic pop
#include "Opd2515Wifi.h"

static_assert(sizeof(IOEthernetController) == OPD2515_ETHERNET_CONTROLLER_SIZE,
              "IOEthernetController size must match 26C5035r collection");

extern kmod_info_t g_kernel_kmod_info;
extern "C" {
void opd2515_wifi_ap_net_static_init(void) __asm__("__GLOBAL__sub_I_Opd2515WifiApNet.cpp");
extern volatile int opd2515_ethernet_state;
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
}

class Opd2515WifiApNet : public IOEthernetController {
    OSDeclareDefaultStructors(Opd2515WifiApNet)

    static constexpr uint32_t kFrameCap = 1536u;

    IOEthernetInterface   *fInterface = nullptr;
    const IONetworkMedium *fMedium    = nullptr;
    IOLock                *fTxLock    = nullptr;
    uint8_t               *fTxBuf     = nullptr;
    volatile uint32_t      fEnabled   = 0;
    volatile uint32_t      fLink      = 0;
    bool setUp();
    uint64_t               fTxOk = 0, fTxOff = 0, fTxSize = 0, fTxErr = 0;   // under fTxLock, except for the drops
    uint64_t               fRxOk = 0, fRxOff = 0, fRxNoBuf = 0;              // the Wi-Fi worker's

public:
    uint8_t fAddress[6] = {};

    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

    UInt32 getFeatures() const override { return kIONetworkFeatureNoBSDWait; }

    IOReturn getHardwareAddress(IOEthernetAddress *out) override {
        if (!out) return kIOReturnBadArgument;
        memcpy(out->bytes, fAddress, sizeof(fAddress));
        return kIOReturnSuccess;
    }

    IOReturn enable(IONetworkInterface *) override {
        __atomic_store_n(&fEnabled, 1u, __ATOMIC_RELEASE);
        return kIOReturnSuccess;
    }
    IOReturn disable(IONetworkInterface *) override {
        __atomic_store_n(&fEnabled, 0u, __ATOMIC_RELEASE);
        return kIOReturnSuccess;
    }
    // Everything the clients send arrives anyway
    IOReturn setPromiscuousMode(bool) override { return kIOReturnSuccess; }
    IOReturn setMulticastMode(bool) override { return kIOReturnSuccess; }
    IOReturn setMulticastList(IOEthernetAddress *, UInt32) override { return kIOReturnSuccess; }

    // Returns an errno value, never kIOReturnOutputDropped (1 == EPERM)
    UInt32 outputPacket(mbuf_t packet, void *) override {
        if (!packet) return EINVAL;
        const size_t total = mbuf_pkthdr_len(packet);
        UInt32 rc = 0u;
        IOLockLock(fTxLock);
        if (!__atomic_load_n(&fEnabled, __ATOMIC_ACQUIRE) || !__atomic_load_n(&fLink, __ATOMIC_ACQUIRE)) {
            fTxOff++;
            rc = ENETDOWN;
        } else if (total < 14u || total > kFrameCap || mbuf_copydata(packet, 0, total, fTxBuf) != 0) {
            fTxSize++;
            rc = EINVAL;
        } else {
            rc = static_cast<UInt32>(opd2515_wifi_ap_tx_eth(fTxBuf, static_cast<uint32_t>(total)));
            if (rc == 0u) fTxOk++;
            else fTxErr++;
        }
        IOLockUnlock(fTxLock);
        freePacket(packet);
        if (fInterface) ifnet_stat_increment_out(fInterface->getIfnet(), rc == 0u ? 1u : 0u, 0u, rc == 0u ? 0u : 1u);   // the family counts the bytes only
        return rc;
    }

    // The three below: Wi-Fi worker thread
    void onLink(bool up, uint64_t bps) {
        __atomic_store_n(&fLink, up ? 1u : 0u, __ATOMIC_RELEASE);
        if (up) setLinkStatus(kIONetworkLinkValid | kIONetworkLinkActive, fMedium, bps);
        else setLinkStatus(kIONetworkLinkValid, nullptr);
    }
    void onFrame(const uint8_t *eth, uint32_t len) {
        if (!__atomic_load_n(&fEnabled, __ATOMIC_ACQUIRE)) { fRxOff++; return; }
        mbuf_t m = allocatePacket(len);
        if (!m) { fRxNoBuf++; return; }
        if (mbuf_copyback(m, 0, len, eth, MBUF_DONTWAIT) != 0) {
            freePacket(m);
            fRxNoBuf++;
            return;
        }
        fInterface->inputPacket(m, len, IONetworkInterface::kInputOptionQueuePacket);
        fRxOk++;
    }
    void onFlush() { (void)fInterface->flushInputQueue(); }

    ifnet_t ifnet() const { return fInterface ? fInterface->getIfnet() : nullptr; }
    void printStatus() const {
        ifnet_t ifp = ifnet();
        sm8845_usbcon_printf("[wifi]   interface: %s%u enabled=%u link=%u tx=%llu(off=%llu size=%llu err=%llu) rx=%llu(off=%llu nobuf=%llu)\r\n",
                             ifp ? ifnet_name(ifp) : "no name yet ", ifp ? ifnet_unit(ifp) : 0u,
                             __atomic_load_n(&fEnabled, __ATOMIC_ACQUIRE), __atomic_load_n(&fLink, __ATOMIC_ACQUIRE),
                             (unsigned long long)fTxOk, (unsigned long long)fTxOff, (unsigned long long)fTxSize, (unsigned long long)fTxErr,
                             (unsigned long long)fRxOk, (unsigned long long)fRxOff, (unsigned long long)fRxNoBuf);
    }
};

OSDefineMetaClassAndStructors(Opd2515WifiApNet, IOEthernetController)

static Opd2515WifiApNet *volatile gApNet = nullptr;
static volatile uint32_t gApNetBusy = 0u;
static volatile int gApNetState = 0;   // 1: published; negative: the step that failed

static void apNetOnLink(bool up, uint64_t bps) { gApNet->onLink(up, bps); }
static void apNetOnFrame(const uint8_t *eth, uint32_t len) { gApNet->onFrame(eth, len); }
static void apNetOnFlush(void) { gApNet->onFlush(); }
static const Opd2515WifiApEvents kApNetEvents = { apNetOnLink, apNetOnFrame, apNetOnFlush };

bool Opd2515WifiApNet::start(IOService *provider) {
    if (!IOEthernetController::start(provider)) return false;
    if (setUp()) return true;
    stop(provider);   // the family's part has started; nobody calls it after a start that failed
    return false;
}

bool Opd2515WifiApNet::setUp() {
    fTxLock = IOLockAlloc();
    fTxBuf = static_cast<uint8_t *>(IOMallocData(kFrameCap));
    if (!fTxLock || !fTxBuf) return false;

    OSDictionary *media = OSDictionary::withCapacity(1);
    IONetworkMedium *autoMed = IONetworkMedium::medium(
        static_cast<IOMediumType>(kIOMediumEthernetAuto) | static_cast<IOMediumType>(kIOMediumOptionFullDuplex), 0u);
    const bool ok = media && autoMed && IONetworkMedium::addMedium(media, autoMed) && publishMediumDictionary(media);
    fMedium = ok ? IONetworkMedium::getMediumWithType(getMediumDictionary(), autoMed->getType()) : nullptr;
    OSSafeReleaseNULL(autoMed);
    OSSafeReleaseNULL(media);
    if (!fMedium || !setSelectedMedium(fMedium)) return false;
    setLinkStatus(kIONetworkLinkValid, nullptr);
    setProperty("IOBuiltin", false);

    if (!attachInterface(reinterpret_cast<IONetworkInterface **>(&fInterface), false)) return false;
    fInterface->setProperty("IOBuiltin", false);
    fInterface->registerService();
    return true;
}

void Opd2515WifiApNet::stop(IOService *provider) {
    if (fInterface) {
        detachInterface(fInterface);
        OSSafeReleaseNULL(fInterface);
    }
    IOEthernetController::stop(provider);
}

void Opd2515WifiApNet::free() {
    if (fTxBuf) { IOFreeData(fTxBuf, kFrameCap); fTxBuf = nullptr; }
    if (fTxLock) { IOLockFree(fTxLock); fTxLock = nullptr; }
    IOEthernetController::free();
}

static int apNetCreate(const uint8_t mac[6]) {
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return -2;
    opd2515_wifi_ap_net_static_init();
    if (OSMetaClass::postModLoad(handle)) return -3;
    Opd2515WifiApNet *controller = OSTypeAlloc(Opd2515WifiApNet);
    IOService *parent = IOService::getResourceService();
    if (!controller || !parent || !controller->init(nullptr)) {
        OSSafeReleaseNULL(controller);
        return -4;
    }
    memcpy(controller->fAddress, mac, sizeof(controller->fAddress));
    int rc = 1;
    if (!controller->attach(parent)) {
        rc = -5;
    } else if (!controller->start(parent)) {
        controller->detach(parent);
        rc = -6;
    } else {
        controller->registerService();
        __atomic_store_n(&gApNet, controller, __ATOMIC_RELEASE);   // kept for good, with the reference
        return rc;
    }
    OSSafeReleaseNULL(controller);
    return rc;
}

// Once; a failed try is not repeated, because the class can be registered only one time.
extern "C" int opd2515_wifi_ap_net_publish(const uint8_t mac[6]) {
    if (gApNetState != 0) return gApNetState;
    if (opd2515_ethernet_state != 1) return 0;   // Apple's network family is not there yet
    if (__atomic_exchange_n(&gApNetBusy, 1u, __ATOMIC_ACQ_REL) != 0u) return 0;
    const int rc = apNetCreate(mac);
    __atomic_store_n(&gApNetState, rc, __ATOMIC_RELEASE);
    if (rc == 1) opd2515_wifi_ap_set_events(&kApNetEvents);
    return rc;
}

extern "C" void opd2515_wifi_ap_net_name(char out[16]) {
    Opd2515WifiApNet *c = __atomic_load_n(&gApNet, __ATOMIC_ACQUIRE);
    ifnet_t ifp = c ? c->ifnet() : nullptr;
    out[0] = '\0';
    if (ifp) snprintf(out, 16u, "%s%u", ifnet_name(ifp), ifnet_unit(ifp));
}

extern "C" void opd2515_wifi_ap_net_dump(void) {
    Opd2515WifiApNet *c = __atomic_load_n(&gApNet, __ATOMIC_ACQUIRE);
    if (c) c->printStatus();
    else sm8845_usbcon_printf("[wifi]   interface: not published (state=%d)\r\n", gApNetState);
}
