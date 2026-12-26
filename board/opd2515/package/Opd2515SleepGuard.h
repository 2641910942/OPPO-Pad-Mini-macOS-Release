// SPDX-License-Identifier: BSD-2-Clause-Patent
// The guard of a platform sleep: the hypervisor's watchdog, and the memory dump that its bite would otherwise end in. Call sequences only,
// shared by Opd2515Sleep.cpp and tests/sleep_guard_host_test.cpp.
//
// The boot firmware leaves the memory dump switched on. The tablet does not restart after a bite then: it stops in the dump mode (USB 05c6:900e)
// with a dark screen until somebody holds the power key. So the watchdog may only run once the dump is off for certain, see dumpOff().
#ifndef OPD2515_SLEEP_GUARD_H
#define OPD2515_SLEEP_GUARD_H
#include <stdint.h>

namespace opd2515_sleep_dog {

// SMC calls and control values as in Linux drivers/watchdog/gunyah_wdt.c.
constexpr uint32_t kControl = 0x86000005u, kStatus = 0x86000006u, kPing = 0x86000007u, kSetTime = 0x86000008u;
constexpr uint64_t kOn = 3u, kOff = 2u;
constexpr uint32_t kBiteMs = 30000u;   // measured on this tablet: 32.768 s at the most, whatever larger number is set
constexpr uint32_t kPingS = 10u;
constexpr int32_t kNotAllowed = -100, kDoesNotRun = -101, kStillRuns = -102;   // our own answers, next to the hypervisor's

struct Answer { int32_t rc; uint64_t r1, r2; };   // kStatus: r1 = the control value, r2 = ms since the last ping

// Bit 0 of the control value, as it is written with kOn and kOff.
template <typename Smc>
bool running(Smc &&smc) {
    const Answer now = smc(kStatus, 0u, 0u);
    return now.rc == 0 && (now.r1 & 1u) != 0u;
}

// Is it off for certain? "Off" is refused when it is off already, so what the state says counts first.
template <typename Smc>
bool stop(Smc &&smc) {
    const int32_t rc = smc(kControl, kOff, 0u).rc;
    const Answer now = smc(kStatus, 0u, 0u);
    if (now.rc == 0) return (now.r1 & 1u) == 0u;
    return rc == 0 || (rc == -1 && now.rc == -1);   // -1 to both: this hypervisor has none
}

// On, with a full kBiteMs from now. 0 = it runs. Otherwise it was switched off again.
template <typename Smc>
int32_t arm(Smc &&smc) {
    (void)stop(smc);
    int32_t rc = smc(kSetTime, kBiteMs, kBiteMs).rc;
    if (rc == 0) rc = smc(kControl, kOn, 0u).rc;
    if (rc == 0) (void)smc(kPing, 0u, 0u);
    if (rc == 0 && !running(smc)) rc = kDoesNotRun;
    if (rc != 0) (void)stop(smc);
    return rc;
}

// It could not be switched off, so somebody has to feed it. One feeder at a time; start() says whether its thread runs. False: nobody feeds it,
// and the tablet restarts within kBiteMs. The place stays free, should another wake come before that.
template <typename Start>
bool feedWith(volatile uint32_t &fed, Start &&start) {
    if (__atomic_exchange_n(&fed, 1u, __ATOMIC_ACQ_REL) != 0u) return true;
    if (start()) return true;
    __atomic_store_n(&fed, 0u, __ATOMIC_RELEASE);
    return false;
}

// ---- The memory dump ----
// Two switches, both behind the secure world: the download mode in a register of the TCSR block (qcom,dload-mode = <&tcsr 0x19000>), and SDI, the
// boot code that keeps the memory after a watchdog's reset. Linux: qcom_scm_set_download_mode(), qcom_scm_disable_sdi().
constexpr uint32_t kSvcBoot = 0x01u, kBootSdiConfig = 0x09u, kSvcIo = 0x05u, kIoRead = 0x01u, kIoWrite = 0x02u;
constexpr uint64_t kDloadMode = 0x01fd9000ULL;
constexpr uint64_t kDloadBits = 0x31u;   // 0x01 emergency download, 0x10 full dump, 0x20 minidump
struct Secure { int64_t x0; uint64_t x1; };

// scm(service, command, count, a, b): `count` plain numbers. True only when every call was answered with success and the mode was read back as off.
template <typename Scm>
bool dumpOff(Scm &&scm) {
    const Secure before = scm(kSvcIo, kIoRead, 1u, kDloadMode, 0u);
    if (before.x0 != 0) return false;
    if (scm(kSvcIo, kIoWrite, 2u, kDloadMode, before.x1 & ~kDloadBits).x0 != 0) return false;
    const Secure after = scm(kSvcIo, kIoRead, 1u, kDloadMode, 0u);
    if (after.x0 != 0 || (after.x1 & kDloadBits) != 0u) return false;
    const Secure sdi = scm(kSvcBoot, kBootSdiConfig, 2u, 1u, 0u);   // the watchdog's debug mode off, SDI off
    return sdi.x0 == 0 && sdi.x1 == 0u;
}

}  // namespace opd2515_sleep_dog
#endif
