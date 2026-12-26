// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): the hypervisor's watchdog, call sequences and the feeder's decision.
// Shared directly between Opd2515Dog.cpp (kernel) and tests/dog_host_test.cpp (Gate C).
#pragma once
#include <stdint.h>

namespace opd2515_dog {

// SMC calls and control values as in Linux drivers/watchdog/gunyah_wdt.c.
constexpr uint32_t kControl = 0x86000005u, kStatus = 0x86000006u, kPing = 0x86000007u, kSetTime = 0x86000008u;
constexpr uint64_t kOn = 3u, kOff = 2u;

constexpr uint32_t kBiteMs = 30000u;   // the same time as in XNU patch 0048. A 16-bit number of ms, above 0x8000 reserved (gunyah_wdt.c)
constexpr uint32_t kFeedMs = 10000u;

struct Answer { int32_t rc; uint64_t r1, r2; };   // kStatus: r2 = ms since the last ping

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

// On, with a full kBiteMs from now. 0 = done.
template <typename Smc>
int32_t arm(Smc &&smc) {
    (void)stop(smc);
    int32_t rc = smc(kSetTime, kBiteMs, kBiteMs).rc;
    if (rc == 0) rc = smc(kControl, kOn, 0u).rc;
    if (rc == 0) (void)smc(kPing, 0u, 0u);
    return rc;
}

// One meal. false = it does not arrive, and the watchdog has to be switched off or it would restart a healthy tablet again and again.
template <typename Smc>
bool feed(Smc &&smc) {
    if (smc(kPing, 0u, 0u).rc != 0) return false;
    const Answer told = smc(kStatus, 0u, 0u);
    return told.rc == 0 && told.r2 <= kFeedMs / 2u;
}

// Is the switch anywhere in the boot arguments, in whatever form? If not, nobody can have armed the watchdog.
inline bool mentioned(const char *line, uint32_t size) {
    const char *const name = "opd-dog";
    for (uint32_t i = 0; i < size && line[i] != '\0'; ++i) {
        uint32_t n = 0;
        while (name[n] != '\0' && i + n < size && line[i + n] == name[n]) ++n;
        if (name[n] == '\0') return true;
    }
    return false;
}

// Whether the watchdog runs is decided once, by the kernel's first instructions (patch 0048): only they switch the memory dump off, without
// which a bite ends in a dark tablet. The driver takes over what it finds. Whatever runs is fed or switched off.
struct Dog {
    bool allowed;       // armed by patch 0048, wanted by the kernel's own reading of the boot arguments, and there is a thread to feed it
    uint32_t mode;      // 0 off, 1 on, 2 on and not fed
    int32_t rc;
    uint64_t foundMs;   // time since the kernel's first instructions when the driver took over
    uint32_t refused;   // so often in a row it could not be started again

    template <typename Smc>
    void set(Smc &&smc, uint32_t want) {
        if (want != 0u) {
            rc = arm(smc);
            mode = want;      // also if that failed: the early one may still be running. If not, the next round finds out.
        } else {
            rc = stop(smc) ? 0 : 1;
            mode = rc == 0 ? 0u : 1u;   // it cannot be switched off: then it has to be fed
        }
    }
    // startFeeder() starts the thread that calls round() every kFeedMs for ever, and says whether that worked.
    template <typename Smc, typename StartFeeder>
    void start(Smc &&smc, StartFeeder &&startFeeder, bool isMentioned, bool wanted) {
        if (!isMentioned) return;                    // not one call
        const Answer now = smc(kStatus, 0u, 0u);
        foundMs = now.r2;
        allowed = startFeeder() && wanted && now.rc == 0 && (now.r1 & 1u) != 0u;
        set(smc, allowed ? 1u : 0u);
    }
    // There is one timer. A sleep takes it for the way down and up (`taken`) and switches it off afterwards. No meal meanwhile: a hang on the way
    // up has to end in a restart. The first round after that starts it again.
    // false = it could not be fed and is off now, or `mode` says that not even that worked.
    template <typename Smc>
    bool round(Smc &&smc, bool taken = false) {
        if (mode != 1u || taken) return true;
        const Answer now = smc(kStatus, 0u, 0u);
        if (now.rc == 0 && (now.r1 & 1u) == 0u) {
            rc = arm(smc);
            if (rc != 0) (void)stop(smc);
            refused = rc == 0 ? 0u : refused + 1u;   // a sleep may have come in between its three calls: that is no reason to give up
            if (refused < 3u) return true;
        } else if (feed(smc) || feed(smc)) return true;   // twice: the thread may have been held up between ping and answer
        set(smc, 0u);
        return false;
    }
    // The console's "0", "1" and "2". false = not without opd-dog=1.
    template <typename Smc>
    bool ask(Smc &&smc, const char *what) {
        if (*what == '\0') return true;
        if (!allowed) return false;
        if (*what >= '0' && *what <= '2' && what[1] == '\0') set(smc, static_cast<uint32_t>(*what - '0'));
        return true;
    }
};

} // namespace opd2515_dog
