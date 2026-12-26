// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// A frame to decode that came in pieces, put together again (VtHost.cpp).
//
// VideoToolbox's guest half sends at most 0x200000 bytes at once, header and parameters included. A dfrm (and a dtil) whose sample
// is larger goes as several messages of the same type and session, as macOS 27 writes them (VideoToolbox,
// ParavirtualizedVideoDecoder_DecodeFrameWithOptions, VTParavirtualizationMessageAppendCMSampleBufferRemainderData-
// WithLimitAndCopyRemainingData):
//   the first   every parameter (,frm ,dfl and, with frame options, ,fop), then ,sbf with the beginning of the sample;
//   the others  ,sbf alone, with the bytes that follow;
//   flags       all but the last FlagMore and not FlagRequest, request 0: no answer is awaited. The last is the request.
// The bytes are plain cuts of one serialized sample buffer. Apple's host keeps the pieces of a session until one comes without
// FlagMore and reads the parameters over all of them (HandleDecoderDecodeFrame, VTParavirtualizationMessageCopyCMSampleBuffer).
#pragma once
#include <stdint.h>
#include <string.h>
#include "VtWire.h"

namespace vtwire {

// What a message may be put together to: a picture as large as the decoder's input buffer, and what travels around it (header,
// parameters, the sample's timing, format and attachments). A first piece that names more gets no memory.
constexpr uint32_t AroundPicture = 256u << 10;
constexpr uint32_t joinedLimit(uint32_t inputBytes) { return inputBytes + AroundPicture; }

// Whether a picture (Annex B) goes into the decoder's input buffer whole, the parameter sets too, which a start again puts before it.
constexpr bool pictureFits(uint32_t picture, uint32_t parameterSets, uint32_t inputBytes) {
    return uint64_t(picture) + parameterSets <= inputBytes;
}

// Memory: static uint8_t *get(uint32_t size), null if there is none; static void put(uint8_t *bytes, uint32_t size).
template <class Memory>
class Pieces {
public:
    enum class Result : uint8_t {
        Whole,     // the message is complete as it came
        Held,      // a piece, kept (or, of a message already damaged, let go): nothing to do and nothing to answer yet
        Joined,    // the last piece: m and n are the whole message now
        Damaged,   // the last piece of a message that cannot be read: m and n are its parameters without ,sbf, or the piece
                   // itself if no first one came
    };

    Pieces() = default;
    Pieces(const Pieces &) = delete;
    Pieces &operator=(const Pieces &) = delete;
    ~Pieces() { drop(); }

    // The next message of the session, `most` the size of a whole one (joinedLimit). After Joined and Damaged m may point to memory
    // of this object: valid until drop().
    Result take(const Header &h, const uint8_t *&m, uint32_t &n, uint32_t most) {
        const bool more = h.flags & FlagMore;
        if (!continues(m, n)) {
            drop();   // one never finished: the guest gave it up (it hands that frame over itself)
            if (!more) return Result::Whole;
            open(m, n, most);
            return Result::Held;
        }
        if (!open_) return more ? Result::Held : Result::Damaged;
        if (!damaged_ && !append(m + HeaderBytes + ParamBytes, n - HeaderBytes - ParamBytes)) damage(bytes_);
        if (more) return Result::Held;
        open_ = false;
        if (!damaged_ && !complete()) damage(bytes_);
        if (!bytes_) return Result::Damaged;
        put32(bytes_ + 12, h.flags);
        put64(bytes_ + 32, h.request);
        m = bytes_;
        n = size_;
        return damaged_ ? Result::Damaged : Result::Joined;
    }

    // The memory back, and with it whatever is kept.
    void drop() {
        if (bytes_) Memory::put(bytes_, capacity_);
        bytes_ = nullptr;
        size_ = capacity_ = sample_ = 0;
        open_ = damaged_ = large_ = false;
    }

    uint32_t held() const { return capacity_; }
    bool tooLarge() const { return large_; }   // why the message is damaged: more than `most`

private:
    static constexpr uint32_t ParamBytes = 16;   // a parameter's size, 'para', key and type

    // Whether a message is a later piece: ,sbf its one parameter. (Every whole dfrm begins with ,frm.)
    static bool continues(const uint8_t *m, uint32_t n) {
        const uint8_t *at = m + HeaderBytes;
        return n >= HeaderBytes + ParamBytes && be32(at) == n - HeaderBytes && be32(at + 4) == cc("para") && be32(at + 8) == cc(",sbf") &&
               be32(at + 12) == cc("=sbf");
    }

    void open(const uint8_t *m, uint32_t n, uint32_t most) {
        open_ = true;
        // Where ,sbf begins: the last parameter, up to the end of the message.
        const uint8_t *at = m, *end = m + n;
        Atom atom;
        sample_ = n;
        while (next(at, end, atom))
            if (atom.type == cc("para") && atom.size >= 8 && be32(atom.body) == cc(",sbf")) { sample_ = uint32_t(atom.body - 8 - m); break; }
        if (sample_ == n || at != end) { damage(m); return; }
        // The sample buffer is one atom that names its size: the memory of the whole at once.
        const uint8_t *value = m + sample_ + ParamBytes;
        uint64_t want = n;
        if (uint32_t(end - value) >= 8 && be32(value + 4) == cc("sbuf")) want = uint64_t(sample_) + ParamBytes + be32(value);
        if (want < n) want = n;
        large_ = want > most;
        if (large_) { damage(m); return; }
        capacity_ = uint32_t(want);
        bytes_ = Memory::get(capacity_);
        if (!bytes_) { damage(m); return; }
        memcpy(bytes_, m, n);
        size_ = n;
    }

    // More of the sample than its atom names is damage as well: the memory never grows.
    bool append(const uint8_t *bytes, uint32_t size) {
        if (size > capacity_ - size_) return false;
        memcpy(bytes_ + size_, bytes, size);
        size_ += size;
        return true;
    }

    // Every byte of the sample there: its atoms end where the message does. Then ,sbf's own size is the whole's.
    bool complete() {
        const uint8_t *at = bytes_ + sample_ + ParamBytes, *end = bytes_ + size_;
        if (at == end) return false;
        for (Atom atom; at != end;)
            if (!next(at, end, atom)) return false;
        put32(bytes_ + sample_, size_ - sample_);
        return true;
    }

    // Only the parameters kept (the frame's ID is among them, and the last piece does not repeat it), the rest let go.
    void damage(const uint8_t *from) {
        uint8_t *parameters = sample_ ? Memory::get(sample_) : nullptr;
        if (parameters) memcpy(parameters, from, sample_);
        if (bytes_) Memory::put(bytes_, capacity_);
        bytes_ = parameters;
        size_ = capacity_ = parameters ? sample_ : 0;
        damaged_ = true;
    }

    uint8_t *bytes_ = nullptr;
    uint32_t size_ = 0, capacity_ = 0;
    uint32_t sample_ = 0;   // where ,sbf begins
    bool open_ = false, damaged_ = false, large_ = false;
};

}  // namespace vtwire
