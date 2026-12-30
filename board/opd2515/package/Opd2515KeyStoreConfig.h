// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace opd2515_aks {

// The caller supplies the IOKit errors so this adapter can also run on a host.
struct ConfigErrors {
    int32_t badArgument;
    int32_t unsupported;
    int32_t noSpace;
    int32_t vmError;
    int32_t noMemory;
    int32_t notPrivileged;
};

// ---- Who may write the configuration (selector 30) ----
// Without a SEP the "p" / "acmh" blobs cannot be verified, and the user client is open to every task. So the
// driver itself decides who may change the grace period; anybody else could set it to "never" (0x7fffffff)
// without knowing the password. Reading it (selector 31) stays open.
//
// Allowed: root, or a task holding one of these restricted Apple entitlements (AMFI refuses to start a program
// claiming them that is neither Apple's nor in the trust record, see Opd2515CameraUse.h):
//   com.apple.keystore.config.set        loginwindow, ManagedClient: AppleKeyStore's own right for this call
//   com.apple.private.admin.writeconfig  sysadminctl (-screenLock, MKBDeviceSetGracePeriod) and
//                                        LockScreen.appex (System Settings, MKBDeviceSetGracePeriodWithACM),
//                                        which call libaks in-process and hold no com.apple.keystore.* right.
// Everything else, including a normal user's or a sandboxed program, gets notPrivileged before any user
// memory is read or state is touched.
static constexpr char kRightConfigSet[] = "com.apple.keystore.config.set";
static constexpr char kRightWriteConfig[] = "com.apple.private.admin.writeconfig";

// caller.isAdministrator(): root; caller.isTrue(name): the entitlement is boolean true.
template <typename Caller>
static inline bool mayWriteConfiguration(const Caller &caller) {
    return caller.isAdministrator() || caller.isTrue(kRightConfigSet) || caller.isTrue(kRightWriteConfig);
}

// In-memory macOS device configuration state (no SEP NVRAM backing; resets to
// immediate / 0 s on cold boot). Matches NativeKeyStoreEvents's offline threat
// model: passcode ("p") and ACM handle ("acmh") blobs are parsed and scrubbed
// without SEP cryptographic verification.
struct ConfigState {
    uint32_t gracePeriod = 0; // seconds in [0, kMaxGracePeriod]; kMaxGracePeriod = off
};

static constexpr uint32_t kMaxGracePeriod = 0x7fffffffu; // INT32_MAX ("Never" / screenLock off)
static constexpr uint32_t kMaxSetConfigBytes = 4096u;    // AppleKeyStoreHelper::secretFromInput cap
static constexpr uint8_t kConfigFlagGracePeriodSet = 1u;

static inline uint32_t loadGracePeriod(const ConfigState &state) {
    return __atomic_load_n(&state.gracePeriod, __ATOMIC_ACQUIRE);
}

static inline void storeGracePeriod(ConfigState &state, uint32_t seconds) {
    __atomic_store_n(&state.gracePeriod, seconds, __ATOMIC_RELEASE);
}

namespace detail {

static inline int32_t decodeHandle(uint64_t scalar) {
    const uint32_t low = static_cast<uint32_t>(scalar);
    int32_t handle = 0;
    __builtin_memcpy(&handle, &low, sizeof(handle));
    return handle;
}

static inline void scrubBytes(uint8_t *buf, size_t len) {
    volatile uint8_t *p = buf;
    for (size_t i = 0; i < len; ++i) p[i] = 0;
}

// Smallest canonical big-endian two's-complement DER INTEGER content for a non-negative uint32_t.
static inline uint32_t encodeDerNonNeg32(uint32_t value, uint8_t out[5]) {
    const uint8_t raw[4] = {
        static_cast<uint8_t>(value >> 24),
        static_cast<uint8_t>(value >> 16),
        static_cast<uint8_t>(value >> 8),
        static_cast<uint8_t>(value),
    };
    uint32_t start = 0;
    while (start < 3 && raw[start] == 0) ++start;
    uint32_t n = 0;
    if ((raw[start] & 0x80u) != 0) out[n++] = 0;
    while (start < 4) out[n++] = raw[start++];
    return n;
}

// Encode DER SET OF SEQUENCE { UTF8String, INTEGER } for cf=1 and dynamic gp.
static inline uint32_t encodeConfiguration(uint32_t gracePeriod, uint8_t out[24]) {
    uint8_t gpBytes[5];
    const uint32_t gpLen = encodeDerNonNeg32(gracePeriod, gpBytes);
    const uint8_t cfEntryLen = 7u;
    const uint8_t gpEntryLen = static_cast<uint8_t>(6u + gpLen);
    const uint8_t setBodyLen = static_cast<uint8_t>((2u + cfEntryLen) + (2u + gpEntryLen));

    uint32_t pos = 0;
    out[pos++] = 0x31u;
    out[pos++] = setBodyLen;

    // { "cf", 1 }
    out[pos++] = 0x30u;
    out[pos++] = cfEntryLen;
    out[pos++] = 0x0cu;
    out[pos++] = 0x02u;
    out[pos++] = 'c';
    out[pos++] = 'f';
    out[pos++] = 0x02u;
    out[pos++] = 0x01u;
    out[pos++] = kConfigFlagGracePeriodSet;

    // { "gp", gracePeriod }
    out[pos++] = 0x30u;
    out[pos++] = gpEntryLen;
    out[pos++] = 0x0cu;
    out[pos++] = 0x02u;
    out[pos++] = 'g';
    out[pos++] = 'p';
    out[pos++] = 0x02u;
    out[pos++] = static_cast<uint8_t>(gpLen);
    for (uint32_t i = 0; i < gpLen; ++i) out[pos++] = gpBytes[i];
    return pos;
}

// Strict canonical ASN.1 DER TLV parser for buffers up to kMaxSetConfigBytes.
static inline bool takeDerTlv(const uint8_t *&p, size_t &rem, uint8_t expectedTag,
                              const uint8_t *&val, size_t &valLen) {
    if (rem < 2 || p[0] != expectedTag) return false;
    const uint8_t l0 = p[1];
    size_t hdr = 2;
    size_t len = 0;
    if (l0 < 0x80u) {
        len = l0;
    } else {
        const uint8_t nBytes = static_cast<uint8_t>(l0 & 0x7fu);
        // Reject indefinite length (0x80) and >2 length octets (payload capped at 4096 B).
        if (nBytes == 0 || nBytes > 2 || rem < 2u + nBytes) return false;
        if (p[2] == 0) return false; // Non-canonical leading zero in length.
        for (uint8_t i = 0; i < nBytes; ++i) len = (len << 8) | p[2u + i];
        if (len < 0x80u) return false; // Must use short form for lengths < 128.
        hdr = 2u + nBytes;
    }
    if (len > rem - hdr) return false;
    val = p + hdr;
    valLen = len;
    p += hdr + len;
    rem -= hdr + len;
    return true;
}

// Canonical DER non-negative 31-bit INTEGER in [0, kMaxGracePeriod].
static inline bool parseDerNonNegInt31(const uint8_t *val, size_t valLen, uint32_t &out) {
    if (valLen == 0 || valLen > 4) return false;
    if ((val[0] & 0x80u) != 0) return false; // Reject negative two's-complement INTEGER.
    if (valLen > 1 && val[0] == 0 && (val[1] & 0x80u) == 0) return false; // Non-minimal DER INTEGER.
    uint32_t v = 0;
    for (size_t i = 0; i < valLen; ++i) v = (v << 8) | val[i];
    if (v > kMaxGracePeriod) return false;
    out = v;
    return true;
}

static inline bool keyEquals(const uint8_t *key, size_t keyLen, const char *lit, size_t litLen) {
    if (keyLen != litLen) return false;
    for (size_t i = 0; i < litLen; ++i) {
        if (key[i] != static_cast<uint8_t>(lit[i])) return false;
    }
    return true;
}

static inline int32_t parseSetConfigDer(const uint8_t *data, size_t len,
                                        const ConfigErrors &errors, uint32_t &gracePeriodOut) {
    const uint8_t *p = data;
    size_t rem = len;
    const uint8_t *setPtr = nullptr;
    size_t setRem = 0;
    if (!takeDerTlv(p, rem, 0x31u, setPtr, setRem) || rem != 0 || setRem == 0) {
        return errors.badArgument;
    }

    bool seenGp = false;
    bool seenAuth = false;
    uint32_t parsedGp = 0;
    while (setRem > 0) {
        const uint8_t *entryPtr = nullptr;
        size_t entryRem = 0;
        if (!takeDerTlv(setPtr, setRem, 0x30u, entryPtr, entryRem)) return errors.badArgument;

        const uint8_t *keyPtr = nullptr;
        size_t keyLen = 0;
        if (!takeDerTlv(entryPtr, entryRem, 0x0cu, keyPtr, keyLen) || keyLen == 0) {
            return errors.badArgument;
        }

        if (keyEquals(keyPtr, keyLen, "gp", 2)) {
            if (seenGp) return errors.badArgument;
            const uint8_t *valPtr = nullptr;
            size_t valLen = 0;
            if (!takeDerTlv(entryPtr, entryRem, 0x02u, valPtr, valLen) || entryRem != 0) {
                return errors.badArgument;
            }
            if (!parseDerNonNegInt31(valPtr, valLen, parsedGp)) return errors.badArgument;
            seenGp = true;
        } else if (keyEquals(keyPtr, keyLen, "p", 1) || keyEquals(keyPtr, keyLen, "acmh", 4)) {
            if (seenAuth) return errors.badArgument;
            const uint8_t *valPtr = nullptr;
            size_t valLen = 0;
            if (!takeDerTlv(entryPtr, entryRem, 0x04u, valPtr, valLen) || entryRem != 0) {
                return errors.badArgument;
            }
            seenAuth = true;
        } else {
            return errors.unsupported;
        }
    }

    if (!seenGp) return errors.badArgument;
    gracePeriodOut = parsedGp;
    return 0;
}

} // namespace detail

// 26C5035r aks_get_configuration (selector 31). Only the observed macOS device
// query (-3) is supported. Keep this independent of the state and key paths.
template <typename Arguments>
static inline int32_t getConfiguration(Arguments &args, const ConfigState &state,
                                       const ConfigErrors &errors) {
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    // MIG can supply an in-band pointer even when the input length is zero.
    if (args.scalarInputCount != 1 || !args.scalarInput || args.scalarOutputCount != 0 ||
        args.structureInputSize != 0 || args.structureInputDescriptor) {
        return errors.badArgument;
    }
    if (detail::decodeHandle(args.scalarInput[0]) != -3) return errors.unsupported;

    uint8_t config[24];
    const uint32_t gp = loadGracePeriod(state);
    const uint32_t n = detail::encodeConfiguration(gp <= kMaxGracePeriod ? gp : kMaxGracePeriod, config);

    if (auto *descriptor = args.structureOutputDescriptor) {
        if (args.structureOutputDescriptorSize < n || descriptor->getLength() < n) return errors.noSpace;
        const auto prepared = descriptor->prepare();
        if (prepared != 0) return prepared;
        const auto written = descriptor->writeBytes(0, config, n);
        const auto completed = descriptor->complete();
        if (written != n) return errors.vmError;
        if (completed != 0) return completed;
        args.structureOutputDescriptorSize = n;
    } else {
        if (!args.structureOutput || args.structureOutputSize < n) return errors.noSpace;
        __builtin_memcpy(args.structureOutput, config, n);
        args.structureOutputSize = n;
    }
    return 0;
#else
    (void)args;
    (void)state;
    return errors.unsupported;
#endif
}

// 26C5035r aks_set_configuration (selector 30).
// libaks passes 3 scalars [handle, user_der_ptr, user_der_len] and zero struct
// arguments. The caller is checked first (mayWriteConfiguration). Reader copies
// the user buffer once (no TOCTOU) and this helper scrubs the temporary copy
// before freeing it on every exit path.
template <typename Arguments, typename Caller, typename Reader>
static inline int32_t setConfiguration(Arguments &args, ConfigState &state, const ConfigErrors &errors,
                                       const Caller &caller, Reader &reader) {
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    if (!mayWriteConfiguration(caller)) return errors.notPrivileged;
    if (args.scalarInputCount != 3 || !args.scalarInput || args.scalarOutputCount != 0 ||
        args.structureInputSize != 0 || args.structureInputDescriptor ||
        args.structureOutputSize != 0 || args.structureOutputDescriptor) {
        return errors.badArgument;
    }
    if (detail::decodeHandle(args.scalarInput[0]) != -3) return errors.unsupported;

    const uint64_t userAddr = args.scalarInput[1];
    const uint64_t rawLen = args.scalarInput[2];
    if (userAddr == 0 || rawLen == 0 || rawLen > kMaxSetConfigBytes ||
        rawLen > UINT64_MAX - userAddr) {
        return errors.badArgument;
    }
    const uint32_t len = static_cast<uint32_t>(rawLen);

    uint8_t *buf = reader.alloc(len);
    if (!buf) return errors.noMemory;

    int32_t rc = 0;
    uint32_t parsedGp = 0;
    if (reader.copyIn(userAddr, buf, len) != 0) {
        rc = errors.vmError;
    } else {
        rc = detail::parseSetConfigDer(buf, len, errors, parsedGp);
        if (rc == 0) storeGracePeriod(state, parsedGp);
    }

    detail::scrubBytes(buf, len);
    reader.free(buf, len);
    return rc;
#else
    (void)args;
    (void)state;
    (void)caller;
    (void)reader;
    return errors.unsupported;
#endif
}

} // namespace opd2515_aks
