// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifndef XNU_TARGET_OS_OSX
#define XNU_TARGET_OS_OSX 1
#endif
#include "../board/opd2515/package/Opd2515KeyStoreConfig.h"
#include "../board/opd2515/package/Opd2515KeyStoreState.h"

// 26C5035r Lock Screen: aks_get_configuration(device_keybag_handle), 32 KiB OOL.
constexpr uint64_t device = static_cast<uint64_t>(-3);
constexpr uint32_t capacity = 32768;
constexpr opd2515_aks::ConfigErrors errors{
    int32_t(0xe00002c2), int32_t(0xe00002c7), int32_t(0xe00002db),
    int32_t(0xe00002c8), int32_t(0xe00002bd), int32_t(0xe00002c1)};
constexpr uint8_t guard = 0xa5;

// Who calls selector 30. The entitlement sets are what the signed 26C5035r-era binaries carry
// (`codesign -d --entitlements`), cut down to the keystore/admin rights; no other right matters here.
struct MockCaller {
    bool root = false;
    std::vector<std::string> rights;
    mutable unsigned asks = 0;
    bool isAdministrator() const { ++asks; return root; }
    bool isTrue(const char *name) const {
        ++asks;
        return std::find(rights.begin(), rights.end(), std::string(name)) != rights.end();
    }
};
// /usr/sbin/sysadminctl, run by an admin user without sudo (-screenLock ... -password ...).
[[maybe_unused]] static MockCaller sysadminctlCaller() {
    return {false, {"com.apple.authorization.extract-password", "com.apple.private.admin.writeconfig"}};
}
// /System/Library/ExtensionKit/Extensions/LockScreen.appex (System Settings > Lock Screen).
[[maybe_unused]] static MockCaller lockScreenCaller() {
    return {false, {"com.apple.authorization.extract-password", "com.apple.private.CoreAuthentication.SPI",
                    "com.apple.private.LocalAuthentication.ExtractCredential", "com.apple.private.admin.writeconfig"}};
}
// loginwindow: holds AppleKeyStore's own right for aks_set_configuration.
[[maybe_unused]] static MockCaller loginwindowCaller() {
    return {false, {"com.apple.keystore.config.set", "com.apple.keystore.console", "com.apple.keystore.device"}};
}
// `sudo` anything: root without any entitlement.
[[maybe_unused]] static MockCaller rootCaller() { return {true, {}}; }
// A normal user's program, or a sandboxed app: no right at all.
[[maybe_unused]] static MockCaller plainCaller() { return {false, {}}; }
// keybagd and coreauthd talk to AppleKeyStore but may not set the device configuration; keybagd's
// config.set.user_uuid must not count as config.set.
[[maybe_unused]] static MockCaller keybagdCaller() {
    return {false, {"com.apple.keystore.config.bind_kek_to_kb", "com.apple.keystore.config.set.user_uuid",
                    "com.apple.keystore.device", "com.apple.keystore.device.verify"}};
}
[[maybe_unused]] static MockCaller sandboxedCaller() {
    return {false, {"com.apple.security.app-sandbox", "com.apple.security.network.client",
                    "com.apple.keystore.config", "com.apple.private.admin", "com.apple.private.admin.writeconfig.x"}};
}

struct Descriptor {
    std::array<uint8_t, capacity + 2> bytes;
    uint32_t length = capacity;
    int32_t prepareError = 0, completeError = 0;
    size_t writeLimit = capacity;
    unsigned prepares = 0, writes = 0, completes = 0;

    Descriptor() { bytes.fill(guard); }
    uint64_t getLength() const { return length; }
    int32_t prepare() {
        assert(prepares == 0 && writes == 0 && completes == 0);
        ++prepares;
        return prepareError;
    }
    size_t writeBytes(size_t offset, const void *data, size_t n) {
        assert(prepares == 1 && !prepareError && writes == 0 && completes == 0);
        assert(offset == 0 && n <= length);
        ++writes;
        const size_t written = std::min(n, writeLimit);
        std::memcpy(bytes.data() + 1, data, written);
        return written;
    }
    int32_t complete() {
        assert(prepares == 1 && writes == 1 && completes == 0);
        ++completes;
        return completeError;
    }
    void check(unsigned prepared, unsigned written, size_t used) const {
        assert(prepares == prepared && writes == written && completes == written);
        assert(bytes.front() == guard);
        assert(std::all_of(bytes.begin() + 1 + used, bytes.end(), [](uint8_t b) { return b == guard; }));
    }
};

struct Request {
    const uint64_t *scalarInput = &device;
    uint32_t scalarInputCount = 1, scalarOutputCount = 0;
    uint32_t structureInputSize = 0;
    Descriptor *structureInputDescriptor = nullptr;
    void *structureOutput = nullptr;
    uint32_t structureOutputSize = 0;
    Descriptor *structureOutputDescriptor = nullptr;
    uint32_t structureOutputDescriptorSize = 0;
    MockCaller caller = sysadminctlCaller();

    Request() = default;
    explicit Request(Descriptor &d) : structureOutputDescriptor(&d), structureOutputDescriptorSize(capacity) {}
    int32_t query(const opd2515_aks::ConfigState &state) {
        return opd2515_aks::getConfiguration(*this, state, errors);
    }
    template <typename Reader>
    int32_t update(opd2515_aks::ConfigState &state, Reader &reader) {
        return opd2515_aks::setConfiguration(*this, state, errors, caller, reader);
    }
};

struct MockUserReader {
    const uint8_t *mappedBytes = nullptr;
    uint64_t mappedAddr = 0x100000ULL;
    size_t mappedLen = 0;
    bool failAlloc = false;
    int32_t copyError = 0;
    size_t partialCopyBytes = 0;
    unsigned allocs = 0, frees = 0, copies = 0;
    bool allFreedBuffersZeroed = true;

    uint8_t *alloc(uint32_t len) {
        ++allocs;
        if (failAlloc) return nullptr;
        uint8_t *p = new uint8_t[len];
        std::memset(p, 0x5a, len);
        return p;
    }
    void free(uint8_t *p, uint32_t len) {
        ++frees;
        for (uint32_t i = 0; i < len; ++i) {
            if (p[i] != 0) allFreedBuffersZeroed = false;
        }
        delete[] p;
    }
    int32_t copyIn(uint64_t userAddr, uint8_t *dst, uint32_t len) {
        ++copies;
        if (copyError != 0) {
            const size_t n = std::min<size_t>(partialCopyBytes, len);
            if (n > 0 && mappedBytes) std::memcpy(dst, mappedBytes, n);
            return copyError;
        }
        if (!mappedBytes || userAddr != mappedAddr || len > mappedLen) return 14; // EFAULT
        std::memcpy(dst, mappedBytes, len);
        return 0;
    }
};

#if XNU_TARGET_OS_OSX
// Independent fixture for the cf (gracePeriodSet) and gp (GracePeriod) keys
// from 26C5035r AppleKeyStore and UniXNU/AppleKeyStoreState#4.
constexpr uint8_t expectedZero[] = {
    0x31, 0x12, 0x30, 7, 12, 2, 0x63, 0x66, 2, 1, 1,
                0x30, 7, 12, 2, 0x67, 0x70, 2, 1, 0,
};
constexpr uint32_t nZero = sizeof(expectedZero);

// Strict canonical ASN.1 DER decoder for cf + gp responses (1..4 byte non-negative gp).
using View = std::string_view;
static bool take(View &src, unsigned tag, View &body) {
    if (src.size() < 2 || uint8_t(src[0]) != tag) return false;
    const size_t len = uint8_t(src[1]);
    if (len >= 128 || len > src.size() - 2) return false;
    body = src.substr(2, len);
    src.remove_prefix(2 + len);
    return true;
}

static bool decodeConfig(const uint8_t *data, size_t len, uint32_t &flagsOut, uint32_t &gpOut) {
    View input(reinterpret_cast<const char *>(data), len), entries;
    if (!take(input, 0x31, entries) || !input.empty()) return false;
    bool gotFlags = false, gotGp = false;
    uint32_t flags = 0, gp = 0;
    while (!entries.empty()) {
        View entry, key, value;
        if (!take(entries, 0x30, entry) || !take(entry, 0x0c, key) ||
            !take(entry, 0x02, value) || !entry.empty() || value.empty() || value.size() > 4) {
            return false;
        }
        if (uint8_t(value[0]) & 0x80u) return false;
        if (value.size() > 1 && uint8_t(value[0]) == 0 && (uint8_t(value[1]) & 0x80u) == 0) return false;
        uint32_t parsed = 0;
        for (char c : value) parsed = (parsed << 8) | uint8_t(c);
        if (key == "cf" && !gotFlags) {
            flags = parsed;
            gotFlags = true;
        } else if (key == "gp" && gotFlags && !gotGp) {
            gp = parsed;
            gotGp = true;
        } else {
            return false;
        }
    }
    if (!gotFlags || !gotGp) return false;
    flagsOut = flags;
    gpOut = gp;
    return true;
}

static bool validConfigZero(const uint8_t *data, size_t len) {
    uint32_t flags = 0, gp = 0;
    return decodeConfig(data, len, flags, gp) && flags == 1 && gp == 0;
}

static void appendDerLen(std::vector<uint8_t> &out, size_t len) {
    if (len < 0x80u) {
        out.push_back(static_cast<uint8_t>(len));
    } else if (len < 0x100u) {
        out.push_back(0x81u);
        out.push_back(static_cast<uint8_t>(len));
    } else {
        out.push_back(0x82u);
        out.push_back(static_cast<uint8_t>(len >> 8));
        out.push_back(static_cast<uint8_t>(len & 0xffu));
    }
}

static std::vector<uint8_t> makeTlv(uint8_t tag, const std::vector<uint8_t> &body) {
    std::vector<uint8_t> out;
    out.push_back(tag);
    appendDerLen(out, body.size());
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

static std::vector<uint8_t> makeEntry(std::string_view key, uint8_t valTag, const std::vector<uint8_t> &valBody) {
    std::vector<uint8_t> body;
    auto k = makeTlv(0x0cu, std::vector<uint8_t>(key.begin(), key.end()));
    auto v = makeTlv(valTag, valBody);
    body.insert(body.end(), k.begin(), k.end());
    body.insert(body.end(), v.begin(), v.end());
    return makeTlv(0x30u, body);
}

static std::vector<uint8_t> makeSet(const std::vector<std::vector<uint8_t>> &entries) {
    std::vector<uint8_t> body;
    for (const auto &e : entries) body.insert(body.end(), e.begin(), e.end());
    return makeTlv(0x31u, body);
}

static int32_t callSet(opd2515_aks::ConfigState &state, const std::vector<uint8_t> &der,
                       uint64_t handle = device, MockUserReader *customReader = nullptr,
                       const MockCaller *caller = nullptr) {
    MockUserReader local;
    MockUserReader &reader = customReader ? *customReader : local;
    reader.mappedBytes = der.empty() ? nullptr : der.data();
    reader.mappedLen = der.size();
    const uint64_t scalars[3] = {handle, reader.mappedAddr, der.size()};
    Request req;
    if (caller) req.caller = *caller;
    req.scalarInput = scalars;
    req.scalarInputCount = 3;
    const int32_t rc = req.update(state, reader);
    if (!customReader) {
        assert(reader.allocs == reader.frees);
        assert(reader.allFreedBuffersZeroed);
    }
    return rc;
}

static void checkOutput(const uint8_t *data, uint32_t size, const uint8_t *want, uint32_t wantSize, uint32_t wantGp) {
    uint32_t flags = 0, gp = 0;
    assert(size == wantSize);
    assert(decodeConfig(data, size, flags, gp) && flags == 1 && gp == wantGp);
    assert(std::memcmp(data, want, wantSize) == 0);
}

static void testDecoder() {
    assert(validConfigZero(expectedZero, nZero));
    for (size_t len = 0; len < nZero; ++len) assert(!validConfigZero(expectedZero, len));
    uint8_t bad[nZero + 9] = {};
    std::memcpy(bad, expectedZero, nZero);
    bad[1] = 0;
    assert(!validConfigZero(bad, 2)); // Empty SET
    bad[1] = 9;
    assert(!validConfigZero(bad, 11)); // Missing gp
    bad[1] = 18;
    bad[17] = 4;
    assert(!validConfigZero(bad, nZero)); // OCTET STRING
    bad[17] = 2;
    bad[1] += 9;
    std::memcpy(bad + nZero, expectedZero + 11, 9);
    assert(!validConfigZero(bad, sizeof(bad))); // Duplicate gp
}

static void testOutputs(const opd2515_aks::ConfigState &state, uint64_t handle, uint32_t size,
                        const uint8_t *want, uint32_t wantSize, uint32_t wantGp) {
    Descriptor d;
    d.length = size;
    Request request(d);
    request.scalarInput = &handle;
    request.structureOutputDescriptorSize = size;
    std::array<uint8_t, 28> buffer;
    buffer.fill(guard);
    request.structureOutput = buffer.data() + 1;
    request.structureOutputSize = wantSize + 1; // Never fall back to inline when a descriptor exists.
    const bool fits = size >= wantSize;
    assert(request.query(state) == (fits ? 0 : errors.noSpace));
    d.check(fits, fits, fits ? wantSize : 0);
    if (fits) checkOutput(d.bytes.data() + 1, request.structureOutputDescriptorSize, want, wantSize, wantGp);
    assert(request.structureOutputSize == wantSize + 1);
    assert(std::all_of(buffer.begin(), buffer.end(), [](uint8_t b) { return b == guard; }));

    request.structureOutputDescriptor = nullptr;
    request.structureOutputDescriptorSize = 0;
    request.structureOutputSize = std::min(size, wantSize + 1);
    assert(request.query(state) == (fits ? 0 : errors.noSpace));
    assert(request.structureOutputDescriptorSize == 0 && buffer.front() == guard);
    if (fits) checkOutput(buffer.data() + 1, request.structureOutputSize, want, wantSize, wantGp);
    assert(std::all_of(buffer.begin() + 1 + (fits ? wantSize : 0), buffer.end(), [](uint8_t b) { return b == guard; }));
}

static void testGetRejections(const opd2515_aks::ConfigState &state) {
    Descriptor d;
    Request r(d);
    for (uint32_t count : {0u, 2u, UINT32_MAX}) {
        r.scalarInputCount = count;
        assert(r.query(state) == errors.badArgument);
    }
    r.scalarInputCount = 1;
    r.scalarInput = nullptr;
    assert(r.query(state) == errors.badArgument);
    r.scalarInput = &device;
    r.scalarOutputCount = 1;
    assert(r.query(state) == errors.badArgument);
    r.scalarOutputCount = 0;
    r.structureInputSize = 1;
    assert(r.query(state) == errors.badArgument);
    r.structureInputSize = 0;
    r.structureInputDescriptor = &d;
    assert(r.query(state) == errors.badArgument);
    r.structureInputDescriptor = nullptr;
    for (int32_t handle : {INT32_MIN, -501, -7, -6, -5, -4, -2, -1, 0, 1, INT32_MAX}) {
        const uint64_t scalar = static_cast<uint32_t>(handle);
        r.scalarInput = &scalar;
        assert(r.query(state) == errors.unsupported);
    }
    r.scalarInput = &device;
    assert(r.structureOutputDescriptorSize == capacity);
    r.structureOutputDescriptorSize = nZero - 1;
    assert(r.query(state) == errors.noSpace);
    r.structureOutputDescriptorSize = capacity;
    d.length = nZero - 1;
    assert(r.query(state) == errors.noSpace);
    r.structureOutputDescriptor = nullptr;
    r.structureOutputSize = nZero;
    assert(r.query(state) == errors.noSpace);
    d.check(0, 0, 0);
}

static void testGetFailures(const opd2515_aks::ConfigState &state) {
    Descriptor failed;
    failed.prepareError = -42;
    Request r(failed);
    assert(r.query(state) == -42 && r.structureOutputDescriptorSize == capacity);
    failed.check(1, 0, 0);
    for (uint32_t limit : {0u, nZero - 1, nZero}) {
        for (int32_t completeError : {0, -43}) {
            Descriptor d;
            d.writeLimit = limit;
            d.completeError = completeError;
            Request request(d);
            const auto result = limit < nZero ? errors.vmError : completeError;
            assert(request.query(state) == result);
            assert(request.structureOutputDescriptorSize == (result ? capacity : nZero));
            d.check(1, 1, limit);
        }
    }
}

// Independent X.690 DER test vectors covering every canonical INTEGER width (1..4 bytes)
// and every Lock Screen preset (immediate, 5s, 1m, 5m, 15m, 1h, 4h, 8h, off/INT32_MAX).
static void testSetAndGetVectors() {
    struct Vector {
        uint32_t gp;
        std::vector<uint8_t> gpDer;
        std::vector<uint8_t> expectedOut;
    };
    const std::vector<Vector> vectors = {
        {0u, {0x00},
         {0x31, 0x12, 0x30, 7, 12, 2, 'c', 'f', 2, 1, 1, 0x30, 7, 12, 2, 'g', 'p', 2, 1, 0x00}},
        {5u, {0x05},
         {0x31, 0x12, 0x30, 7, 12, 2, 'c', 'f', 2, 1, 1, 0x30, 7, 12, 2, 'g', 'p', 2, 1, 0x05}},
        {60u, {0x3c},
         {0x31, 0x12, 0x30, 7, 12, 2, 'c', 'f', 2, 1, 1, 0x30, 7, 12, 2, 'g', 'p', 2, 1, 0x3c}},
        {127u, {0x7f},
         {0x31, 0x12, 0x30, 7, 12, 2, 'c', 'f', 2, 1, 1, 0x30, 7, 12, 2, 'g', 'p', 2, 1, 0x7f}},
        {128u, {0x00, 0x80},
         {0x31, 0x13, 0x30, 7, 12, 2, 'c', 'f', 2, 1, 1, 0x30, 8, 12, 2, 'g', 'p', 2, 2, 0x00, 0x80}},
        {255u, {0x00, 0xff},
         {0x31, 0x13, 0x30, 7, 12, 2, 'c', 'f', 2, 1, 1, 0x30, 8, 12, 2, 'g', 'p', 2, 2, 0x00, 0xff}},
        {256u, {0x01, 0x00},
         {0x31, 0x13, 0x30, 7, 12, 2, 'c', 'f', 2, 1, 1, 0x30, 8, 12, 2, 'g', 'p', 2, 2, 0x01, 0x00}},
        {300u, {0x01, 0x2c},
         {0x31, 0x13, 0x30, 7, 12, 2, 'c', 'f', 2, 1, 1, 0x30, 8, 12, 2, 'g', 'p', 2, 2, 0x01, 0x2c}},
        {900u, {0x03, 0x84},
         {0x31, 0x13, 0x30, 7, 12, 2, 'c', 'f', 2, 1, 1, 0x30, 8, 12, 2, 'g', 'p', 2, 2, 0x03, 0x84}},
        {3600u, {0x0e, 0x10},
         {0x31, 0x13, 0x30, 7, 12, 2, 'c', 'f', 2, 1, 1, 0x30, 8, 12, 2, 'g', 'p', 2, 2, 0x0e, 0x10}},
        {14400u, {0x38, 0x40},
         {0x31, 0x13, 0x30, 7, 12, 2, 'c', 'f', 2, 1, 1, 0x30, 8, 12, 2, 'g', 'p', 2, 2, 0x38, 0x40}},
        {28800u, {0x70, 0x80},
         {0x31, 0x13, 0x30, 7, 12, 2, 'c', 'f', 2, 1, 1, 0x30, 8, 12, 2, 'g', 'p', 2, 2, 0x70, 0x80}},
        {32767u, {0x7f, 0xff},
         {0x31, 0x13, 0x30, 7, 12, 2, 'c', 'f', 2, 1, 1, 0x30, 8, 12, 2, 'g', 'p', 2, 2, 0x7f, 0xff}},
        {32768u, {0x00, 0x80, 0x00},
         {0x31, 0x14, 0x30, 7, 12, 2, 'c', 'f', 2, 1, 1, 0x30, 9, 12, 2, 'g', 'p', 2, 3, 0x00, 0x80, 0x00}},
        {8388607u, {0x7f, 0xff, 0xff},
         {0x31, 0x14, 0x30, 7, 12, 2, 'c', 'f', 2, 1, 1, 0x30, 9, 12, 2, 'g', 'p', 2, 3, 0x7f, 0xff, 0xff}},
        {8388608u, {0x00, 0x80, 0x00, 0x00},
         {0x31, 0x15, 0x30, 7, 12, 2, 'c', 'f', 2, 1, 1, 0x30, 10, 12, 2, 'g', 'p', 2, 4, 0x00, 0x80, 0x00, 0x00}},
        {0x7fffffffu, {0x7f, 0xff, 0xff, 0xff},
         {0x31, 0x15, 0x30, 7, 12, 2, 'c', 'f', 2, 1, 1, 0x30, 10, 12, 2, 'g', 'p', 2, 4, 0x7f, 0xff, 0xff, 0xff}},
    };

    opd2515_aks::ConfigState state;
    const std::array<uint64_t, 3> validHandles{device, 0xfffffffdULL, 0x12345678fffffffdULL};
    for (size_t idx = 0; idx < vectors.size(); ++idx) {
        const auto &v = vectors[idx];
        const auto der = makeSet({makeEntry("gp", 0x02u, v.gpDer)});
        assert(callSet(state, der, validHandles[idx % validHandles.size()]) == 0);
        const uint32_t outSize = static_cast<uint32_t>(v.expectedOut.size());
        for (uint64_t handle : validHandles) {
            for (uint32_t sz : {0u, outSize - 1, outSize, outSize + 1, capacity}) {
                testOutputs(state, handle, sz, v.expectedOut.data(), outSize, v.gp);
            }
        }
    }

    // sysadminctl style: { "gp", "p" } and reversed { "p", "gp" }, plus empty passcode.
    {
        const std::vector<uint8_t> secret = {'t', 'e', 's', 't', '-', 'p', 'w'};
        assert(callSet(state, makeSet({makeEntry("gp", 0x02u, {0x01, 0x2c}), makeEntry("p", 0x04u, secret)})) == 0);
        assert(opd2515_aks::loadGracePeriod(state) == 300u);
        assert(callSet(state, makeSet({makeEntry("p", 0x04u, secret), makeEntry("gp", 0x02u, {0x00, 0x80})})) == 0);
        assert(opd2515_aks::loadGracePeriod(state) == 128u);
        assert(callSet(state, makeSet({makeEntry("gp", 0x02u, {0x3c}), makeEntry("p", 0x04u, {})})) == 0);
        assert(opd2515_aks::loadGracePeriod(state) == 60u);
    }

    // LockScreen.appex style: { "gp", "acmh" } and reversed, including 1-byte (0x81) and 2-byte (0x82) DER lengths.
    {
        const std::vector<uint8_t> acm32(32, 0xab);
        const std::vector<uint8_t> acm160(160, 0xcd);
        const std::vector<uint8_t> acm320(320, 0xef);
        assert(callSet(state, makeSet({makeEntry("gp", 0x02u, {0x03, 0x84}), makeEntry("acmh", 0x04u, acm32)})) == 0);
        assert(opd2515_aks::loadGracePeriod(state) == 900u);
        assert(callSet(state, makeSet({makeEntry("acmh", 0x04u, acm160), makeEntry("gp", 0x02u, {0x0e, 0x10})})) == 0);
        assert(opd2515_aks::loadGracePeriod(state) == 3600u);
        assert(callSet(state, makeSet({makeEntry("gp", 0x02u, {0x70, 0x80}), makeEntry("acmh", 0x04u, acm320)})) == 0);
        assert(opd2515_aks::loadGracePeriod(state) == 28800u);

        // Exact kMaxSetConfigBytes (4096 B) payload boundary.
        const auto gpEntry = makeEntry("gp", 0x02u, {0x05});
        // Outer SET header for 4096 B is 4 bytes (0x31 0x82 0x0f 0xfc); body = 4092 B.
        // acmh entry = 4092 - gpEntry.size(); key TLV ("acmh") = 6 B; entry hdr = 4 B; val hdr = 4 B.
        const size_t acmEntryLen = 4092u - gpEntry.size();
        const size_t acmValLen = acmEntryLen - 4u - 6u - 4u;
        const auto maxDer = makeSet({gpEntry, makeEntry("acmh", 0x04u, std::vector<uint8_t>(acmValLen, 0x77))});
        assert(maxDer.size() == opd2515_aks::kMaxSetConfigBytes);
        assert(callSet(state, maxDer) == 0);
        assert(opd2515_aks::loadGracePeriod(state) == 5u);
    }
}

static void testSetRejectionsAndScrubbing() {
    opd2515_aks::ConfigState state;
    const auto seed = makeSet({makeEntry("gp", 0x02u, {0x01, 0x2c})});
    assert(callSet(state, seed) == 0);
    assert(opd2515_aks::loadGracePeriod(state) == 300u);

    // Argument shape rejections (never touch reader or state).
    {
        Descriptor d;
        MockUserReader reader;
        reader.mappedBytes = seed.data();
        reader.mappedLen = seed.size();
        const uint64_t scalars[3] = {device, reader.mappedAddr, seed.size()};
        Request req;
        req.scalarInput = scalars;
        req.scalarInputCount = 3;

        for (uint32_t badCount : {0u, 1u, 2u, 4u, UINT32_MAX}) {
            req.scalarInputCount = badCount;
            assert(req.update(state, reader) == errors.badArgument);
        }
        req.scalarInputCount = 3;
        req.scalarInput = nullptr;
        assert(req.update(state, reader) == errors.badArgument);
        req.scalarInput = scalars;
        req.scalarOutputCount = 1;
        assert(req.update(state, reader) == errors.badArgument);
        req.scalarOutputCount = 0;
        req.structureInputSize = 1;
        assert(req.update(state, reader) == errors.badArgument);
        req.structureInputSize = 0;
        req.structureInputDescriptor = &d;
        assert(req.update(state, reader) == errors.badArgument);
        req.structureInputDescriptor = nullptr;
        req.structureOutputSize = 1;
        assert(req.update(state, reader) == errors.badArgument);
        req.structureOutputSize = 0;
        req.structureOutputDescriptor = &d;
        assert(req.update(state, reader) == errors.badArgument);
        req.structureOutputDescriptor = nullptr;

        for (int32_t badHandle : {INT32_MIN, -501, -6, -4, -2, -1, 0, 1, INT32_MAX}) {
            const uint64_t badScalars[3] = {static_cast<uint32_t>(badHandle), reader.mappedAddr, seed.size()};
            req.scalarInput = badScalars;
            assert(req.update(state, reader) == errors.unsupported);
        }

        const uint64_t badAddrLen[][3] = {
            {device, 0, seed.size()},
            {device, reader.mappedAddr, 0},
            {device, reader.mappedAddr, opd2515_aks::kMaxSetConfigBytes + 1u},
            {device, reader.mappedAddr, UINT64_MAX},
            {device, UINT64_MAX - 8u, 16u},
        };
        for (const auto &s : badAddrLen) {
            req.scalarInput = s;
            assert(req.update(state, reader) == errors.badArgument);
        }
        assert(reader.allocs == 0 && reader.copies == 0 && reader.frees == 0);
    }

    // Allocator failure and copyIn failure (including partial-copy secret scrubbing).
    {
        MockUserReader failAllocReader;
        failAllocReader.failAlloc = true;
        assert(callSet(state, seed, device, &failAllocReader) == errors.noMemory);
        assert(failAllocReader.allocs == 1 && failAllocReader.copies == 0 && failAllocReader.frees == 0);

        MockUserReader failCopyReader;
        failCopyReader.copyError = 14;
        failCopyReader.partialCopyBytes = seed.size();
        assert(callSet(state, seed, device, &failCopyReader) == errors.vmError);
        assert(failCopyReader.allocs == 1 && failCopyReader.copies == 1 && failCopyReader.frees == 1);
        assert(failCopyReader.allFreedBuffersZeroed);
    }

    // Truncated prefixes of a valid DER message.
    const auto withPass = makeSet({makeEntry("gp", 0x02u, {0x05}), makeEntry("p", 0x04u, {'s', 'e', 'c', 'r', 'e', 't'})});
    for (size_t prefix = 1; prefix < withPass.size(); ++prefix) {
        std::vector<uint8_t> cut(withPass.begin(), withPass.begin() + prefix);
        assert(callSet(state, cut) == errors.badArgument);
    }

    // Trailing byte after valid SET.
    {
        auto trailing = withPass;
        trailing.push_back(0x00);
        assert(callSet(state, trailing) == errors.badArgument);
    }

    // Structural, canonical DER, negative/overflow integer, duplicate, and auth-only rejections.
    const std::vector<std::vector<uint8_t>> badDerCases = {
        {0x30, 0x09, 0x30, 0x07, 0x0c, 0x02, 'g', 'p', 0x02, 0x01, 0x05}, // Outer SEQUENCE instead of SET
        {0x31, 0x00},                                                      // Empty SET
        {0x31, 0x80, 0x30, 0x07, 0x0c, 0x02, 'g', 'p', 0x02, 0x01, 0x05, 0x00, 0x00}, // Indefinite length
        {0x31, 0x81, 0x09, 0x30, 0x07, 0x0c, 0x02, 'g', 'p', 0x02, 0x01, 0x05},       // Non-canonical 0x81 len < 128
        {0x31, 0x82, 0x00, 0x09, 0x30, 0x07, 0x0c, 0x02, 'g', 'p', 0x02, 0x01, 0x05}, // Leading zero in 2B len
        {0x31, 0x83, 0x00, 0x00, 0x09, 0x30, 0x07, 0x0c, 0x02, 'g', 'p', 0x02, 0x01, 0x05}, // 3B length
        makeSet({makeEntry("", 0x02u, {0x05})}),                                       // Empty key
        makeSet({makeEntry("gp", 0x04u, {0x05})}),                                     // Wrong tag for gp
        makeSet({makeEntry("gp", 0x02u, {0x05}), makeEntry("p", 0x02u, {0x01})}),      // Wrong tag for p
        makeSet({makeEntry("gp", 0x02u, {0x05}), makeEntry("acmh", 0x02u, {0x01})}),   // Wrong tag for acmh
        makeSet({makeEntry("gp", 0x02u, {})}),                                         // Empty INTEGER
        makeSet({makeEntry("gp", 0x02u, {0xff})}),                                     // Negative (-1)
        makeSet({makeEntry("gp", 0x02u, {0x80})}),                                     // Negative (-128)
        makeSet({makeEntry("gp", 0x02u, {0x80, 0x00})}),                               // Negative (-32768)
        makeSet({makeEntry("gp", 0x02u, {0x00, 0x00})}),                               // Non-minimal 0
        makeSet({makeEntry("gp", 0x02u, {0x00, 0x7f})}),                               // Non-minimal 127
        makeSet({makeEntry("gp", 0x02u, {0x00, 0x00, 0x80})}),                         // Non-minimal 128
        makeSet({makeEntry("gp", 0x02u, {0x00, 0x80, 0x00, 0x00, 0x00})}),             // Overflow (> INT32_MAX)
        makeSet({makeEntry("gp", 0x02u, {0x05}), makeEntry("gp", 0x02u, {0x0a})}),     // Duplicate gp
        makeSet({makeEntry("gp", 0x02u, {0x05}), makeEntry("p", 0x04u, {'a'}), makeEntry("p", 0x04u, {'b'})}),
        makeSet({makeEntry("gp", 0x02u, {0x05}), makeEntry("acmh", 0x04u, {'a'}), makeEntry("acmh", 0x04u, {'b'})}),
        makeSet({makeEntry("gp", 0x02u, {0x05}), makeEntry("p", 0x04u, {'a'}), makeEntry("acmh", 0x04u, {'b'})}),
        makeSet({makeEntry("p", 0x04u, {'a'})}),                                       // Auth without gp
        makeSet({makeEntry("acmh", 0x04u, {'a'})}),                                    // ACM without gp
        // Extra trailing TLV inside an entry SEQUENCE.
        makeSet({makeTlv(0x30u, {0x0c, 0x02, 'g', 'p', 0x02, 0x01, 0x05, 0x02, 0x01, 0x00})}),
    };
    for (const auto &bad : badDerCases) {
        assert(callSet(state, bad) == errors.badArgument);
    }

    // Unsupported configuration keys must fail closed with errors.unsupported (even if gp is present).
    const std::vector<std::vector<uint8_t>> unsupportedCases = {
        makeSet({makeEntry("bd", 0x02u, {0x01})}),
        makeSet({makeEntry("gp", 0x02u, {0x05}), makeEntry("bd", 0x02u, {0x01})}),
        makeSet({makeEntry("gp", 0x02u, {0x05}), makeEntry("mua", 0x02u, {0x0a})}),
        makeSet({makeEntry("gp", 0x02u, {0x05}), makeEntry("uu", 0x04u, {1, 2, 3, 4})}),
        makeSet({makeEntry("gp", 0x02u, {0x05}), makeEntry("pc", 0x04u, {'x'})}), // "pc" is not libaks's "p"
    };
    for (const auto &unsup : unsupportedCases) {
        assert(callSet(state, unsup) == errors.unsupported);
    }

    // State must remain completely unchanged (300 s) after all rejected writes.
    assert(opd2515_aks::loadGracePeriod(state) == 300u);
}

static void testCallerPrivilege() {
    // Red before the fix: any task could write {gp: 0x7fffffff} ("never") without a password.
    const auto never = makeSet({makeEntry("gp", 0x02u, {0x7f, 0xff, 0xff, 0xff})});
    const auto neverWithPass = makeSet({makeEntry("gp", 0x02u, {0x7f, 0xff, 0xff, 0xff}),
                                        makeEntry("p", 0x04u, {'g', 'u', 'e', 's', 's'})});
    const auto neverWithAcm = makeSet({makeEntry("acmh", 0x04u, std::vector<uint8_t>(32, 0x11)),
                                       makeEntry("gp", 0x02u, {0x7f, 0xff, 0xff, 0xff})});

    for (const MockCaller &who : {plainCaller(), keybagdCaller(), sandboxedCaller()}) {
        for (const auto *der : {&never, &neverWithPass, &neverWithAcm}) {
            opd2515_aks::ConfigState state;
            opd2515_aks::storeGracePeriod(state, 300u);
            MockUserReader reader;
            assert(callSet(state, *der, device, &reader, &who) == errors.notPrivileged);
            // Refused before any user memory is read or allocated, and nothing changes.
            assert(reader.allocs == 0 && reader.copies == 0 && reader.frees == 0);
            assert(opd2515_aks::loadGracePeriod(state) == 300u);
        }
        // The refusal comes first: malformed arguments tell an unprivileged caller nothing more.
        opd2515_aks::ConfigState state;
        MockUserReader reader;
        Request req;
        req.caller = who;
        req.scalarInputCount = 0;
        assert(req.update(state, reader) == errors.notPrivileged);
        const uint64_t otherHandle[3] = {0, reader.mappedAddr, 8};
        req.scalarInput = otherHandle;
        req.scalarInputCount = 3;
        assert(req.update(state, reader) == errors.notPrivileged);
        assert(reader.allocs == 0 && reader.copies == 0);
        assert(opd2515_aks::loadGracePeriod(state) == 0u);
        // Reading stays open to everybody.
        Descriptor d;
        Request get(d);
        assert(get.query(state) == 0);
    }

    // The real writers keep working: sysadminctl ("p"), System Settings ("acmh"), loginwindow, and root.
    const std::array<std::pair<MockCaller, const std::vector<uint8_t> *>, 4> allowed = {{
        {sysadminctlCaller(), &neverWithPass},
        {lockScreenCaller(), &neverWithAcm},
        {loginwindowCaller(), &never},
        {rootCaller(), &never},
    }};
    for (const auto &[who, der] : allowed) {
        opd2515_aks::ConfigState state;
        assert(callSet(state, *der, device, nullptr, &who) == 0);
        assert(opd2515_aks::loadGracePeriod(state) == 0x7fffffffu);
    }

    // Each right on its own is enough; the check stops at the first one that holds.
    assert(opd2515_aks::mayWriteConfiguration(MockCaller{true, {}}));
    assert(opd2515_aks::mayWriteConfiguration(MockCaller{false, {opd2515_aks::kRightConfigSet}}));
    assert(opd2515_aks::mayWriteConfiguration(MockCaller{false, {opd2515_aks::kRightWriteConfig}}));
    assert(!opd2515_aks::mayWriteConfiguration(MockCaller{false, {}}));
    const MockCaller root = rootCaller();
    assert(opd2515_aks::mayWriteConfiguration(root) && root.asks == 1);
    const MockCaller plain = plainCaller();
    assert(!opd2515_aks::mayWriteConfiguration(plain) && plain.asks == 3);
}

static void testConcurrentReadWrite() {
    opd2515_aks::ConfigState state;
    const std::array<uint32_t, 6> values = {0u, 5u, 128u, 300u, 32768u, 0x7fffffffu};
    const std::array<std::vector<uint8_t>, 6> payloads = {
        makeSet({makeEntry("gp", 0x02u, {0x00})}),
        makeSet({makeEntry("gp", 0x02u, {0x05}), makeEntry("p", 0x04u, {'p', 'w'})}),
        makeSet({makeEntry("gp", 0x02u, {0x00, 0x80})}),
        makeSet({makeEntry("gp", 0x02u, {0x01, 0x2c}), makeEntry("acmh", 0x04u, {1, 2, 3, 4})}),
        makeSet({makeEntry("gp", 0x02u, {0x00, 0x80, 0x00})}),
        makeSet({makeEntry("gp", 0x02u, {0x7f, 0xff, 0xff, 0xff})}),
    };

    std::thread writers[2];
    std::thread readers[4];
    for (unsigned w = 0; w < 2; ++w) {
        writers[w] = std::thread([&state, &payloads, w] {
            for (unsigned i = 0; i < 200; ++i) {
                assert(callSet(state, payloads[(i + w) % payloads.size()]) == 0);
            }
        });
    }
    for (auto &reader : readers) {
        reader = std::thread([&state, &values] {
            for (unsigned i = 0; i < 200; ++i) {
                Descriptor d;
                Request req(d);
                assert(req.query(state) == 0);
                uint32_t flags = 0, gp = 0;
                assert(decodeConfig(d.bytes.data() + 1, req.structureOutputDescriptorSize, flags, gp));
                assert(flags == 1);
                assert(std::find(values.begin(), values.end(), gp) != values.end());
            }
        });
    }
    for (auto &w : writers) w.join();
    for (auto &r : readers) r.join();
}
#endif

int main() {
    opd2515_aks::ConfigState state;
    Descriptor d;
    Request original(d);
#if XNU_TARGET_OS_OSX
    assert(original.query(state) == 0);
    d.check(1, 1, nZero);
    checkOutput(d.bytes.data() + 1, original.structureOutputDescriptorSize, expectedZero, nZero, 0u);
    testDecoder();
    testGetRejections(state);
    testGetFailures(state);
    for (uint64_t handle : std::array<uint64_t, 3>{device, 0xfffffffdULL, 0x12345678fffffffdULL}) {
        for (uint32_t size : {0u, nZero - 1, nZero, nZero + 1, capacity}) {
            testOutputs(state, handle, size, expectedZero, nZero, 0u);
        }
    }
    testSetAndGetVectors();
    testSetRejectionsAndScrubbing();
    testCallerPrivilege();
    testConcurrentReadWrite();
    assert(!opd2515_aks::isPerUserStateHandle(-6) && opd2515_aks::isPerUserStateHandle(-501));
    std::puts("PASS: keystore_config_host_test (30/31/-3, caller gate, DER, inline/OOL, scrubbing, rejections, concurrent)");
#else
    assert(original.query(state) == errors.unsupported);
    d.check(0, 0, 0);
    MockUserReader reader;
    const uint64_t scalars[3] = {device, reader.mappedAddr, 11};
    Request setReq;
    setReq.caller = rootCaller();
    setReq.scalarInput = scalars;
    setReq.scalarInputCount = 3;
    assert(setReq.update(state, reader) == errors.unsupported);
    assert(reader.allocs == 0 && reader.copies == 0 && reader.frees == 0);
    assert(opd2515_aks::loadGracePeriod(state) == 0u);
    assert(opd2515_aks::isPerUserStateHandle(-6) && opd2515_aks::isPerUserStateHandle(-501));
    std::puts("PASS: keystore_config_host_test (non-macOS, unsupported)");
#endif
}
