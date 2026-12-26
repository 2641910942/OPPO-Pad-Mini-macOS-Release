// SPDX-License-Identifier: BSD-2-Clause-Patent
// Who may touch the display's registers. A load or store there while its power domains are off never ends, so every path that may run while the
// tablet goes to sleep enters this gate first. Either it finds the gate shut and keeps out, or the side that takes the power away finds it
// inside and waits. No lock: the vertical blanking interrupt comes through here too. Compiled by the driver and by tests/disp_gate_host_test.cpp.
#pragma once
#include <stdint.h>

namespace opd2515_dispgate {

struct Gate {
    volatile uint32_t closed, users;
};

inline bool isClosed(const Gate &g) { return __atomic_load_n(&g.closed, __ATOMIC_SEQ_CST) != 0u; }
inline bool isEmpty(const Gate &g) { return __atomic_load_n(&g.users, __ATOMIC_SEQ_CST) == 0u; }
inline void close(Gate &g) { __atomic_store_n(&g.closed, 1u, __ATOMIC_SEQ_CST); }   // the power may go once isEmpty()
inline void open(Gate &g) { __atomic_store_n(&g.closed, 0u, __ATOMIC_SEQ_CST); }

// Around the accesses: from "is it there?" to the last one.
struct Use {
    Gate &gate;
    bool ok;
    explicit Use(Gate &g) : gate(g), ok(false) {
        __atomic_fetch_add(&gate.users, 1u, __ATOMIC_SEQ_CST);   // counted before it looks: the other side closes first and counts then
        ok = !isClosed(gate);
    }
    ~Use() { __atomic_fetch_sub(&gate.users, 1u, __ATOMIC_SEQ_CST); }
    Use(const Use &) = delete;
    Use &operator=(const Use &) = delete;
};

}  // namespace opd2515_dispgate
