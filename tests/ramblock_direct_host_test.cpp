// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test (ASan+UBSan) of NativeRamBlock's direct requests, the ones without a copy included. RAMBLOCK_DIRECT is cut out of the very source that
// build-opd2515-drivers.py compiles (tests/test_ramblock_direct.py); the store below it is a flat medium, and the reference is an array of bytes.
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <vector>
#include "DirectDisk.h"
#include "Opd2515DiskWorkers.h"

using IOReturn = int;
enum { kIOReturnSuccess = 0, kIOReturnIOError = 5, kIODirectionIn = 1, kIODirectionOut = 2, THREAD_UNINT = 0, kIOMemoryMapperNone = 0 };
using IOByteCount = uint64_t; using addr64_t = uint64_t; using IOLock = int; using IORWLock = int;
static void IOLockLock(IOLock *l) { assert(++*l == 1); }
static void IOLockUnlock(IOLock *l) { assert(--*l == 0); }
static void IORWLockRead(IORWLock *l) { ++*l; }
static void IORWLockUnlock(IORWLock *l) { assert(--*l >= 0); }
#define RAMBLOCK_HAS(fn) ((fn) != nullptr)
static uint64_t mach_absolute_time() { return 0; }

// The memory of a request: pages of 4 KB anywhere, beginning `skew` bytes into the first one. `seen` counts the bytes that were copied.
struct IOMemoryDescriptor {
    std::vector<uint8_t *> pages; uint64_t skew = 0, length = 0; int direction = 0; uint64_t copied = 0;
    uint8_t *at(uint64_t i) const { i += skew; return pages[i / 4096] + i % 4096; }
    int getDirection() const { return direction; }
    uint64_t readBytes(uint64_t a, void *p, uint64_t n) { assert(a + n <= length); copied += n; for (uint64_t i = 0; i < n; ++i) static_cast<uint8_t *>(p)[i] = *at(a + i); return n; }
    uint64_t writeBytes(uint64_t a, const void *p, uint64_t n) { assert(a + n <= length); copied += n; for (uint64_t i = 0; i < n; ++i) *at(a + i) = static_cast<const uint8_t *>(p)[i]; return n; }
    addr64_t getPhysicalSegment(uint64_t a, IOByteCount *run, int) const {
        if (a >= length) { *run = 0; return 0; }
        uint64_t n = 4096 - (a + skew) % 4096;
        while (a + n < length && at(a + n) == at(a) + n) n += 4096;      // neighbours in memory are one segment, as in the kernel
        *run = n < length - a ? n : length - a;
        return reinterpret_cast<addr64_t>(at(a));
    }
};

// The medium: what is on it, and what is only in its write cache.
static std::vector<uint8_t> gDisk, gDurable;
static unsigned gCommands, gFailAt = ~0u, gPageCommands, gForced;
static bool command(uint64_t rel, uint32_t blocks) { assert(blocks && (rel + blocks) * 4096 <= gDisk.size()); return gCommands++ != gFailAt; }
static void made_durable(uint64_t rel, uint32_t blocks) { memcpy(&gDurable[rel * 4096], &gDisk[rel * 4096], blocks * 4096ull); }
extern "C" {
volatile int opd2515_disk_zero_copy = 1;
volatile uint64_t opd2515_disk_zero_count[2];
volatile uint64_t native_data_persist_loaded, native_data_persist_errors, native_data_persist_writes, native_data_persist_syncs, native_data_persist_present;
volatile uint32_t native_data_persist_state;
struct NativeUfsStoreRun { uint64_t rel; uint32_t blocks; void *dst; };
int native_ufs_store_read(uint64_t rel, uint32_t n, void *d) { if (!command(rel, n)) return 0; memcpy(d, &gDisk[rel * 4096], n * 4096ull); return 1; }
int native_ufs_store_readv(const NativeUfsStoreRun *r, uint32_t n) { for (uint32_t k = 0; k < n; ++k) if (!native_ufs_store_read(r[k].rel, r[k].blocks, r[k].dst)) return 0; return 1; }
int native_ufs_store_write_cached(uint64_t rel, uint32_t n, const void *s) { if (!command(rel, n)) return 0; memcpy(&gDisk[rel * 4096], s, n * 4096ull); return 1; }
int native_ufs_store_write(uint64_t rel, uint32_t n, const void *s) { if (!native_ufs_store_write_cached(rel, n, s)) return 0; made_durable(rel, n); return 1; }
int native_ufs_store_sync(void) { gDurable = gDisk; return 1; }
int opd2515_store_pages(uint64_t rel, uint32_t n, const uint64_t *pages, int write, int fua) {
    if (!command(rel, n)) return 0;
    ++gPageCommands;
    for (uint32_t k = 0; k < n; ++k) {
        uint8_t *const p = reinterpret_cast<uint8_t *>(pages[k]);
        assert(pages[k] % 4096 == 0);
        if (write) memcpy(&gDisk[(rel + k) * 4096], p, 4096); else memcpy(p, &gDisk[(rel + k) * 4096], 4096);
    }
    if (write && fua) { ++gForced; made_durable(rel, n); }
    return 1;
}
}
RAMBLOCK_PAGES

struct NativeRamBlock {
    static constexpr uint32_t kStagePages = 256;
    static constexpr uint64_t kMaxTransferBytes = 4ull << 20;
RAMBLOCK_CONSTANTS
    RamSparseDisk sparse = {}; SeedDisk big; bool isBig = false; persist::Overlay overlay;
    bool directFailed = false, writeBack = false, unflushed = false;
    IOLock locks[2] = {}; IOLock *bitLock = &locks[0]; IORWLock rw = 0; IORWLock *flushRw = &rw;
    std::vector<std::vector<uint8_t>> stages{4, std::vector<uint8_t>(kStagePages * 4096ull)}; unsigned out = 0, ranges = 0;
    uint8_t *takeStage() { assert(out < 4); return stages[out++].data(); }
    uint8_t *tryTakeStage() { return out < 4 ? takeStage() : nullptr; }
    void giveStage(uint8_t *p) { assert(p && out); --out; }
    void takeRange(uint64_t, uint64_t) { ++ranges; }
    void giveRange(uint64_t, uint64_t) { --ranges; }
    void armFlush() {}
RAMBLOCK_STORE
    IOReturn directReadWrite(IOMemoryDescriptor *buffer, uint64_t offset, uint64_t bytes, uint64_t *actual, uint64_t *waited, uint64_t bufferOffset = 0);
};
RAMBLOCK_DIRECT

static uint32_t gSeed = 20261225u;
static uint32_t rnd(uint32_t n) { gSeed = gSeed * 1664525u + 1013904223u; return (gSeed >> 8) % n; }

int main() {
    constexpr uint64_t kPages = 36000;                      // two blocks of bitmap
    const uint8_t digest[32] = {7};
    constexpr uint64_t kArena = 1100;
    uint8_t *const arena = static_cast<uint8_t *>(aligned_alloc(4096, kArena * 4096));
    for (int round = 0; round < 8; ++round) {
        const bool isBig = round & 1, writeBack = round & 2, switchedOff = round & 4;
        opd2515_disk_zero_copy = !switchedOff;
        gDisk.assign(persist::windowBlocks(kPages) * 4096, 0xa5); gDurable = gDisk; gFailAt = ~0u; gForced = gPageCommands = 0;
        opd2515_disk_zero_count[0] = 0;
        opd2515_disk_zero_count[1] = 0;
        NativeRamBlock disk;
        std::vector<uint8_t> want(kPages * 4096), bits(persist::bitmapBlocks(kPages) * 4096), dirty(persist::bitmapBlocks(kPages)), scratch(persist::kBlock);
        std::vector<std::vector<uint8_t>> seed; std::vector<uint64_t> index; std::vector<uint8_t *> sorted, all(kPages);
        for (uint64_t i = 0; i < kPages; i += 1 + rnd(40)) { seed.emplace_back(4096, uint8_t(1 + rnd(255))); index.push_back(i); }
        for (size_t k = 0; k < seed.size(); ++k) { sorted.push_back(seed[k].data()); all[index[k]] = seed[k].data(); memcpy(&want[index[k] * 4096], seed[k].data(), 4096); }
        disk.isBig = isBig; disk.writeBack = writeBack;
        disk.big.bytes = kPages * 4096; disk.big.count = seed.size(); disk.big.index = index.data(); disk.big.page = sorted.data();
        disk.sparse = {all.data(), kPages * 4096, 0};
        if (writeBack) disk.overlay.dirty = dirty.data();
        NativeRamBlock::StoreOps store;
        assert(disk.overlay.open(store, kPages, digest, false, bits.data(), scratch.data(), true) == persist::Open::Fresh);
        for (int op = 0; op < 350; ++op) {
            const bool whole = rnd(4) != 0;
            const uint64_t most = rnd(12) == 0 ? 1024 : rnd(3) ? 20 : 300;
            uint64_t bytes = whole ? (1 + rnd(most)) * 4096 : (1 + rnd(most * 8)) * 512;
            // Near each other, so that requests meet changed and unchanged pages; at the border between the two blocks of the bitmap, too.
            uint64_t offset = (rnd(2) ? 32768 - 600 : 0) * 4096ull + (whole ? rnd(1200) * 4096ull : rnd(9600) * 512ull);
            IOMemoryDescriptor io; io.length = bytes; io.direction = rnd(2) ? kIODirectionOut : kIODirectionIn; io.skew = rnd(5) == 0 ? 512 * (1 + rnd(7)) : 0;
            const uint64_t need = (io.skew + bytes + 4095) / 4096, start = rnd(uint32_t(kArena - need + 1));
            for (uint64_t k = 0; k < need; ++k) io.pages.push_back(arena + (start + k) * 4096);
            if (rnd(2)) for (uint64_t k = need; k > 1; --k) std::swap(io.pages[k - 1], io.pages[rnd(uint32_t(k))]);
            const bool out = io.direction == kIODirectionOut, direct = !switchedOff && offset % 4096 == 0 && bytes % 4096 == 0 && io.skew == 0;
            for (uint64_t i = 0; i < kArena * 4096; i += 4096) memset(arena + i, int(0x40 + rnd(100)), 4096);
            std::vector<uint8_t> before(arena, arena + kArena * 4096), data(bytes);
            if (out) for (uint64_t i = 0; i < bytes; ++i) data[i] = *io.at(i);
            uint64_t changed = 0;
            for (uint64_t p = offset / 4096; p <= (offset + bytes - 1) / 4096; ++p) changed += disk.overlay.has(p);
            const uint64_t zero = opd2515_disk_zero_count[0];
            uint64_t actual = 0, waited = 0;
            assert(disk.directReadWrite(&io, offset, bytes, &actual, &waited) == kIOReturnSuccess && actual == bytes);
            assert(disk.out == 0 && disk.ranges == 0 && disk.rw == 0 && (opd2515_disk_zero_count[0] != zero) == direct);
            // Without a copy only what is not in the store (the seed, zeros) is copied, and never the data of a write.
            if (direct) assert(io.copied == (out ? 0 : bytes - changed * 4096));
            if (out) memcpy(&want[offset], data.data(), bytes);
            else {
                for (uint64_t i = 0; i < bytes; ++i) { assert(*io.at(i) == want[offset + i]); *io.at(i) = before[size_t(io.at(i) - arena)]; }
            }
            assert(!memcmp(arena, before.data(), before.size()));       // nothing beside the request; a write does not change its own data
            if (out && !writeBack)      // write through: on the medium when it returns, the bitmap too
                for (uint64_t p = offset / 4096; p <= (offset + bytes - 1) / 4096; ++p) {
                    assert(gDurable[4096 + p / 8] >> (p % 8) & 1);
                    assert(!memcmp(&gDurable[persist::pageBlock(kPages, p) * 4096], &want[p * 4096], 4096));
                }
            if (writeBack && rnd(50) == 0) { store.cached = true; assert(disk.overlay.flush(store)); }
        }
        if (writeBack) { store.cached = true; assert(disk.overlay.flush(store)); }
        assert(switchedOff ? gPageCommands == 0 : gPageCommands > 100u && opd2515_disk_zero_count[1] > 20u);
        assert(gForced == 0 ? writeBack || switchedOff : !writeBack);
        // After a power cut: the bitmap on the medium finds every page, and nothing of the seed has changed.
        for (uint64_t p = 0; p < kPages; ++p) {
            const bool there = gDurable[4096 + p / 8] >> (p % 8) & 1;
            assert(there == disk.overlay.has(p));
            static const uint8_t none[4096] = {};
            assert(!memcmp(there ? &gDurable[persist::pageBlock(kPages, p) * 4096] : all[p] ? all[p] : none, &want[p * 4096], 4096));
        }
        // Virtual GPT mixed read: non-zero bufferOffset must bypass zero-copy and copy into [bufferOffset, bufferOffset + bytes).
        {
            const uint64_t prefix = 4096, segBytes = 4 * 4096, off = 0;
            IOMemoryDescriptor io;
            io.length = prefix + segBytes;
            io.direction = kIODirectionIn;
            for (uint64_t k = 0; k < 5; ++k) io.pages.push_back(arena + k * 4096);
            memset(arena, 0xCC, 5 * 4096);
            const uint64_t zeroBefore = opd2515_disk_zero_count[0];
            uint64_t actual = 0, waited = 0;
            assert(disk.directReadWrite(&io, off, segBytes, &actual, &waited, prefix) == kIOReturnSuccess && actual == segBytes);
            assert(opd2515_disk_zero_count[0] == zeroBefore);
            for (uint64_t i = 0; i < prefix; ++i) assert(*io.at(i) == 0xCC);
            for (uint64_t i = 0; i < segBytes; ++i) assert(*io.at(prefix + i) == want[off + i]);
        }
        // A command that fails: the request is an error; after a failed write nothing is written any more.
        for (int out = 0; out < 2; ++out) {
            IOMemoryDescriptor io; io.length = 32 * 4096; io.direction = out ? kIODirectionOut : kIODirectionIn;
            for (uint64_t k = 0; k < 32; ++k) io.pages.push_back(arena + k * 4096);
            uint64_t actual = 0, waited = 0;
            disk.directReadWrite(&io, 0, io.length, &actual, &waited);
            io.direction = out ? kIODirectionOut : kIODirectionIn;
            if (!out) { IOMemoryDescriptor w = io; w.direction = kIODirectionOut; assert(disk.directReadWrite(&w, 0, w.length, &actual, &waited) == kIOReturnSuccess); }
            gFailAt = gCommands;
            assert(disk.directReadWrite(&io, 0, io.length, &actual, &waited) == kIOReturnIOError && actual == 0 && disk.directFailed == bool(out));
            gFailAt = ~0u;
            const unsigned sent = gCommands;
            if (out) assert(disk.directReadWrite(&io, 0, io.length, &actual, &waited) == kIOReturnIOError && gCommands == sent);
            assert(disk.out == 0 && disk.ranges == 0 && disk.rw == 0);
        }
    }
    free(arena);
    puts("ramblock_direct_host_test: PASS");
    return 0;
}
