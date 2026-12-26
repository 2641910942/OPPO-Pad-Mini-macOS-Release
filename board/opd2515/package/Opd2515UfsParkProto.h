/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// OPPO Pad Mini (OPD2515): the order in which the storage controller goes to rest and comes back (Opd2515UfsPark.cpp), without any kernel
// dependency: tests/ufs_park_host_test.cpp runs it against a model of the controller.
//
// The link goes into hibernate (UFSHCI 4.0, DME_HIBERNATE_ENTER/EXIT), the reference clock of the memory chip stops, then every clock of the
// controller; the way back is the reverse. Order and registers as in Linux ufs-qcom.c, ufshcd.c (clock gating) and gcc-alor.c.
#pragma once
#include <stdint.h>
#include "Opd2515UfsPark.h"

namespace opd2515_ufs_park_proto {

constexpr uint32_t kAhit = 0x18u, kIs = 0x20u, kIe = 0x24u, kHcs = 0x30u, kDbr = 0x58u, kUicCmd = 0x90u, kArg1 = 0x94u, kArg2 = 0x98u, kArg3 = 0x9cu;
constexpr uint32_t kCfg1 = 0xdcu, kDevRefClk = 1u << 26, kH8Enter = 0x2700u, kH8Exit = 0x270cu;
constexpr uint32_t kIsHibernateExit = 1u << 5, kIsHibernateEnter = 1u << 6, kIsUicDone = 1u << 10;
constexpr uint32_t kDmeGet = 0x01u, kDmeHibernateEnter = 0x17u, kDmeHibernateExit = 0x18u;
// The state of our transmitter, lane 0: 1 hibernate, 2..5 awake (Linux ufs-qcom.h has 0x41 and the 1, U-Boot ufshcd-dwc.h all of them).
constexpr uint32_t kTxState = 0x0041u << 16, kTxSleep = 2u, kTxFastBurst = 5u;
constexpr uint32_t kLinkUp = 0xbu;   // HCS: memory chip present, request list ready, UIC command ready

// The clock branches, in the order they are stopped.
struct Branch { uint16_t off; uint16_t mux; uint32_t group; };
constexpr Branch kBranches[] = {
    {0x06c, 0, kUfsParkUnipro},
    {0x030, 0x068, kUfsParkLanes}, {0x0d8, 0x0ec, kUfsParkLanes}, {0x02c, 0x058, kUfsParkLanes},   // symbol clocks: moved to the crystal first
    {0x07c, 0, kUfsParkIce},
    {0x0bc, 0, kUfsParkPhyAux},
    {0x018, 0, kUfsParkAxi}, {0x0f0, 0, kUfsParkAggre},
    {0x028, 0, kUfsParkAhb},   // last off, first on: no register of the controller answers without it
};
constexpr uint32_t kCount = sizeof(kBranches) / sizeof(kBranches[0]);

// Io: hc(off), hc(off, value) the controller; gcc(off), gcc(off, value) its clocks; waitUs(n); us() a running time in microseconds;
// beforeWake() is called with the clocks on and the link still in hibernate: no request can move before it returns.
struct State {
    uint32_t ie, ahit, cbcr[kCount], mux[kCount], groups;
    bool parked, asleep;            // asleep: not parked, but the link did not come back
    bool failed;                    // the last way back ended in an error of the link or never ended
};

template <class Io> bool waitHc(Io &io, uint32_t off, uint32_t mask, uint32_t want, uint32_t limitUs) {
    const uint64_t t0 = io.us();
    while ((io.hc(off) & mask) != want) if (io.us() - t0 > limitUs) return (io.hc(off) & mask) == want;
    return true;
}

template <class Io> int uic(Io &io, uint32_t cmd, uint32_t arg) {
    if (!(io.hc(kHcs) & 8u)) return -1;
    io.hc(kIs, kIsUicDone | kIsHibernateEnter | kIsHibernateExit);
    io.hc(kArg1, arg);
    io.hc(kArg2, 0u);
    io.hc(kArg3, 0u);
    io.hc(kUicCmd, cmd);
    if (!waitHc(io, kIs, kIsUicDone, kIsUicDone, 100000u)) return -2;
    return (io.hc(kArg2) & 0xffu) != 0u ? -3 : 0;
}

template <class Io> int hibernate(Io &io, uint32_t cmd, uint32_t doneBit) {   // one UIC command, then the end of the power mode change
    const int rc = uic(io, cmd, 0u);
    if (rc != 0) return rc;
    if (!waitHc(io, kIs, doneBit, doneBit, 100000u)) return -4;
    const uint32_t mode = (io.hc(kHcs) >> 8) & 7u;
    io.hc(kIs, kIsUicDone | doneBit);
    return mode <= 1u ? 0 : -5;   // 0 = nothing to do, 1 = done; anything else is an error of the link
}

// Asked of our own end of the link, it answers in hibernate too. No answer counts as "no". It says nothing about the memory chip's end.
template <class Io> bool isAwake(Io &io) {
    if (uic(io, kDmeGet, kTxState) != 0) return false;
    const uint32_t state = io.hc(kArg3);
    io.hc(kIs, kIsUicDone);
    return state >= kTxSleep && state <= kTxFastBurst;
}

// Three tries, then the caller is told. A link that is awake refuses to wake (-3), so after an "enter" that went wrong its state is read first.
// Not after a way back that ended in an error or never ended: our end may be awake while the memory chip is gone. Then only an "exit" that
// works counts (Linux ufshcd_uic_pwr_ctrl() calls such a link broken). Untried idea: DME_PEER_GET (0x03) would ask the memory chip itself.
template <class Io> int wakeLink(Io &io, State &s, bool sleeps) {   // sleeps: it is known to be in hibernate
    int rc = 0;
    for (uint32_t n = 0; n < 3u; ++n) {
        if (n != 0u) io.waitUs(1000u);
        if ((n != 0u || !sleeps) && !s.failed && isAwake(io)) return 0;
        rc = hibernate(io, kDmeHibernateExit, kIsHibernateExit);
        if (rc == 0) {
            s.failed = false;
            return 0;
        }
        if (rc == -2 || rc == -4 || rc == -5) s.failed = true;
    }
    return rc;
}

template <class Io> void automaticOff(Io &io, uint32_t ahit) {   // the controller's own hibernate off: it brings the link back
    if (ahit == 0u) return;
    io.hc(kAhit, 0u);
    const uint64_t t0 = io.us();
    while (io.hc(kH8Enter) != io.hc(kH8Exit) && io.us() - t0 < 20000u) {}
    io.waitUs(50u);
}

// 0 = parked. Otherwise the clocks run and the interrupts are back; was the link on its way into hibernate already (-4, -5), it was woken again.
// Where that failed unpark() tries once more after the sleep and tells.
template <class Io> int park(Io &io, State &s, uint32_t groups) {
    if (s.parked) return -10;
    s.asleep = s.failed = false;                                      // of an earlier sleep
    if (io.hc(kDbr) != 0u) return -11;                                // a request is still under way
    if ((io.hc(kHcs) & kLinkUp) != kLinkUp) return -12;               // no healthy link to begin with
    s.ie = io.hc(kIe);
    s.ahit = io.hc(kAhit);
    io.hc(kIe, 0u);
    automaticOff(io, s.ahit);
    const int rc = hibernate(io, kDmeHibernateEnter, kIsHibernateEnter);
    if (rc != 0) {
        s.asleep = rc <= -4 && wakeLink(io, s, false) != 0;           // the command was taken: the link may sleep, and nobody else would wake it
        io.hc(kAhit, s.ahit);
        io.hc(kIe, s.ie);
        return rc;
    }
    s.groups = groups;
    if (groups & kUfsParkRefClk) {
        io.waitUs(110u);                                              // the memory chip wants its clock a little longer (bRefClkGatingWaitTime)
        io.hc(kCfg1, io.hc(kCfg1) & ~kDevRefClk);
        (void)io.hc(kCfg1);
    }
    for (uint32_t i = 0; i < kCount; ++i) {
        const Branch &b = kBranches[i];
        if (!(groups & b.group)) continue;
        s.cbcr[i] = io.gcc(b.off);
        if (b.mux) {
            s.mux[i] = io.gcc(b.mux);
            io.gcc(b.mux, (s.mux[i] & ~3u) | 2u);
        }
        io.gcc(b.off, s.cbcr[i] & ~1u);
    }
    (void)io.gcc(0x028u);
    s.parked = true;
    return 0;
}

template <class Io> int unpark(Io &io, State &s) {
    if (!s.parked && !s.asleep) return 1;
    if (s.asleep) {
        io.hc(kIe, 0u);
        automaticOff(io, s.ahit);                                     // park() had put it back
        const int rc = wakeLink(io, s, false);
        io.hc(kAhit, s.ahit);
        io.hc(kIe, s.ie);
        s.asleep = rc != 0;
        return rc != 0 ? rc : 1;
    }
    for (uint32_t i = kCount; i-- > 0u;) {
        const Branch &b = kBranches[i];
        if (!(s.groups & b.group)) continue;
        io.gcc(b.off, s.cbcr[i]);
        if (b.mux) {
            io.gcc(b.mux, s.mux[i]);
        } else if (s.cbcr[i] & 1u) {   // a branch that runs says so in bit 31
            const uint64_t t0 = io.us();
            while ((io.gcc(b.off) >> 31) != 0u && io.us() - t0 <= 500u) {}
        }
    }
    io.waitUs(5u);
    s.parked = false;
    io.beforeWake();
    if (s.groups & kUfsParkRefClk) {
        io.hc(kCfg1, io.hc(kCfg1) | kDevRefClk);
        (void)io.hc(kCfg1);
        io.waitUs(60u);
    }
    int rc = wakeLink(io, s, true);
    if ((io.hc(kHcs) & kLinkUp) != kLinkUp) rc = rc ? rc : -6;
    for (uint32_t i = kCount; rc == 0 && i-- > 0u;) {   // a branch that was only slow runs by now
        const Branch &b = kBranches[i];
        if ((s.groups & b.group) && !b.mux && (s.cbcr[i] & 1u) && (io.gcc(b.off) >> 31) != 0u) rc = -20 - static_cast<int>(i);
    }
    io.hc(kAhit, s.ahit);
    io.hc(kIe, s.ie);
    return rc;
}

// After a wake: is the storage gone? back: the answer of unpark(). link: the controller's status, all ones where nobody can read it. Looked at
// after every sleep, also when the link was not parked: the main rail may have sunk under it all the same.
constexpr bool lost(int back, uint32_t link) { return back < 0 || (link & kLinkUp) != kLinkUp; }

} // namespace opd2515_ufs_park_proto
