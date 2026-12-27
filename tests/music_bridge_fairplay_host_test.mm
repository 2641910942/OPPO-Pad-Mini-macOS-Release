// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C real shared-source host regression test for MusicBridge + MusicFairPlayController:
//   1. Cold-boot transient CoreFP IPC disconnect/timeout recovery (64-sample batching + 1-shot retry).
//   2. Error classification: transient IPC errors (`corefp_ipc_err:*`), helper restarts
//      (`corefp_no_session:*`), and legacy zero-status `:0` strings must NOT trigger permanent
//      Widevine EME session fallback, whereas genuine crypto/DRM rejections must.
//   3. Chrome-presence guard on automatic FairPlay -> Widevine fallback.

#undef NDEBUG
#include "MusicFairPlayController.hpp"

extern "C" int unixnu_music_bridge_is_widevine_host_available_for_testing(
    const char *externalCdpHttp, const char *chromeBin);
extern "C" int unixnu_music_bridge_should_suppress_fairplay_resend_for_testing(
    int backendError, int backendMode, const char *err);
extern "C" int unixnu_music_bridge_should_select_fairplay_for_testing(
    int policy, int coreFpReady, int widevineAvailable);

#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

constexpr uint32_t kCoreFpMagic = 0x43465031u;
constexpr uint16_t kCoreFpVersion = 1u;
constexpr uint16_t kOpStatus = 2u;
constexpr uint16_t kOpKdGenMovieId = 30u;
constexpr uint16_t kOpKdGenSpc = 31u;
constexpr uint16_t kOpKdProcessCkc = 32u;
constexpr uint16_t kOpKdDecryptBatch = 34u;
constexpr uint16_t kOpKdDestroyMovieId = 35u;
constexpr uint16_t kOpKdDestroyExchange = 36u;
constexpr uint16_t kOpKdDestroyDecrypt = 37u;

constexpr uint32_t kStatusOk = 0u;
constexpr uint32_t kStatusCryptoFailed = 5u;
constexpr uint32_t kStatusNoSession = 7u;

#pragma pack(push, 1)
struct CoreFpHdr {
    uint32_t magic;
    uint16_t version;
    uint16_t opcode;
    uint32_t status;
    uint32_t session_id;
    uint32_t payload_len;
    uint32_t reserved;
};
#pragma pack(pop)
static_assert(sizeof(CoreFpHdr) == 24, "CoreFpHdr must be 24 bytes");

void putBE32(std::vector<uint8_t> &b, uint32_t v) {
    b.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    b.push_back(static_cast<uint8_t>(v & 0xFFu));
}

void putLE32(std::vector<uint8_t> &b, uint32_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

uint32_t getLE32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

std::vector<uint8_t> makeBox(const char fourcc[4], const std::vector<uint8_t> &body) {
    std::vector<uint8_t> out;
    out.reserve(8 + body.size());
    putBE32(out, static_cast<uint32_t>(8 + body.size()));
    out.insert(out.end(), fourcc, fourcc + 4);
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

void appendVec(std::vector<uint8_t> &dst, const std::vector<uint8_t> &src) {
    dst.insert(dst.end(), src.begin(), src.end());
}

// Build ISO/IEC 14496-12 encrypted AAC ('enca' -> 'mp4a' / 'cbcs') initialization segment.
std::vector<uint8_t> buildCbcsAacInitSegment() {
    std::vector<uint8_t> tkhd(16, 0);
    tkhd[12] = 0; tkhd[13] = 0; tkhd[14] = 0; tkhd[15] = 1; // track_ID = 1

    std::vector<uint8_t> mdhd(16, 0);
    // timescale = 44100 (0x0000AC44) at offset +12
    mdhd[12] = 0x00; mdhd[13] = 0x00; mdhd[14] = 0xAC; mdhd[15] = 0x44;

    std::vector<uint8_t> hdlr(16, 0);
    hdlr[8] = 's'; hdlr[9] = 'o'; hdlr[10] = 'u'; hdlr[11] = 'n';

    // MPEG-4 ES_Descriptor for 44.1 kHz stereo AAC-LC (AudioSpecificConfig = 0x12, 0x10).
    std::vector<uint8_t> esdsBody = {
        0x00, 0x00, 0x00, 0x00, // FullBox version/flags
        0x03, 0x19,             // ES_Descriptor (len 25)
        0x00, 0x01, 0x00,       // ES_ID=1, flags=0
        0x04, 0x11,             // DecoderConfigDescriptor (len 17)
        0x40, 0x15,             // objectTypeIndication=0x40, streamType=audio(0x15)
        0x00, 0x00, 0x00,       // bufferSizeDB
        0x00, 0x04, 0x00, 0x00, // maxBitrate
        0x00, 0x04, 0x00, 0x00, // avgBitrate
        0x05, 0x02, 0x12, 0x10, // DecoderSpecificInfo: AAC-LC, 44100 Hz, 2 ch
        0x06, 0x01, 0x02,       // SLConfigDescriptor
    };
    auto esds = makeBox("esds", esdsBody);

    std::vector<uint8_t> frmaBody = {'m', 'p', '4', 'a'};
    auto frma = makeBox("frma", frmaBody);

    std::vector<uint8_t> schmBody = {0, 0, 0, 0, 'c', 'b', 'c', 's', 0, 1, 0, 0};
    auto schm = makeBox("schm", schmBody);

    std::vector<uint8_t> tencBody(41, 0);
    tencBody[0] = 1;    // version = 1
    tencBody[5] = 0x19; // crypt=1, skip=9
    tencBody[6] = 1;    // isProtected = 1
    tencBody[7] = 0;    // Per_Sample_IV_Size = 0
    tencBody[24] = 16;  // constant_IV_size = 16
    auto tenc = makeBox("tenc", tencBody);
    auto schi = makeBox("schi", tenc);

    std::vector<uint8_t> sinfBody;
    appendVec(sinfBody, frma);
    appendVec(sinfBody, schm);
    appendVec(sinfBody, schi);
    auto sinf = makeBox("sinf", sinfBody);

    // AudioSampleEntry v0 header (28 bytes) + esds + sinf
    std::vector<uint8_t> encaBody(28, 0);
    encaBody[6] = 0; encaBody[7] = 1;     // data_reference_index = 1
    encaBody[16] = 0; encaBody[17] = 2;   // channelcount = 2
    encaBody[18] = 0; encaBody[19] = 16;  // samplesize = 16
    encaBody[24] = 0xAC; encaBody[25] = 0x44; encaBody[26] = 0; encaBody[27] = 0; // 44100 << 16
    appendVec(encaBody, esds);
    appendVec(encaBody, sinf);
    auto enca = makeBox("enca", encaBody);

    std::vector<uint8_t> stsdBody;
    putBE32(stsdBody, 0); // version + flags
    putBE32(stsdBody, 1); // entry_count = 1
    appendVec(stsdBody, enca);
    auto stsd = makeBox("stsd", stsdBody);
    auto stbl = makeBox("stbl", stsd);
    auto minf = makeBox("minf", stbl);

    std::vector<uint8_t> mdiaBody;
    appendVec(mdiaBody, makeBox("mdhd", mdhd));
    appendVec(mdiaBody, makeBox("hdlr", hdlr));
    appendVec(mdiaBody, minf);

    std::vector<uint8_t> trakBody;
    appendVec(trakBody, makeBox("tkhd", tkhd));
    appendVec(trakBody, makeBox("mdia", mdiaBody));

    std::vector<uint8_t> trexBody;
    putBE32(trexBody, 0);    // ver/flags
    putBE32(trexBody, 1);    // track_ID = 1
    putBE32(trexBody, 1);    // default_sample_description_index
    putBE32(trexBody, 1024); // default_sample_duration
    putBE32(trexBody, 0);    // default_sample_size
    putBE32(trexBody, 0);    // default_sample_flags
    auto mvex = makeBox("mvex", makeBox("trex", trexBody));

    std::vector<uint8_t> moovBody;
    appendVec(moovBody, makeBox("trak", trakBody));
    appendVec(moovBody, mvex);
    return makeBox("moov", moovBody);
}

// Build ISO/IEC 14496-12 fMP4 media segment with `encryptedCount` 48-byte samples plus
// `shortClearCount` 12-byte (< 16 B) samples so multi-batch splitting is exercised.
std::vector<uint8_t> buildFmp4MediaSegment(size_t encryptedCount, size_t shortClearCount) {
    const size_t totalSamples = encryptedCount + shortClearCount;
    std::vector<uint8_t> tfhdBody;
    putBE32(tfhdBody, 0x020000u); // default-base-is-moof
    putBE32(tfhdBody, 1u);        // track_ID = 1

    std::vector<uint8_t> tfdtBody;
    putBE32(tfdtBody, 0u); // version 0
    putBE32(tfdtBody, 0u); // baseMediaDecodeTime = 0

    std::vector<uint8_t> trunBody;
    putBE32(trunBody, 0x000300u); // sample-duration-present | sample-size-present
    putBE32(trunBody, static_cast<uint32_t>(totalSamples));
    std::vector<uint8_t> mdatPayload;
    for (size_t i = 0; i < totalSamples; ++i) {
        const uint32_t sz = (i < encryptedCount) ? 48u : 12u;
        putBE32(trunBody, 1024u);
        putBE32(trunBody, sz);
        for (uint32_t b = 0; b < sz; ++b) {
            mdatPayload.push_back(static_cast<uint8_t>((i + b) & 0xFFu));
        }
    }

    std::vector<uint8_t> trafBody;
    appendVec(trafBody, makeBox("tfhd", tfhdBody));
    appendVec(trafBody, makeBox("tfdt", tfdtBody));
    appendVec(trafBody, makeBox("trun", trunBody));
    auto moof = makeBox("moof", makeBox("traf", trafBody));
    auto mdat = makeBox("mdat", mdatPayload);

    std::vector<uint8_t> seg;
    appendVec(seg, moof);
    appendVec(seg, mdat);
    return seg;
}

bool writeAll(int fd, const void *buf, size_t len) {
    const uint8_t *p = static_cast<const uint8_t *>(buf);
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, p + off, len - off, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

bool readAll(int fd, void *buf, size_t len) {
    uint8_t *p = static_cast<uint8_t *>(buf);
    size_t off = 0;
    while (off < len) {
        ssize_t n = recv(fd, p + off, len - off, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

class LocalHttpFixtureServer {
public:
    void setRoute(const std::string &path, const std::vector<uint8_t> &body,
                  const std::string &contentType = "application/octet-stream") {
        std::lock_guard<std::mutex> lk(mu_);
        routes_[path] = {body, contentType};
    }

    bool start() {
        listenFd_ = socket(AF_INET, SOCK_STREAM, 0);
        if (listenFd_ < 0) return false;
        int one = 1;
        setsockopt(listenFd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr {};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (bind(listenFd_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) return false;
        socklen_t alen = sizeof(addr);
        if (getsockname(listenFd_, reinterpret_cast<sockaddr *>(&addr), &alen) != 0) return false;
        port_ = ntohs(addr.sin_port);
        if (listen(listenFd_, 16) != 0) return false;
        th_ = std::thread([this]() { loop(); });
        return true;
    }

    std::string baseUrl() const {
        return "http://127.0.0.1:" + std::to_string(port_);
    }

    void stop() {
        stop_.store(true, std::memory_order_release);
        if (th_.joinable()) {
            th_.join();
        }
        if (listenFd_ >= 0) {
            close(listenFd_);
            listenFd_ = -1;
        }
    }

    ~LocalHttpFixtureServer() {
        stop();
    }

private:
    struct Route {
        std::vector<uint8_t> body;
        std::string contentType;
    };

    static size_t parseContentLength(const std::string &headers) {
        size_t pos = 0;
        while (pos < headers.size()) {
            size_t eol = headers.find("\r\n", pos);
            std::string line = (eol == std::string::npos) ? headers.substr(pos) : headers.substr(pos, eol - pos);
            const char *kPrefix = "content-length:";
            const size_t kPrefixLen = 15;
            if (line.size() >= kPrefixLen && strncasecmp(line.c_str(), kPrefix, kPrefixLen) == 0) {
                const char *v = line.c_str() + kPrefixLen;
                while (*v == ' ' || *v == '\t') ++v;
                unsigned long long parsed = strtoull(v, nullptr, 10);
                return static_cast<size_t>(std::min<unsigned long long>(parsed, 1024ULL * 1024ULL));
            }
            if (eol == std::string::npos) break;
            pos = eol + 2;
        }
        return 0;
    }

    void loop() {
        const int lfd = listenFd_;
        while (!stop_.load(std::memory_order_acquire)) {
            pollfd pfd {lfd, POLLIN, 0};
            int pr = poll(&pfd, 1, 50);
            if (pr <= 0) continue;
            int cfd = accept(lfd, nullptr, nullptr);
            if (cfd < 0) continue;
            int one = 1;
            setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
            std::string req;
            char buf[2048];
            size_t headerEnd = std::string::npos;
            while (headerEnd == std::string::npos && req.size() < 16384) {
                ssize_t n = recv(cfd, buf, sizeof(buf), 0);
                if (n <= 0) break;
                req.append(buf, static_cast<size_t>(n));
                headerEnd = req.find("\r\n\r\n");
            }
            if (headerEnd != std::string::npos) {
                size_t contentLen = parseContentLength(req.substr(0, headerEnd));
                size_t totalNeeded = headerEnd + 4 + contentLen;
                while (req.size() < totalNeeded && req.size() < 256 * 1024) {
                    ssize_t n = recv(cfd, buf, sizeof(buf), 0);
                    if (n <= 0) break;
                    req.append(buf, static_cast<size_t>(n));
                }
            }
            std::string path = "/";
            size_t sp1 = req.find(' ');
            if (sp1 != std::string::npos) {
                size_t sp2 = req.find(' ', sp1 + 1);
                if (sp2 != std::string::npos) {
                    path = req.substr(sp1 + 1, sp2 - sp1 - 1);
                }
            }
            Route route;
            bool found = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                auto it = routes_.find(path);
                if (it != routes_.end()) {
                    route = it->second;
                    found = true;
                }
            }
            if (!found) {
                const char *notFound = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                writeAll(cfd, notFound, strlen(notFound));
            } else {
                std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: " + route.contentType +
                                  "\r\nContent-Length: " + std::to_string(route.body.size()) +
                                  "\r\nConnection: close\r\n\r\n";
                writeAll(cfd, hdr.data(), hdr.size());
                if (!route.body.empty()) {
                    writeAll(cfd, route.body.data(), route.body.size());
                }
            }
            close(cfd);
        }
    }

    int listenFd_ = -1;
    uint16_t port_ = 0;
    std::atomic<bool> stop_{false};
    std::mutex mu_;
    std::unordered_map<std::string, Route> routes_;
    std::thread th_;
};

enum class DecryptFaultMode {
    None = 0,
    DropFirstBatchSocket = 1,
    StallFirstBatchPastTimeout = 2,
    DropAllBatchSockets = 3,
    NoSessionOnce = 4,
    CryptoRejectMinus42580 = 5,
    DropFirstStatusSocket = 6,
    DropAllStatusSockets = 7,
    StatusDecryptDisabled = 8,
    MalformedZeroSessionSpc = 9,
};

class MockCoreFpServer {
public:
    explicit MockCoreFpServer(std::string sockPath) : sockPath_(std::move(sockPath)) {}

    void setFaultMode(DecryptFaultMode mode) {
        faultMode_.store(static_cast<int>(mode), std::memory_order_release);
        decryptBatchCalls_.store(0, std::memory_order_release);
        statusCalls_.store(0, std::memory_order_release);
    }

    uint32_t maxObservedBatchSamples() const {
        return maxBatchSamples_.load(std::memory_order_acquire);
    }

    uint32_t decryptBatchCalls() const {
        return decryptBatchCalls_.load(std::memory_order_acquire);
    }

    uint32_t statusCalls() const {
        return statusCalls_.load(std::memory_order_acquire);
    }

    uint32_t genMovieIdCalls() const {
        return genMovieIdCalls_.load(std::memory_order_acquire);
    }

    bool start() {
        listenFd_ = socket(AF_UNIX, SOCK_STREAM, 0);
        if (listenFd_ < 0) return false;
        unlink(sockPath_.c_str());
        sockaddr_un addr {};
        addr.sun_family = AF_UNIX;
        assert(sockPath_.size() < sizeof(addr.sun_path));
        memcpy(addr.sun_path, sockPath_.c_str(), sockPath_.size() + 1);
        if (bind(listenFd_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) return false;
        if (listen(listenFd_, 16) != 0) return false;
        th_ = std::thread([this]() { loop(); });
        return true;
    }

    void stop() {
        stop_.store(true, std::memory_order_release);
        if (th_.joinable()) {
            th_.join();
        }
        if (listenFd_ >= 0) {
            close(listenFd_);
            listenFd_ = -1;
            unlink(sockPath_.c_str());
        }
    }

    ~MockCoreFpServer() {
        stop();
    }

private:
    void loop() {
        const int lfd = listenFd_;
        uint32_t nextSid = 10;
        while (!stop_.load(std::memory_order_acquire)) {
            pollfd pfd {lfd, POLLIN, 0};
            if (poll(&pfd, 1, 50) <= 0) continue;
            int cfd = accept(lfd, nullptr, nullptr);
            if (cfd < 0) continue;
            int one = 1;
            setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));

            CoreFpHdr req {};
            if (!readAll(cfd, &req, sizeof(req)) || req.magic != kCoreFpMagic || req.version != kCoreFpVersion) {
                close(cfd);
                continue;
            }
            std::vector<uint8_t> body(req.payload_len);
            if (req.payload_len > 0 && !readAll(cfd, body.data(), req.payload_len)) {
                close(cfd);
                continue;
            }

            CoreFpHdr resp {};
            resp.magic = kCoreFpMagic;
            resp.version = kCoreFpVersion;
            resp.opcode = req.opcode;
            resp.status = kStatusOk;
            resp.session_id = req.session_id;
            std::vector<uint8_t> out;

            if (req.opcode == kOpStatus) {
                uint32_t stIdx = statusCalls_.fetch_add(1, std::memory_order_acq_rel);
                auto mode = static_cast<DecryptFaultMode>(faultMode_.load(std::memory_order_acquire));
                if ((mode == DecryptFaultMode::DropFirstStatusSocket && stIdx == 0) ||
                    mode == DecryptFaultMode::DropAllStatusSockets) {
                    close(cfd);
                    continue;
                }
                const char *js = (mode == DecryptFaultMode::StatusDecryptDisabled)
                                     ? "{\"state\":\"not_configured\",\"apple_modules\":{\"kd_fps_decrypt\":false}}"
                                     : "{\"state\":\"ready\",\"apple_modules\":{\"kd_fps_decrypt\":true}}";
                out.assign(js, js + strlen(js));
            } else if (req.opcode == kOpKdGenMovieId) {
                genMovieIdCalls_.fetch_add(1, std::memory_order_acq_rel);
                resp.session_id = ++nextSid;
            } else if (req.opcode == kOpKdGenSpc) {
                auto mode = static_cast<DecryptFaultMode>(faultMode_.load(std::memory_order_acquire));
                resp.session_id = (mode == DecryptFaultMode::MalformedZeroSessionSpc) ? 0u : ++nextSid;
                const char *spc = "FAKE_SPC_PAYLOAD";
                out.assign(spc, spc + strlen(spc));
            } else if (req.opcode == kOpKdProcessCkc) {
                resp.session_id = ++nextSid;
            } else if (req.opcode == kOpKdDecryptBatch) {
                uint32_t callIdx = decryptBatchCalls_.fetch_add(1, std::memory_order_acq_rel);
                auto mode = static_cast<DecryptFaultMode>(faultMode_.load(std::memory_order_acquire));
                if ((mode == DecryptFaultMode::DropFirstBatchSocket && callIdx == 0) ||
                    mode == DecryptFaultMode::DropAllBatchSockets) {
                    // Simulate transient socket disconnect / EOF (!r.transportOk).
                    close(cfd);
                    continue;
                }
                if (mode == DecryptFaultMode::StallFirstBatchPastTimeout && callIdx == 0) {
                    // Stall past cfg.ipcTimeoutSec (0.12s) so real SO_RCVTIMEO triggers EAGAIN.
                    usleep(260000);
                    close(cfd);
                    continue;
                }
                if (mode == DecryptFaultMode::NoSessionOnce && callIdx == 0) {
                    resp.status = kStatusNoSession;
                    resp.payload_len = 0;
                    writeAll(cfd, &resp, sizeof(resp));
                    close(cfd);
                    continue;
                }
                if (mode == DecryptFaultMode::CryptoRejectMinus42580) {
                    resp.status = kStatusCryptoFailed;
                    int32_t rc = -42580;
                    uint32_t idx = 0;
                    out.resize(8);
                    memcpy(out.data(), &rc, 4);
                    memcpy(out.data() + 4, &idx, 4);
                    resp.payload_len = static_cast<uint32_t>(out.size());
                    writeAll(cfd, &resp, sizeof(resp));
                    writeAll(cfd, out.data(), out.size());
                    close(cfd);
                    continue;
                }

                assert(body.size() >= 8);
                uint32_t count = getLE32(body.data() + 4);
                uint32_t prevMax = maxBatchSamples_.load(std::memory_order_relaxed);
                while (count > prevMax &&
                       !maxBatchSamples_.compare_exchange_weak(prevMax, count, std::memory_order_acq_rel)) {
                }
                size_t off = 8;
                for (uint32_t i = 0; i < count; ++i) {
                    assert(off + 4 <= body.size());
                    uint32_t slen = getLE32(body.data() + off);
                    off += 4;
                    assert(slen >= 16 && off + slen <= body.size());
                    putLE32(out, slen);
                    // Preserve 16-byte clear leader, XOR payload bytes with 0x5A.
                    for (uint32_t k = 0; k < 16; ++k) {
                        out.push_back(body[off + k]);
                    }
                    for (uint32_t k = 16; k < slen; ++k) {
                        out.push_back(static_cast<uint8_t>(body[off + k] ^ 0x5Au));
                    }
                    off += slen;
                }
            } else if (req.opcode == kOpKdDestroyMovieId ||
                       req.opcode == kOpKdDestroyExchange ||
                       req.opcode == kOpKdDestroyDecrypt) {
                resp.status = kStatusOk;
            }

            resp.payload_len = static_cast<uint32_t>(out.size());
            writeAll(cfd, &resp, sizeof(resp));
            if (!out.empty()) {
                writeAll(cfd, out.data(), out.size());
            }
            close(cfd);
        }
    }

    std::string sockPath_;
    int listenFd_ = -1;
    std::atomic<bool> stop_{false};
    std::atomic<int> faultMode_{0};
    std::atomic<uint32_t> maxBatchSamples_{0};
    std::atomic<uint32_t> decryptBatchCalls_{0};
    std::atomic<uint32_t> statusCalls_{0};
    std::atomic<uint32_t> genMovieIdCalls_{0};
    std::thread th_;
};

unixnu::music::EmeStateSnapshot waitForTerminalState(unixnu::music::MusicFairPlayController &ctrl,
                                                     const std::string &expectedAdamId,
                                                     double timeoutSec = 8.0) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(timeoutSec);
    unixnu::music::EmeStateSnapshot st;
    while (std::chrono::steady_clock::now() < deadline) {
        st = ctrl.getState();
        if (st.adamId == expectedAdamId &&
            (st.playbackState == "playing" || st.playbackState == "paused" || st.playbackState == "error")) {
            return st;
        }
        usleep(20000);
    }
    return ctrl.getState();
}

} // namespace

int main() {
    using unixnu::music::FairPlayConfig;
    using unixnu::music::FairPlayTrackRequest;
    using unixnu::music::MusicFairPlayController;
    using unixnu::music::isFairPlayFallbackWorthyError;

    // 1. Error classification contract: transient IPC errors, stale helper sessions, and zero-status
    //    `:0` strings must NOT permanently tear down FairPlay, whereas genuine crypto rejections must.
    assert(!isFairPlayFallbackWorthyError("corefp_ipc_err:kd_decrypt_batch"));
    assert(!isFairPlayFallbackWorthyError("corefp_ipc_err:kd_gen_movie_id"));
    assert(!isFairPlayFallbackWorthyError("corefp_no_session:kd_decrypt_batch"));
    assert(!isFairPlayFallbackWorthyError("kd_decrypt_batch_failed:0"));
    assert(!isFairPlayFallbackWorthyError("kd_gen_spc_failed:0"));
    assert(isFairPlayFallbackWorthyError("kd_decrypt_batch_failed:-42580"));
    assert(isFairPlayFallbackWorthyError("kd_gen_spc_failed:status_5"));
    assert(isFairPlayFallbackWorthyError("kd_process_ckc_failed:-42584"));

    // 2. Spin up hermetic localhost HLS/fMP4 HTTP server + AF_UNIX mock CoreFP server.
    char tmpDirTpl[] = "/tmp/uxfp-XXXXXX";
    char *tmpDir = mkdtemp(tmpDirTpl);
    assert(tmpDir != nullptr);
    std::string dirStr(tmpDir);
    std::string sockPath = dirStr + "/cfp.sock";
    std::string logPath = dirStr + "/fp.log";

    LocalHttpFixtureServer http;
    std::vector<uint8_t> certBytes(32, 0x30);
    std::string ksmJson = "{\"ckc\":\"Q0tDX1RFU1RfQllURVM=\"}";
    std::vector<uint8_t> initSeg = buildCbcsAacInitSegment();
    // 150 encrypted samples (>= 16 B) + 2 short clear samples (< 16 B) => 3 batches of <= 64 samples.
    std::vector<uint8_t> mediaSeg = buildFmp4MediaSegment(150, 2);

    http.setRoute("/cert.bin", certBytes);
    http.setRoute("/ksm", std::vector<uint8_t>(ksmJson.begin(), ksmJson.end()), "application/json");
    http.setRoute("/init.mp4", initSeg, "video/mp4");
    http.setRoute("/seg0.m4s", mediaSeg, "video/iso.segment");
    assert(http.start());

    std::string m3u8 =
        "#EXTM3U\n"
        "#EXT-X-VERSION:7\n"
        "#EXT-X-TARGETDURATION:6\n"
        "#EXT-X-MAP:URI=\"init.mp4\"\n"
        "#EXT-X-KEY:METHOD=SAMPLE-AES,URI=\"skd://itunes.apple.com/p6852120355/c6\","
        "KEYFORMAT=\"com.apple.streamingkeydelivery\",KEYFORMATVERSIONS=\"1\"\n"
        "#EXTINF:6.000,\n"
        "seg0.m4s\n"
        "#EXT-X-ENDLIST\n";
    http.setRoute("/track.m3u8", std::vector<uint8_t>(m3u8.begin(), m3u8.end()), "application/vnd.apple.mpegurl");

    MockCoreFpServer corefp(sockPath);
    assert(corefp.start());

    // 2b. Cold-boot OP_STATUS probe must retry once on transient socket drop, while returning
    //     false without retry when helper authoritatively reports kd_fps_decrypt=false.
    corefp.setFaultMode(DecryptFaultMode::DropFirstStatusSocket);
    assert(unixnu::music::probeCoreFpFairPlayAvailable(sockPath, 0.15));
    assert(corefp.statusCalls() == 2);
    corefp.setFaultMode(DecryptFaultMode::StatusDecryptDisabled);
    assert(!unixnu::music::probeCoreFpFairPlayAvailable(sockPath, 0.15));
    assert(corefp.statusCalls() == 1);
    corefp.setFaultMode(DecryptFaultMode::None);

    FairPlayConfig cfg;
    cfg.corefpSocketPath = sockPath;
    cfg.logPath = logPath;
    cfg.testCertUrl = http.baseUrl() + "/cert.bin";
    cfg.testKsmHttpUrl = http.baseUrl() + "/ksm";
    cfg.ipcTimeoutSec = 0.12;
    cfg.disableAudioOutputForTesting = true;

    MusicFairPlayController ctrl(cfg);
    ctrl.setAppFinishedLaunching(true);

    FairPlayTrackRequest req;
    req.adamId = "6852120355";
    req.hlsUrl = http.baseUrl() + "/track.m3u8";
    req.play = true;
    req.volume = 1.0;

    // 3. Cold-boot transient IPC drop on first KD_DECRYPT_BATCH must recover via 1-shot retry
    //    and enforce <= 64 samples per IPC batch.
    req.adamId = "6852120355";
    corefp.setFaultMode(DecryptFaultMode::DropFirstBatchSocket);
    ctrl.loadPlay(req);
    auto st1 = waitForTerminalState(ctrl, req.adamId);
    assert(st1.playbackState == "playing");
    assert(st1.error.empty());
    assert(ctrl.decryptedSamplesCountForTesting() == 150);
    assert(ctrl.enqueuedSamplesCountForTesting() == 152);
    assert(corefp.maxObservedBatchSamples() <= 64);
    assert(corefp.decryptBatchCalls() == 4); // 1 dropped + 3 succeeded (64 + 64 + 22)

    // 3b. Real SO_RCVTIMEO stall past cfg.ipcTimeoutSec on first batch must also recover cleanly.
    req.adamId = "6852120356";
    corefp.setFaultMode(DecryptFaultMode::StallFirstBatchPastTimeout);
    ctrl.loadPlay(req);
    auto st1b = waitForTerminalState(ctrl, req.adamId);
    assert(st1b.playbackState == "playing");
    assert(st1b.error.empty());
    assert(corefp.decryptBatchCalls() == 4); // 1 timed out + 3 succeeded

    // 4. Sustained CoreFP IPC drop must surface transient `corefp_ipc_err:kd_decrypt_batch`
    //    (NOT `kd_decrypt_batch_failed:0`) and must NOT be classified as fallback-worthy.
    req.adamId = "6852120357";
    corefp.setFaultMode(DecryptFaultMode::DropAllBatchSockets);
    ctrl.loadPlay(req);
    auto st2 = waitForTerminalState(ctrl, req.adamId);
    assert(st2.playbackState == "error");
    assert(st2.error == "corefp_ipc_err:kd_decrypt_batch");
    assert(!isFairPlayFallbackWorthyError(st2.error));

    // 5. Helper restart mid-session (`COREFP_STATUS_NO_SESSION`) must clear cached key sessions,
    //    surface transient `corefp_no_session:kd_decrypt_batch`, and recover cleanly on next loadPlay.
    uint32_t movieCallsBefore = corefp.genMovieIdCalls();
    req.adamId = "6852120358";
    corefp.setFaultMode(DecryptFaultMode::NoSessionOnce);
    ctrl.loadPlay(req);
    auto st3 = waitForTerminalState(ctrl, req.adamId);
    assert(st3.playbackState == "error");
    assert(st3.error == "corefp_no_session:kd_decrypt_batch");
    assert(!isFairPlayFallbackWorthyError(st3.error));
    assert(ctrl.cachedKeyCountForTesting() == 0);

    req.adamId = "6852120359";
    corefp.setFaultMode(DecryptFaultMode::None);
    ctrl.loadPlay(req);
    auto st4 = waitForTerminalState(ctrl, req.adamId);
    assert(st4.playbackState == "playing");
    assert(corefp.genMovieIdCalls() == movieCallsBefore + 1);

    // 6. Genuine FairPlay crypto failure (`rc = -42580`) must remain fallback-worthy.
    req.adamId = "6852120360";
    corefp.setFaultMode(DecryptFaultMode::CryptoRejectMinus42580);
    ctrl.loadPlay(req);
    auto st5 = waitForTerminalState(ctrl, req.adamId);
    assert(st5.playbackState == "error");
    assert(st5.error == "kd_decrypt_batch_failed:-42580");
    assert(isFairPlayFallbackWorthyError(st5.error));

    // 6b. Malformed kStatusOk reply (session_id == 0 with non-empty SPC payload) must report
    //     `kd_gen_spc_failed:invalid_reply` instead of misparsing SPC bytes as int32_t rc.
    req.adamId = "6852120361";
    corefp.setFaultMode(DecryptFaultMode::MalformedZeroSessionSpc);
    ctrl.loadPlay(req);
    auto st5b = waitForTerminalState(ctrl, req.adamId);
    assert(st5b.playbackState == "error");
    assert(st5b.error == "kd_gen_spc_failed:invalid_reply");
    assert(isFairPlayFallbackWorthyError(st5b.error));

    // 6c. Delayed Warmup running during a transient CoreFP socket outage after an early LoadPlay
    //     error must NEVER overwrite `snapshot.authorized = false` (which would permanently wedge
    //     MusicBridge's 10s shouldResendLoad recovery).
    req.adamId = "6852120362";
    corefp.setFaultMode(DecryptFaultMode::DropAllBatchSockets);
    ctrl.loadPlay(req);
    auto st5c = waitForTerminalState(ctrl, req.adamId);
    assert(st5c.playbackState == "error");
    assert(st5c.authorized);
    corefp.setFaultMode(DecryptFaultMode::DropAllStatusSockets);
    ctrl.warmup();
    auto warmDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (corefp.statusCalls() < 2 && std::chrono::steady_clock::now() < warmDeadline) {
        usleep(15000);
    }
    usleep(30000);
    auto stAfterWarmup = ctrl.getState();
    assert(stAfterWarmup.authorized);

    // 7. MusicBridge Widevine host presence check & non-transient FairPlay resend suppression.
    std::string fakeChrome = dirStr + "/fake-chrome";
    int ffd = open(fakeChrome.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
    assert(ffd >= 0);
    close(ffd);
    assert(unixnu_music_bridge_is_widevine_host_available_for_testing(nullptr, "/nonexistent/Google Chrome") == 0);
    assert(unixnu_music_bridge_is_widevine_host_available_for_testing("", dirStr.c_str()) == 0); // directory +x must be rejected
    assert(unixnu_music_bridge_is_widevine_host_available_for_testing("", fakeChrome.c_str()) == 0); // 0644 non-executable
    assert(chmod(fakeChrome.c_str(), 0755) == 0);
    assert(unixnu_music_bridge_is_widevine_host_available_for_testing("", fakeChrome.c_str()) == 1); // 0755 regular executable
    assert(unixnu_music_bridge_is_widevine_host_available_for_testing("http://127.0.0.1:9222", "/nonexistent/Google Chrome") == 1);
    unlink(fakeChrome.c_str());

    assert(unixnu_music_bridge_should_suppress_fairplay_resend_for_testing(1, 1, "corefp_ipc_err:kd_decrypt_batch") == 0);
    assert(unixnu_music_bridge_should_suppress_fairplay_resend_for_testing(1, 1, "corefp_no_session:kd_decrypt_batch") == 0);
    assert(unixnu_music_bridge_should_suppress_fairplay_resend_for_testing(1, 1, "http_err:timed out") == 0);
    assert(unixnu_music_bridge_should_suppress_fairplay_resend_for_testing(1, 1, "kd_decrypt_batch_failed:-42580") == 1);
    assert(unixnu_music_bridge_should_suppress_fairplay_resend_for_testing(1, 1, "ksm_fail_proto1_lease2_st-1002_ft0") == 1);
    assert(unixnu_music_bridge_should_suppress_fairplay_resend_for_testing(1, 2, "kd_decrypt_batch_failed:-42580") == 0);
    assert(unixnu_music_bridge_should_suppress_fairplay_resend_for_testing(0, 1, "kd_decrypt_batch_failed:-42580") == 0);

    // Startup backend selection policy (0=Auto, 1=FairPlayStrict, 2=WidevineOnly):
    assert(unixnu_music_bridge_should_select_fairplay_for_testing(0, 0, 0) == 1); // Auto + CoreFP down + no Chrome -> keep FairPlay
    assert(unixnu_music_bridge_should_select_fairplay_for_testing(0, 0, 1) == 0); // Auto + CoreFP absent + Chrome present -> Widevine
    assert(unixnu_music_bridge_should_select_fairplay_for_testing(0, 1, 1) == 1); // Auto + CoreFP ready + Chrome present -> FairPlay
    assert(unixnu_music_bridge_should_select_fairplay_for_testing(1, 0, 1) == 1); // FairPlayStrict -> always FairPlay
    assert(unixnu_music_bridge_should_select_fairplay_for_testing(2, 1, 0) == 0); // WidevineOnly -> always Widevine

    ctrl.shutdown();
    corefp.stop();
    http.stop();
    unlink(logPath.c_str());
    unlink((logPath + ".old").c_str());
    assert(rmdir(dirStr.c_str()) == 0);
    printf("PASS: music_bridge_fairplay_host_test\n");
    return 0;
}
