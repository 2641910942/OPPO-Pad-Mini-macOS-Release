// SPDX-License-Identifier: BSD-2-Clause-Patent
// opd-face-worker — Ephemeral, on-demand MNN 2.9.2 face inference worker for OPPO Pad Mini (OPD2515).
//
// Zero idle RAM / zero background CPU / zero kernel changes:
//   - Spawned ONLY during an active lockscreen wake scan (--mode auth) or active Face ID enrollment
//     session (--mode enroll-ipc), and exits immediately upon completion/cancel/EOF so the OS
//     reclaims 100% of MNN model memory (~140 MB) and worker threads.
//
// Security:
//   - In --mode auth, connects to ~/Library/OPDCamera/face-bridge.sock and MUTUALLY authenticates
//     the listening server via LOCAL_PEERTOKEN + proc_pidpath_audittoken() before sending any
//     request or accepting any frames (preventing local socket spoofing).

#include <bsm/libbsm.h>
#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <sys/socket.h>
#include <sys/ucred.h>
#include <sys/un.h>
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../OPDCamera/OPDCameraFaceBridgeProto.h"
#include "../OPDUnlock/OPDIdleDisplayStatus.h"
#include "OPDFaceEngine.h"

using namespace opd_face;
using namespace opd_cam_face_bridge;

namespace {

using SteadyClock = std::chrono::steady_clock;

// Dedicated protocol JSON output stream isolated from STDOUT_FILENO so third-party
// library diagnostics (e.g., MNN CPU feature prints to stdout) can NEVER corrupt IPC JSON.
FILE *gIpcOut = nullptr;

__attribute__((format(printf, 1, 2)))
void ipcPrintf(const char *fmt, ...) {
    FILE *out = gIpcOut ? gIpcOut : stdout;
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(out, fmt, ap);
    va_end(ap);
    std::fflush(out);
}

double elapsedMs(SteadyClock::time_point t0) {
    return std::chrono::duration<double, std::milli>(SteadyClock::now() - t0).count();
}

std::string jsonEscape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 4u);
    for (char c : s) {
        if (c == '"' || c == '\\') {
            out.push_back('\\');
            out.push_back(c);
        } else if (static_cast<unsigned char>(c) >= 0x20u) {
            out.push_back(c);
        }
    }
    return out;
}

bool readExactFd(int fd, void *buf, size_t len) {
    uint8_t *p = static_cast<uint8_t *>(buf);
    size_t off = 0;
    while (off < len) {
        ssize_t n = read(fd, p + off, len - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

bool writeExactFd(int fd, const void *buf, size_t len) {
    const uint8_t *p = static_cast<const uint8_t *>(buf);
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, p + off, len - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

std::string floatsToHex(const float *vals, size_t count) {
    static constexpr char kHex[] = "0123456789abcdef";
    const uint8_t *bytes = reinterpret_cast<const uint8_t *>(vals);
    const size_t nBytes = count * sizeof(float);
    std::string out;
    out.reserve(nBytes * 2u);
    for (size_t i = 0; i < nBytes; ++i) {
        out.push_back(kHex[(bytes[i] >> 4) & 0x0fu]);
        out.push_back(kHex[bytes[i] & 0x0fu]);
    }
    return out;
}

bool verifyBridgeServerPeer(int fd, const std::string &expectedUser, uint32_t expectedUid) {
    pid_t pid = -1;
    socklen_t plen = sizeof(pid);
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &pid, &plen) != 0 || pid <= 1) return false;

    struct xucred cred = {};
    socklen_t clen = sizeof(cred);
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERCRED, &cred, &clen) != 0 ||
        cred.cr_version != XUCRED_VERSION) return false;

    audit_token_t tok = {};
    socklen_t tlen = sizeof(tok);
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERTOKEN, &tok, &tlen) != 0 ||
        tlen != sizeof(tok) || audit_token_to_pid(tok) != pid ||
        audit_token_to_euid(tok) != cred.cr_uid) return false;

    char pathBuf[PROC_PIDPATHINFO_MAXSIZE] = {};
    if (proc_pidpath_audittoken(&tok, pathBuf, sizeof(pathBuf)) <= 0) return false;

    return peerIsTrustedCameraExtension(static_cast<uint32_t>(cred.cr_uid),
                                        expectedUid,
                                        std::string(pathBuf),
                                        expectedUser);
}

int runAuthMode(const FaceEngineConfig &cfg,
                const std::string &tplPath,
                const std::string &targetUser,
                bool hasDisplayRot,
                uint32_t displayRotDeg,
                bool requireLive,
                float cosThresh,
                float liveThresh,
                uint32_t timeoutMs,
                uint32_t detEdge) {
    const auto tStart = SteadyClock::now();

    std::vector<FaceEmbedding> enrolled;
    if (!loadTemplatesFile(tplPath, enrolled) || enrolled.empty()) {
        ipcPrintf("{\"ok\":false,\"verdict\":\"no_templates\",\"elapsedMs\":%.1f}\n", elapsedMs(tStart));
        return 1;
    }

    if (!isSafeUnixUsername(targetUser)) {
        ipcPrintf("{\"ok\":false,\"verdict\":\"invalid_user\",\"elapsedMs\":%.1f}\n", elapsedMs(tStart));
        return 1;
    }
    struct passwd *pw = getpwnam(targetUser.c_str());
    if (!pw || pw->pw_uid < 500u) {
        ipcPrintf("{\"ok\":false,\"verdict\":\"invalid_user\",\"elapsedMs\":%.1f}\n", elapsedMs(tStart));
        return 1;
    }
    const uint32_t expectedUid = static_cast<uint32_t>(pw->pw_uid);
    const std::string sockPath = bridgeSockPathForUser(targetUser);
    if (sockPath.empty() || sockPath.size() >= sizeof(sockaddr_un::sun_path)) {
        ipcPrintf("{\"ok\":false,\"verdict\":\"invalid_socket_path\",\"elapsedMs\":%.1f}\n", elapsedMs(tStart));
        return 1;
    }

    // Abort immediately before loading models or touching camera if screen is already OFF.
    opd_idle::Hardware hw0 = {};
    if (opd_idle::readHardware(hw0) && hw0.screenOff) {
        ipcPrintf("{\"ok\":false,\"verdict\":\"screen_off\",\"elapsedMs\":%.1f}\n", elapsedMs(tStart));
        return 0;
    }

    // Load MNN models BEFORE starting camera streaming so cold disk I/O never stalls
    // OPDCamera's socket writes into SO_SNDTIMEO or wastes camera power-on time.
    OPDFaceEngine eng;
    std::string initErr;
    if (!eng.init(cfg, &initErr)) {
        ipcPrintf("{\"ok\":false,\"verdict\":\"engine_init_failed\",\"detail\":\"%s\",\"elapsedMs\":%.1f}\n",
                  jsonEscape(initErr).c_str(), elapsedMs(tStart));
        return 1;
    }

    // Re-check screenOff after model load (~85ms) before powering on camera.
    if (opd_idle::readHardware(hw0) && hw0.screenOff) {
        ipcPrintf("{\"ok\":false,\"verdict\":\"screen_off\",\"elapsedMs\":%.1f}\n", elapsedMs(tStart));
        return 0;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        ipcPrintf("{\"ok\":false,\"verdict\":\"socket_error\",\"elapsedMs\":%.1f}\n", elapsedMs(tStart));
        return 1;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    struct timeval tv = { 2, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    int rcvBuf = 512 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof(rcvBuf));

    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    strlcpy(addr.sun_path, sockPath.c_str(), sizeof(addr.sun_path));
    if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        close(fd);
        ipcPrintf("{\"ok\":false,\"verdict\":\"bridge_unavailable\",\"elapsedMs\":%.1f}\n", elapsedMs(tStart));
        return 2;
    }

    struct FdGuard {
        int fd;
        ~FdGuard() { if (fd >= 0) close(fd); }
    } fdGuard{fd};

    // Mutual authentication: verify the server is genuinely OPDCamera.systemextension!
    if (!verifyBridgeServerPeer(fd, targetUser, expectedUid)) {
        ipcPrintf("{\"ok\":false,\"verdict\":\"bridge_untrusted_server\",\"elapsedMs\":%.1f}\n", elapsedMs(tStart));
        return 2;
    }

    BridgeRequest req = {};
    req.magic     = kReqMagic;
    req.version   = kProtoVersion;
    req.maxFrames = kMaxFrames;
    req.timeoutMs = std::min<uint32_t>(timeoutMs, kMaxSessionMs);
    req.detEdge   = detEdge;
    req.flags     = encodeDisplayRotFlags(hasDisplayRot, displayRotDeg);
    if (!writeExactFd(fd, &req, sizeof(req))) {
        ipcPrintf("{\"ok\":false,\"verdict\":\"bridge_write_failed\",\"elapsedMs\":%.1f}\n", elapsedMs(tStart));
        return 2;
    }

    FaceSessionConfig sessCfg;
    sessCfg.cosineThreshold    = cosThresh;
    sessCfg.livenessThreshold  = liveThresh;
    sessCfg.requireLiveness    = requireLive && eng.hasLiveness();
    sessCfg.requiredHits       = 2u;
    sessCfg.maxSpoofRejects    = 3u;
    sessCfg.maxMismatchRejects = 6u;
    sessCfg.timeoutMs          = timeoutMs;
    FaceAuthSession sess(sessCfg);

    std::vector<uint8_t> bgr;
    uint32_t frames = 0u;
    float bestCos = -1.0f;
    float bestLive = 0.0f;
    const char *verdictStr = "timeout";
    bool unlocked = false;

    while (true) {
        opd_idle::Hardware hw = {};
        if (opd_idle::readHardware(hw) && hw.screenOff) {
            verdictStr = "screen_off";
            break;
        }
        if (static_cast<uint64_t>(elapsedMs(tStart)) >= timeoutMs) {
            verdictStr = "timeout";
            break;
        }

        BridgeFrameHeader fhdr = {};
        if (!readExactFd(fd, &fhdr, sizeof(fhdr)) || fhdr.magic != kFrameMagic) {
            break;
        }
        if (fhdr.status != kStatusOk) {
            switch (fhdr.status) {
                case kStatusUnauthorized:  verdictStr = "bridge_unauthorized"; break;
                case kStatusNotLocked:     verdictStr = "not_locked"; break;
                case kStatusCameraBusy:    verdictStr = "camera_busy"; break;
                case kStatusScreenOff:     verdictStr = "screen_off"; break;
                case kStatusDone:          verdictStr = "timeout"; break;
                default:                   verdictStr = "hardware_error"; break;
            }
            break;
        }
        const size_t expectBytes = static_cast<size_t>(fhdr.width) * static_cast<size_t>(fhdr.height) * 3u;
        if (fhdr.width < 16u || fhdr.height < 16u || fhdr.width > 640u || fhdr.height > 640u ||
            fhdr.payloadBytes != expectBytes) {
            verdictStr = "protocol_error";
            break;
        }
        bgr.resize(expectBytes);
        if (!readExactFd(fd, bgr.data(), expectBytes)) {
            break;
        }
        frames++;

        // Skip initial dark un-converged AE frames (typically F1-F2 right after sensor power-on)
        if (frames <= 2u && fhdr.greenMean8 < 12u) {
            continue;
        }

        FaceAnalysisResult r;
        if (!eng.analyze(bgr.data(), static_cast<int>(fhdr.width), static_cast<int>(fhdr.height),
                         r, sessCfg.requireLiveness, true, 32.0f)) {
            continue;
        }

        FaceFrameObservation obs;
        obs.elapsedMs = static_cast<uint64_t>(elapsedMs(tStart));
        obs.hasFace   = (r.primaryIdx >= 0);
        if (obs.hasFace) {
            obs.detScore   = r.faces[static_cast<size_t>(r.primaryIdx)].score;
            obs.liveValid  = r.liveness.valid;
            obs.liveLabel  = r.liveness.labelIdx;
            obs.liveScore  = r.liveness.realScore;
            obs.embedValid = r.embedding.valid;
            if (r.embedding.valid) {
                obs.cosineSim = bestTemplateSimilarity(r.embedding, enrolled);
                if (obs.cosineSim > bestCos) bestCos = obs.cosineSim;
            }
            if (r.liveness.valid && r.liveness.realScore > bestLive) bestLive = r.liveness.realScore;
        }

        const FaceSessionVerdict v = sess.evaluate(obs);
        if (v == FaceSessionVerdict::Unlocked) {
            unlocked = true;
            verdictStr = "unlocked";
            break;
        } else if (v == FaceSessionVerdict::RejectedSpoof) {
            verdictStr = "spoof";
            break;
        } else if (v == FaceSessionVerdict::RejectedMismatch) {
            verdictStr = "mismatch";
            break;
        } else if (v == FaceSessionVerdict::TimedOut) {
            verdictStr = "timeout";
            break;
        }
    }

    // Close camera bridge BEFORE emitting stdout so camera power-down begins immediately.
    if (fdGuard.fd >= 0) {
        close(fdGuard.fd);
        fdGuard.fd = -1;
    }

    ipcPrintf("{\"ok\":%s,\"verdict\":\"%s\",\"frames\":%u,\"bestCos\":%.4f,\"bestLive\":%.4f,\"elapsedMs\":%.1f}\n",
              unlocked ? "true" : "false", verdictStr, frames, bestCos, bestLive, elapsedMs(tStart));
    return unlocked ? 0 : 1;
}

// Stdin frame header for --mode enroll-ipc
struct EnrollFrameHdr {
    uint32_t magic;  // 0x454E5246 ("ENRF")
    uint32_t width;
    uint32_t height;
    uint32_t flags;  // bit0: extractEmbedding (1 = yes)
};
constexpr uint32_t kEnrollFrameMagic = 0x454E5246u;

int runEnrollIpcMode(const FaceEngineConfig &cfg) {
    OPDFaceEngine eng;
    std::string initErr;
    if (!eng.init(cfg, &initErr)) {
        ipcPrintf("{\"ready\":false,\"error\":\"%s\"}\n", jsonEscape(initErr).c_str());
        return 1;
    }
    ipcPrintf("{\"ready\":true,\"liveness\":%s}\n", eng.hasLiveness() ? "true" : "false");

    std::vector<uint8_t> bgr;
    for (;;) {
        EnrollFrameHdr hdr = {};
        if (!readExactFd(STDIN_FILENO, &hdr, sizeof(hdr))) break;
        if (hdr.magic != kEnrollFrameMagic ||
            hdr.width < 16u || hdr.height < 16u || hdr.width > 640u || hdr.height > 640u) {
            ipcPrintf("{\"ok\":false,\"error\":\"bad_frame_header\"}\n");
            break;
        }
        const size_t nBytes = static_cast<size_t>(hdr.width) * static_cast<size_t>(hdr.height) * 3u;
        bgr.resize(nBytes);
        if (!readExactFd(STDIN_FILENO, bgr.data(), nBytes)) break;

        const bool wantEmbed = (hdr.flags & 1u) != 0u;
        FaceAnalysisResult r;
        const bool ok = eng.analyze(bgr.data(), static_cast<int>(hdr.width), static_cast<int>(hdr.height),
                                    r, eng.hasLiveness(), wantEmbed, 40.0f);
        if (!ok || r.primaryIdx < 0) {
            ipcPrintf("{\"ok\":true,\"hasFace\":false,\"faces\":%zu}\n", r.faces.size());
            continue;
        }

        const FaceBox &f = r.faces[static_cast<size_t>(r.primaryIdx)];
        const HeadPoseEstimate pose = estimateHeadPose5(f, static_cast<int>(hdr.width), static_cast<int>(hdr.height));
        const int sector = pose.valid ? classifyPoseRingSector(pose.yaw, pose.pitch) : -1;
        const std::string hexEmbed = (wantEmbed && r.embedding.valid)
                                         ? floatsToHex(r.embedding.v.data(), kSFaceEmbedDim)
                                         : std::string();

        ipcPrintf("{\"ok\":true,\"hasFace\":true,\"faces\":%zu,"
                  "\"detScore\":%.3f,\"yaw\":%.3f,\"pitch\":%.3f,\"rollDeg\":%.1f,"
                  "\"centerDist\":%.3f,\"faceSize\":%.3f,\"sector\":%d,"
                  "\"liveValid\":%s,\"liveLabel\":%d,\"liveScore\":%.4f,"
                  "\"embedValid\":%s,\"embedHex\":\"%s\"}\n",
                  r.faces.size(),
                  f.score, pose.yaw, pose.pitch, pose.rollDeg,
                  pose.centerDistNorm, pose.faceSizeRatio, sector,
                  r.liveness.valid ? "true" : "false",
                  r.liveness.labelIdx, r.liveness.realScore,
                  (wantEmbed && r.embedding.valid) ? "true" : "false",
                  hexEmbed.c_str());
    }
    return 0;
}

} // namespace

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);

    // Isolate protocol JSON stdout from any library diagnostics (MNN prints CPU feature
    // probe lines to STDOUT_FILENO during interpreter init, which would otherwise corrupt
    // line-delimited JSON IPC in both enroll-ipc and auth modes).
    int ipcFd = dup(STDOUT_FILENO);
    if (ipcFd >= 0) {
        (void)fcntl(ipcFd, F_SETFD, FD_CLOEXEC);
        gIpcOut = fdopen(ipcFd, "w");
        if (gIpcOut) {
            (void)dup2(STDERR_FILENO, STDOUT_FILENO);
        } else {
            close(ipcFd);
        }
    }

    std::string mode;
    std::string modelDir = "/Library/Application Support/org.unixnu.OPDFace/models";
    std::string tplPath;
    std::string targetUser = "macos";
    bool hasDisplayRot = false;
    uint32_t displayRotDeg = 0u;
    int threads = 4;
    bool requireLive = true;
    float cosThresh = kDefaultCosineThresh;
    float liveThresh = kDefaultLivenessThresh;
    uint32_t timeoutMs = 3500u;
    uint32_t detEdge = kDefaultDetEdge;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--mode" && i + 1 < argc) mode = argv[++i];
        else if (a == "--models" && i + 1 < argc) modelDir = argv[++i];
        else if (a == "--templates" && i + 1 < argc) tplPath = argv[++i];
        else if (a == "--user" && i + 1 < argc) targetUser = argv[++i];
        else if (a == "--display-rot" && i + 1 < argc) {
            hasDisplayRot = true;
            displayRotDeg = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        }
        else if (a == "--threads" && i + 1 < argc) threads = std::atoi(argv[++i]);
        else if (a == "--require-live" && i + 1 < argc) requireLive = (std::atoi(argv[++i]) != 0);
        else if (a == "--cos-thresh" && i + 1 < argc) cosThresh = std::strtof(argv[++i], nullptr);
        else if (a == "--live-thresh" && i + 1 < argc) liveThresh = std::strtof(argv[++i], nullptr);
        else if (a == "--timeout-ms" && i + 1 < argc) timeoutMs = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        else if (a == "--det-edge" && i + 1 < argc) detEdge = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
    }

    FaceEngineConfig cfg;
    cfg.yunetPath    = modelDir + "/yunet.mnn";
    cfg.sfacePath    = modelDir + "/sface.mnn";
    cfg.livenessPath = requireLive ? (modelDir + "/minifasnet.mnn") : "";
    cfg.numThreads   = threads;
    cfg.lowPrecision = false;

    if (mode == "auth") {
        return runAuthMode(cfg, tplPath, targetUser, hasDisplayRot, displayRotDeg,
                           requireLive, cosThresh, liveThresh, timeoutMs, detEdge);
    }
    if (mode == "enroll-ipc") {
        return runEnrollIpcMode(cfg);
    }
    std::fprintf(stderr, "Usage: %s --mode <auth|enroll-ipc> --models <dir> [--templates <path>] [--user <name>]\n", argv[0]);
    return 1;
}
