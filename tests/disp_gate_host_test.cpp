// SPDX-License-Identifier: BSD-2-Clause-Patent
// Opd2515DispGate.h: nobody is inside when the display's power goes, however the threads fall. The power is a plain flag here; what may
// happen follows from the hardware (an access without power never ends), not from the gate.
#include "Opd2515DispGate.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

using namespace opd2515_dispgate;

#define CHECK(x) do { if (!(x)) { std::printf("disp_gate_host_test: line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

static void oneAfterTheOther() {
    Gate g = {};
    {
        Use a(g);
        CHECK(a.ok && !isEmpty(g));
        Use inner(g);                                   // the undo of direct scanout runs inside a flip
        CHECK(inner.ok);
        close(g);
        CHECK(!isEmpty(g));                             // both are still inside: the power stays
        Use late(g);
        CHECK(!late.ok);
    }
    CHECK(isEmpty(g) && isClosed(g));
    open(g);
    Use b(g);
    CHECK(b.ok);
}

static void manyAtOnce() {
    Gate g = {};
    std::atomic<bool> power{true}, stop{false};
    std::atomic<unsigned> hangs{0}, accesses{0}, kept{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t)
        threads.emplace_back([&] {
            while (!stop) {
                Use u(g);
                if (!u.ok) { ++kept; continue; }
                for (int i = 0; i < 8; ++i) if (!power) ++hangs;
                ++accesses;
            }
        });
    // 3000 rounds take a few milliseconds. On a busy machine they can be over before a thread runs, so they go on until enough was tried.
    unsigned offs = 0;
    while (offs < 3000 || (accesses < 5000 && offs < 3000000)) {
        close(g);
        while (!isEmpty(g)) std::this_thread::yield();
        power = false;
        ++offs;
        std::this_thread::yield();
        power = true;
        open(g);
        std::this_thread::yield();
    }
    stop = true;
    for (auto &t : threads) t.join();
    CHECK(hangs == 0 && accesses >= 5000);
}

int main() {
    oneAfterTheOther();
    manyAtOnce();
    std::printf("disp_gate_host_test: all passed\n");
}
