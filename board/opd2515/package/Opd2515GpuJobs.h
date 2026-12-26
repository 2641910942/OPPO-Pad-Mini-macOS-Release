/*
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * What was handed to the GPU and is not done yet, and what happens to it when the GPU hangs. The part that needs no kernel, shared
 * by the driver (Opd2515GpuProbe.cpp) and the host test (tests/gpu_jobs_host_test.cpp).
 *
 * All programs share one ring, and the jobs run in the order they were handed over. After a hang the GPU is switched off and on, which
 * empties the ring. Until now everything that had been in it counted as done: a program that had only been waiting behind the one that
 * hung lost its pictures and computations too, and was not even told. Now each job is written down when it goes onto the ring, and after
 * the restart:
 *   - the job the GPU stood in, the first one not done, is given up, and with it the other jobs of the same program: they may be as bad,
 *     and everybody would wait for each of them;
 *   - the jobs of all others are handed over again, in their old order and with their old fence numbers, so nobody has to know;
 *   - of a program that has quit meanwhile only the fence numbers come back;
 *   - a program that hangs the GPU three times, each time within a minute of the last, gets no more of it. The compositor always does.
 * When the first job that runs again does not get through either, the fault is not in the jobs: then everything counts as done, as before.
 *
 * Learnt from the OnePlus Pad 2 Pro port, github.com/yzddmr6/onepluspad-2pro-macos, commits 0af88f3fd and 98b313985 (MIT): only the
 * program that hung loses its jobs, and three hangs are enough. The code is our own; theirs keeps the jobs in a scheduler in front of the
 * ring, ours writes down what is on it.
 */
#ifndef OPD2515_GPU_JOBS_H
#define OPD2515_GPU_JOBS_H

#include <stdint.h>

namespace opd2515_gpu_jobs {

constexpr uint32_t kJobs = 256u, kIbs = 2048u;      // powers of two; the ring holds at most 210 jobs or 1916 command buffers
constexpr uint32_t kNobody = 0xffffffffu;           // a job of the driver itself

struct Ib { uint64_t at; uint32_t dwords, unused; };
struct Job {
    uint64_t tables;                // of the program's address space, to know it again
    uint32_t fence, space;
    uint32_t first, ibs;            // in Journal::ibs, wrapping
};
struct Journal {                    // 38 KiB, made when the service starts; everything here under the lock of the ring
    Job jobs[kJobs];
    Ib ibs[kIbs];
    uint32_t head, count, ibHead, ibCount;
    uint32_t missed;                // jobs there was no room for: they cannot run again
};

inline bool passed(uint32_t done, uint32_t fence) { return static_cast<int32_t>(done - fence) >= 0; }

inline void forget(Journal &j, uint32_t done) {
    while (j.count != 0u && passed(done, j.jobs[j.head].fence)) {
        j.ibHead = (j.ibHead + j.jobs[j.head].ibs) & (kIbs - 1u);
        j.ibCount = j.ibCount - j.jobs[j.head].ibs;
        j.head = (j.head + 1u) & (kJobs - 1u);
        j.count = j.count - 1u;
    }
}

inline bool note(Journal &j, uint32_t done, uint32_t fence, uint32_t space, uint64_t tables, const uint64_t *ib, const uint32_t *dwords, uint32_t n) {
    forget(j, done);
    if (j.count == kJobs || j.ibCount + n > kIbs) {
        j.missed = j.missed + 1u;
        return false;
    }
    const uint32_t first = (j.ibHead + j.ibCount) & (kIbs - 1u);
    for (uint32_t i = 0; i < n; ++i) j.ibs[(first + i) & (kIbs - 1u)] = { ib[i], dwords[i], 0u };
    j.jobs[(j.head + j.count) & (kJobs - 1u)] = { tables, fence, space, first, n };
    j.count = j.count + 1u;
    j.ibCount = j.ibCount + n;
    return true;
}

// The program behind this address space has quit: its jobs may never run again, also not in the next space that gets the number.
inline void quit(Journal &j, uint32_t space) {
    for (uint32_t i = 0; i < j.count; ++i) {
        Job &job = j.jobs[(j.head + i) & (kJobs - 1u)];
        if (job.space == space) job.space = kNobody;
    }
}

inline const Job *find(const Journal &j, uint32_t fence) {
    for (uint32_t i = 0; i < j.count; ++i) {
        const Job &job = j.jobs[(j.head + i) & (kJobs - 1u)];
        if (job.fence == fence) return &job;
    }
    return nullptr;
}

// ---- after a hang ----
struct Plan {
    bool again;                     // false: everything counts as done
    uint32_t hung, last;            // the fence the GPU stood in front of, and the last one handed over
    uint32_t space;                 // whose job that was, kNobody: the driver's own, one of a program that has quit, or not written down
    uint64_t tables;                // of that space: the number alone may belong to another program by now
    uint32_t lost, repeated;        // jobs
    uint32_t words;                 // of the ring
};
constexpr uint32_t jobWords(uint32_t ibs) { return 16u + 4u * ibs + 45u; }
constexpr uint32_t kFenceWords = 13u;

// The job behind this fence if it is to run again; nullptr: only its number goes onto the ring. That is also what a fence without a job
// in the journal gets, as the driver's own have none: a program's job that could not be written down would be lost alone, not take all
// others with it. It should not happen: the smallest job takes 39 of the ring's 8192 words and one with 128 command buffers 547, so the
// ring is full before the journal is. (Not counted: the few words the command processor has read ahead of the job it stands in, whose
// room is free again.) `missed` tells.
inline const Job *repeats(const Journal &j, const Plan &p, uint32_t fence) {
    const Job *const job = fence == p.hung ? nullptr : find(j, fence);
    if (job == nullptr || job->space == kNobody) return nullptr;
    return job->space == p.space && job->tables == p.tables ? nullptr : job;
}

// retired, issued: the last fence that came back and the last one handed over, issued being the later one.
// restarted: began() of the last restart's plan, 0 = none: did anything that was handed over again get through since?
// room: words of the empty ring.
inline Plan plan(const Journal *j, uint32_t retired, uint32_t issued, uint32_t restarted, uint32_t room) {
    Plan p = { false, retired + 1u, issued, kNobody, 0u, issued - retired, 0u, 0u };
    const Job *const guilty = j != nullptr ? find(*j, p.hung) : nullptr;
    if (guilty != nullptr) {
        p.space = guilty->space;
        p.tables = guilty->tables;
    }
    if (j == nullptr || (restarted != 0u && retired == restarted) || issued - retired > kJobs) return p;
    for (uint32_t f = p.hung + 1u; f != issued + 1u; ++f) {
        const Job *const job = repeats(*j, p, f);
        p.words += job != nullptr ? jobWords(job->ibs) : kFenceWords;
        p.repeated += job != nullptr ? 1u : 0u;
    }
    p.again = p.words <= room;
    if (p.again) p.lost -= p.repeated;
    else p.repeated = 0u;
    return p;
}

// For the next hang's plan. 0 when nothing was handed over again: what hangs next is a new job, judged on its own.
inline uint32_t began(const Plan &p) { return p.again && p.last != p.hung ? p.hung : 0u; }

// After the restart, whose own first fence was p.hung. ring.job(job, journal) and ring.fence(number), in the old order.
template <class Ring>
void replay(const Journal &j, const Plan &p, Ring &ring) {
    if (!p.again) return;
    for (uint32_t f = p.hung + 1u; f != p.last + 1u; ++f) {
        const Job *const job = repeats(j, p, f);
        if (job != nullptr) ring.job(*job, j);
        else ring.fence(f);
    }
}

// ---- who hangs it again and again ----
constexpr uint32_t kMostHangs = 3u;
constexpr uint64_t kMemoryNs = 60000000000ULL;
struct Strikes { uint32_t inARow, all; uint64_t lastNs; };
inline void strike(Strikes &s, uint64_t nowNs) {
    s.inARow = s.inARow != 0u && nowNs - s.lastNs <= kMemoryNs ? s.inARow + 1u : 1u;
    s.all = s.all + 1u;
    s.lastNs = nowNs;
}
inline bool refused(const Strikes &s, bool compositor) { return !compositor && s.inARow >= kMostHangs; }

// ---- is it a hang? ----
// No fence and no step in the ring for limitMs (0 = never).
struct Watch {
    uint32_t fence, rptr;
    uint64_t sinceMs;               // 0: nothing is on its way
};
inline bool stuck(Watch &w, uint32_t issued, uint32_t retired, uint32_t rptr, uint64_t nowMs, uint32_t limitMs) {
    if (issued == retired || retired != w.fence || rptr != w.rptr || w.sinceMs == 0ULL) {
        w.fence = retired;
        w.rptr = rptr;
        w.sinceMs = issued == retired ? 0ULL : nowMs;
        return false;
    }
    return limitMs != 0u && nowMs - w.sinceMs >= limitMs;
}

}  // namespace opd2515_gpu_jobs

#endif  // OPD2515_GPU_JOBS_H
