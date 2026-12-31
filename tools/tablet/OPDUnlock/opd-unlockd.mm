// SPDX-License-Identifier: BSD-2-Clause-Patent
// opd-unlockd — Root LaunchDaemon for OPPO Pad Mini (OPD2515) PIN & Pattern Unlock.
// Owns 0600 root:wheel vault.json + lockout.json, root HID kDevControl (0x27c6:0x9969)
// trackpad<->touch lockscreen guard, and Unix domain socket IPC (/var/run/org.unixnu.opdunlock.sock).
// Who may do what goes by the user and the program of the other side (LOCAL_PEERCRED, LOCAL_PEERTOKEN);
// what that gives and what it does not: peerRights() in OPDUnlockCore.h.

#import <Foundation/Foundation.h>
#import <SystemConfiguration/SystemConfiguration.h>
#import <CoreGraphics/CGSession.h>
#import <IOKit/IOKitLib.h>
#import <os/log.h>
#include <dlfcn.h>
#include <libproc.h>
#include <mach/mach_time.h>
#include <bsm/libbsm.h>
#include <notify.h>
#include "OPDCurtainPolicy.h"
#include "OPDIdleDisplayMonitor.h"
#include "OPDIdleDisplayPreferences.h"
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <spawn.h>
#include <sys/proc.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/ucred.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <atomic>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "OPDAudioSpinGuard.h"
#include "OPDIdleDisplayStatus.h"
#include "OPDUnlockCore.h"
#include "OPDUnlockSystem.h"

extern char **environ;

using namespace opd_unlock;
using namespace opd_unlock_sys;

namespace {

std::mutex gStateMutex;
HidTouchModeGuard gHidGuard;
RamFaceSession gFaceRamSession;
std::mutex gFaceWorkerMutex;
pid_t gActiveFaceWorkerPid = -1;
bool gFaceAuthInProgress = false;
bool gFaceCancelRequested = false;
volatile sig_atomic_t gRunning = 1;

// Plan B Hybrid Dual-Track Curtain Lock state + zero-polling PROC_EXIT crash watchdog.
// Lock ordering invariant: NEVER dispatch_sync onto gCurtainWatchdogQueue while holding gStateMutex!
std::mutex gCurtainMutex;
opd_curtain::CurtainPolicy gCurtainPolicy;
dispatch_queue_t gCurtainWatchdogQueue = nullptr;
dispatch_source_t gCurtainWatchdogSrc = nullptr;
std::atomic<uint64_t> gCurtainWatchdogGen{0ULL};

inline uint64_t monoRawMs() {
    return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1000000ULL;
}

uint64_t procBirthUs(pid_t pid, uid_t expectedUid, const char *expectedPath) {
    if (pid <= 1) return 0ULL;
    struct proc_bsdinfo bi = {};
    if (proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &bi, sizeof(bi)) != static_cast<int>(sizeof(bi))) return 0ULL;
    if (bi.pbi_uid != expectedUid || bi.pbi_status == SZOMB) return 0ULL;
    if (expectedPath) {
        char pathBuf[PROC_PIDPATHINFO_MAXSIZE] = {};
        if (proc_pidpath(pid, pathBuf, sizeof(pathBuf)) <= 0 || std::strcmp(pathBuf, expectedPath) != 0) {
            return 0ULL;
        }
    }
    return static_cast<uint64_t>(bi.pbi_start_tvsec) * 1000000ULL +
           static_cast<uint64_t>(bi.pbi_start_tvusec);
}

void writeCurtainStateFile(bool active, int32_t pid, uint32_t uid, uint64_t epoch) {
    if (!active) {
        unlink(opd_curtain::kCurtainStateFilePath);
        return;
    }
    const std::string body = opd_curtain::serializeCurtainStateFile(true, pid, uid, epoch);
    (void)writeTextFileAtomic(opd_curtain::kCurtainStateFilePath, body, 0644);
}

// Asynchronous watchdog disarm (never blocks caller -> eliminates ABBA deadlock with gStateMutex!).
void cancelCurtainWatchdogAsync() {
    gCurtainWatchdogGen.fetch_add(1ULL, std::memory_order_acq_rel);
    dispatch_queue_t q = gCurtainWatchdogQueue;
    if (!q) return;
    dispatch_async(q, ^{
        if (gCurtainWatchdogSrc) {
            dispatch_source_cancel(gCurtainWatchdogSrc);
            gCurtainWatchdogSrc = nullptr;
        }
    });
}

void invokeHardLockFallback(uint32_t ownerUid, const char *reason) {
    // Guard: do not stack loginwindows if console is already at loginwindow/off-console.
    uid_t conUid = 0;
    CFStringRef cfUser = SCDynamicStoreCopyConsoleUser(nullptr, &conUid, nullptr);
    bool atUserConsole = false;
    if (cfUser) {
        char buf[128] = {};
        if (CFStringGetCString(cfUser, buf, sizeof(buf), kCFStringEncodingUTF8) &&
            buf[0] != '\0' && std::strcmp(buf, "loginwindow") != 0) {
            atUserConsole = true;
        }
        CFRelease(cfUser);
    }
    if (!atUserConsole) {
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] Curtain watchdog: already off-console (reason=%{public}s), skipping", reason);
        return;
    }
    os_log_error(OS_LOG_DEFAULT,
                 "[opd-unlockd] Curtain watchdog escalation -> opd-unlock-ctl switch (uid=%u reason=%{public}s)",
                 ownerUid, reason);
    // Execute `opd-unlock-ctl switch` (SACSwitchToLoginWindow) inside the owner's Aqua Mach
    // bootstrap domain via `launchctl asuser <uid>` (CGSession was removed in macOS 27.3).
    if (ownerUid >= 500u) {
        std::string uidStr = std::to_string(ownerUid);
        char *argv[] = {
            const_cast<char *>("/bin/launchctl"),
            const_cast<char *>("asuser"),
            const_cast<char *>(uidStr.c_str()),
            const_cast<char *>("/usr/local/bin/opd-unlock-ctl"),
            const_cast<char *>("switch"),
            nullptr,
        };
        pid_t cpid = -1;
        if (posix_spawn(&cpid, argv[0], nullptr, nullptr, argv, environ) == 0 && cpid > 1) {
            int st = 0;
            bool reaped = false;
            const uint64_t dl = opd_idle::uptimeMs() + 2500ULL;
            while (opd_idle::uptimeMs() < dl) {
                pid_t wr = waitpid(cpid, &st, WNOHANG);
                if (wr == cpid) {
                    reaped = true;
                    if (WIFEXITED(st) && WEXITSTATUS(st) == 0) return;
                    break;
                }
                if (wr < 0 && errno != EINTR) {
                    reaped = true;
                    break;
                }
                usleep(20000);
            }
            if (!reaped) {
                kill(cpid, SIGKILL);
                while (waitpid(cpid, &st, 0) < 0 && errno == EINTR) {}
            }
        }
    }
    void *h = dlopen("/System/Library/PrivateFrameworks/login.framework/login", RTLD_LAZY);
    typedef void (*VoidFn)(void);
    VoidFn fn = h ? reinterpret_cast<VoidFn>(dlsym(h, "SACSwitchToLoginWindow")) : nullptr;
    if (fn) fn();
}

void cancelActiveFaceWorker();
void notifyAudioSpinTouchRelease();

void armCurtainWatchdog(pid_t ownerPid, uint32_t ownerUid, uint64_t ownerBirthUs) {
    dispatch_queue_t q = gCurtainWatchdogQueue;
    if (!q || ownerPid <= 1) return;
    const uint64_t myGen = gCurtainWatchdogGen.fetch_add(1ULL, std::memory_order_acq_rel) + 1ULL;
    dispatch_async(q, ^{
        if (gCurtainWatchdogGen.load(std::memory_order_acquire) != myGen) return;
        if (gCurtainWatchdogSrc) {
            dispatch_source_cancel(gCurtainWatchdogSrc);
            gCurtainWatchdogSrc = nullptr;
        }
        dispatch_source_t src = dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC,
                                                       static_cast<uintptr_t>(ownerPid),
                                                       DISPATCH_PROC_EXIT,
                                                       q);
        if (!src) return;
        dispatch_source_set_event_handler(src, ^{
            if (gCurtainWatchdogGen.load(std::memory_order_acquire) != myGen) return;
            bool needEscalate = false;
            {
                std::lock_guard<std::mutex> lk(gCurtainMutex);
                if (gCurtainPolicy.isOwner(ownerPid, ownerUid, ownerBirthUs)) {
                    gCurtainPolicy.deactivate();
                    needEscalate = true;
                }
            }
            if (needEscalate) {
                writeCurtainStateFile(false, -1, 0u, 0ULL);
                cancelActiveFaceWorker();
                {
                    std::lock_guard<std::mutex> lk(gStateMutex);
                    notifyAudioSpinTouchRelease();
                    (void)gHidGuard.releaseDirectTouch();
                }
                kickIdleDisplayMonitor();
                invokeHardLockFallback(ownerUid, "curtain_owner_exited");
            }
            if (gCurtainWatchdogSrc == src) {
                dispatch_source_cancel(src);
                gCurtainWatchdogSrc = nullptr;
            }
        });
        gCurtainWatchdogSrc = src;
        dispatch_activate(src);
    });
}

// Iron Rule #1 & #2: Root blocking listener on kern.opd2515.screen_wait (0 polling, 0 CPU wakeups).
// Broadcasts exact hardware (epoch, screenOff) to OPDTouchControl via Darwin notify_set_state + notify_post,
// and immediately cancels in-flight face scans + curtain face tokens on screenOff == 1.
void startScreenWaitBridge() {
    std::thread([]() {
        int notifyTok = NOTIFY_TOKEN_INVALID;
        (void)notify_register_check(opd_curtain::kScreenStateNotifyName, &notifyTok);

        uint32_t seen = ~0u;
        uint32_t cur = 0u;
        size_t len = sizeof(cur);
        // Retry briefly on early boot in case kern.opd2515.screen_wait registers slightly after launchd.
        bool ready = false;
        for (int tries = 0; tries < 20 && gRunning; ++tries) {
            uint32_t initAsk[2] = {~0u, 1u};
            len = sizeof(cur);
            if (sysctlbyname("kern.opd2515.screen_wait", &cur, &len, initAsk, sizeof(initAsk)) == 0) {
                ready = true;
                break;
            }
            usleep(500000);
        }
        if (!ready) {
            os_log(OS_LOG_DEFAULT, "[opd-unlockd] kern.opd2515.screen_wait unavailable; screen bridge disabled");
            if (notifyTok != NOTIFY_TOKEN_INVALID) notify_cancel(notifyTok);
            return;
        }
        seen = cur;
        auto publishHw = [&](bool isInitial) {
            if (!gRunning) return;
            opd_idle::Hardware hw = {};
            const bool hwOk = opd_idle::readHardware(hw);
            const bool off = hwOk ? hw.screenOff : ((cur & 1u) != 0u);
            const uint64_t ep = hwOk ? hw.epoch : static_cast<uint64_t>(cur >> 1);
            if (notifyTok != NOTIFY_TOKEN_INVALID) {
                (void)notify_set_state(notifyTok, opd_curtain::packScreenNotifyState(ep, off));
                if (!isInitial) {
                    (void)notify_post(opd_curtain::kScreenStateNotifyName);
                }
            }
            if (!isInitial) {
                if (off) {
                    cancelActiveFaceWorker();
                    std::lock_guard<std::mutex> lk(gCurtainMutex);
                    gCurtainPolicy.onScreenOff();
                }
                kickIdleDisplayMonitor();
            }
        };
        publishHw(true);

        while (gRunning) {
            uint32_t ask[2] = {seen, 0u}; // timeoutMs=0: pure kernel sleep, 0 polling
            len = sizeof(cur);
            if (sysctlbyname("kern.opd2515.screen_wait", &cur, &len, ask, sizeof(ask)) != 0) {
                if (!gRunning) break;
                if (errno == EINTR) continue;
                usleep(200000);
                continue;
            }
            if (!gRunning) break;
            if (cur == seen) continue;
            seen = cur;
            publishHw(false);
        }
        if (notifyTok != NOTIFY_TOKEN_INVALID) notify_cancel(notifyTok);
    }).detach();
}

void cancelActiveFaceWorker() {
    std::lock_guard<std::mutex> lk(gFaceWorkerMutex);
    gFaceCancelRequested = true;
    if (gActiveFaceWorkerPid > 1) {
        (void)kill(gActiveFaceWorkerPid, SIGTERM);
    }
}

void onSignal(int) {
    gRunning = 0;
}

class AudioSpinGuardRuntime {
public:
    void start() {
        mach_timebase_info(&tb_);
        if (tb_.numer == 0 || tb_.denom == 0) {
            tb_.numer = 1;
            tb_.denom = 1;
        }
        queue_ = dispatch_queue_create("org.unixnu.opdunlock.audioguard", DISPATCH_QUEUE_SERIAL);

        SCDynamicStoreContext ctx = {0, this, nullptr, nullptr, nullptr};
        store_ = SCDynamicStoreCreate(kCFAllocatorDefault, CFSTR("org.unixnu.opd-unlockd.audioguard"),
                                      &AudioSpinGuardRuntime::onStoreCallback, &ctx);
        if (store_) {
            CFStringRef consoleKey = SCDynamicStoreKeyCreateConsoleUser(kCFAllocatorDefault);
            if (consoleKey) {
                CFArrayRef keys = CFArrayCreate(kCFAllocatorDefault,
                                                reinterpret_cast<const void **>(&consoleKey),
                                                1, &kCFTypeArrayCallBacks);
                if (keys) {
                    SCDynamicStoreSetNotificationKeys(store_, keys, nullptr);
                    CFRelease(keys);
                }
                CFRelease(consoleKey);
            }
            SCDynamicStoreSetDispatchQueue(store_, queue_);
        }

        timer_ = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue_);
        dispatch_source_set_timer(timer_, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
        dispatch_source_set_event_handler(timer_, ^{
            this->onTimerTickLocked();
        });
        dispatch_resume(timer_);

        dispatch_sync(queue_, ^{
            started_ = true;
            consoleIsUid0_ = queryConsoleIsUid0Locked(/*fallbackValue=*/false);
            AudioMxdProbe p = probeAudioMxdLocked(/*needCpuTime=*/false);
            AudioSpinDecision d = guard_.onDaemonStartup(consoleIsUid0_, p.pid, p.isStopped);
            applyDecisionLocked(d, "startup");
            reconcileTimerLocked();
        });
    }

    void notifyTouchAcquire() {
        if (!queue_) return;
        dispatch_sync(queue_, ^{
            if (!started_) return;
            touchAcquired_ = true;
            consoleIsUid0_ = queryConsoleIsUid0Locked(consoleIsUid0_);
            reconcileTimerLocked();
        });
    }

    void notifyTouchRelease() {
        if (!queue_) return;
        dispatch_sync(queue_, ^{
            if (!started_) return;
            touchAcquired_ = false;
            AudioMxdProbe p = probeAudioMxdLocked(/*needCpuTime=*/false);
            AudioSpinDecision d = guard_.onTouchRelease(p.pid, p.isStopped);
            applyDecisionLocked(d, "touch_release");
            consoleIsUid0_ = queryConsoleIsUid0Locked(/*fallbackValue=*/false);
            reconcileTimerLocked();
        });
    }

    void shutdown() {
        if (!queue_) return;
        dispatch_sync(queue_, ^{
            if (!started_) return;
            started_ = false;
            touchAcquired_ = false;
            if (timer_) {
                dispatch_source_cancel(timer_);
                timer_ = nullptr;
                timerArmed_ = false;
            }
            if (store_) {
                SCDynamicStoreSetDispatchQueue(store_, nullptr);
                CFRelease(store_);
                store_ = nullptr;
            }
            AudioMxdProbe p = probeAudioMxdLocked(/*needCpuTime=*/false);
            AudioSpinDecision d = guard_.onDaemonShutdown(p.pid, p.isStopped);
            applyDecisionLocked(d, "shutdown");
        });
    }

private:
    struct AudioMxdProbe {
        int32_t  pid        = -1;
        uint64_t cpuTimeNs  = 0;
        bool     hasCpuTime = false;
        bool     isStopped  = false;
    };

    static void onStoreCallback(SCDynamicStoreRef, CFArrayRef, void *info) {
        auto *self = static_cast<AudioSpinGuardRuntime *>(info);
        if (self) self->onConsoleStoreChangedLocked();
    }

    bool queryConsoleIsUid0Locked(bool fallbackValue) const {
        uid_t uid = 0;
        gid_t gid = 0;
        CFStringRef cfUser = SCDynamicStoreCopyConsoleUser(store_, &uid, &gid);
        if (!cfUser) {
            const int scErr = SCError();
            if (scErr == kSCStatusOK || scErr == kSCStatusNoKey) {
                return isConsoleAtLoginWindow(false, 0u, "");
            }
            return fallbackValue;
        }
        char buf[256] = {};
        std::string user;
        if (CFStringGetCString(cfUser, buf, sizeof(buf), kCFStringEncodingUTF8)) {
            user = buf;
        }
        CFRelease(cfUser);
        return isConsoleAtLoginWindow(true, static_cast<uint32_t>(uid), user);
    }

    bool verifyAudioMxdPid(int32_t pid, bool *outStopped = nullptr) const {
        if (pid <= 1) return false;
        struct proc_bsdshortinfo si = {};
        if (proc_pidinfo(pid, PROC_PIDT_SHORTBSDINFO, 0, &si, sizeof(si)) != static_cast<int>(sizeof(si))) {
            return false;
        }
        char pathBuf[PROC_PIDPATHINFO_MAXSIZE] = {};
        const int pathLen = proc_pidpath(pid, pathBuf, sizeof(pathBuf));
        const std::string path = (pathLen > 0) ? std::string(pathBuf) : std::string();
        if (!isExpectedAudioMxdProcess(si.pbsi_comm, path)) {
            return false;
        }
        if (outStopped) {
            *outStopped = (si.pbsi_status == SSTOP);
        }
        return true;
    }

    AudioMxdProbe probeAudioMxdLocked(bool needCpuTime) {
        AudioMxdProbe out;
        bool stopped = false;
        if (cachedPid_ > 1 && verifyAudioMxdPid(cachedPid_, &stopped)) {
            out.pid = cachedPid_;
            out.isStopped = stopped;
        } else {
            cachedPid_ = -1;
            const int count = proc_listallpids(nullptr, 0);
            if (count > 0) {
                std::vector<pid_t> pids(static_cast<size_t>(count) + 64u, 0);
                const int n = proc_listallpids(pids.data(), static_cast<int>(pids.size() * sizeof(pid_t)));
                for (int i = 0; i < n; ++i) {
                    const pid_t pid = pids[static_cast<size_t>(i)];
                    if (pid <= 1) continue;
                    struct proc_bsdshortinfo si = {};
                    if (proc_pidinfo(pid, PROC_PIDT_SHORTBSDINFO, 0, &si, sizeof(si)) != static_cast<int>(sizeof(si))) {
                        continue;
                    }
                    if (std::strcmp(si.pbsi_comm, "audiomxd") != 0) continue;
                    char pathBuf[PROC_PIDPATHINFO_MAXSIZE] = {};
                    const int pathLen = proc_pidpath(pid, pathBuf, sizeof(pathBuf));
                    const std::string path = (pathLen > 0) ? std::string(pathBuf) : std::string();
                    if (!isExpectedAudioMxdProcess(si.pbsi_comm, path)) continue;
                    cachedPid_ = static_cast<int32_t>(pid);
                    out.pid = cachedPid_;
                    out.isStopped = (si.pbsi_status == SSTOP);
                    break;
                }
            }
        }
        if (needCpuTime && out.pid > 1) {
            struct proc_taskinfo ti = {};
            if (proc_pidinfo(out.pid, PROC_PIDTASKINFO, 0, &ti, sizeof(ti)) == static_cast<int>(sizeof(ti))) {
                out.cpuTimeNs = machTicksToNs(ti.pti_total_user + ti.pti_total_system, tb_.numer, tb_.denom);
                out.hasCpuTime = true;
            }
        }
        return out;
    }

    void onConsoleStoreChangedLocked() {
        if (!started_) return;
        consoleIsUid0_ = queryConsoleIsUid0Locked(consoleIsUid0_);
        if (!consoleIsUid0_) {
            touchAcquired_ = false;
        }
        AudioMxdProbe p = probeAudioMxdLocked(/*needCpuTime=*/false);
        AudioSpinDecision d = guard_.onConsoleUserChanged(consoleIsUid0_, p.pid, p.isStopped);
        applyDecisionLocked(d, "console_user_changed");
        reconcileTimerLocked();
    }

    void onTimerTickLocked() {
        if (!started_) return;
        consoleIsUid0_ = queryConsoleIsUid0Locked(consoleIsUid0_);
        if (!consoleIsUid0_) {
            touchAcquired_ = false;
        }
        AudioMxdProbe p = probeAudioMxdLocked(/*needCpuTime=*/consoleIsUid0_);
        AudioSpinSample s;
        s.nowNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        s.consoleIsUid0 = consoleIsUid0_;
        s.touchAcquired = touchAcquired_;
        s.targetPid = p.pid;
        s.targetCpuTimeNs = p.cpuTimeNs;
        s.targetCpuTimeValid = p.hasCpuTime;
        s.targetIsStopped = p.isStopped;
        AudioSpinDecision d = guard_.evaluateSample(s);
        applyDecisionLocked(d, "tick");
        if (d.action == AudioSpinAction::None && d.pausedByGuard && p.hasCpuTime) breatheLocked(p);
        reconcileTimerLocked();
    }

    // Lets the paused audiomxd answer what has been asked of it. Nothing is logged, this happens every second.
    void breatheLocked(const AudioMxdProbe &before) {
        const int32_t pid = before.pid;
        const uint64_t startCpuNs = before.cpuTimeNs, startNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (!verifyAudioMxdPid(pid) || kill(pid, SIGCONT) != 0) return;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(guard_.config().breathMs) * static_cast<int64_t>(NSEC_PER_MSEC)), queue_, ^{
            if (!this->started_ || !this->guard_.isPausedByGuard()) return;   // resumed for good meanwhile
            AudioMxdProbe p = this->probeAudioMxdLocked(/*needCpuTime=*/true);
            if (!p.hasCpuTime) return;
            const AudioSpinDecision d = this->guard_.onBreathEnd(p.pid, startNs, startCpuNs, clock_gettime_nsec_np(CLOCK_UPTIME_RAW), p.cpuTimeNs);
            if (d.action == AudioSpinAction::StopTarget && (!this->verifyAudioMxdPid(d.actionPid) || kill(d.actionPid, SIGSTOP) != 0)) {
                this->guard_.onStopSignalFailed();
            } else if (d.action == AudioSpinAction::None && !this->guard_.isPausedByGuard()) {
                os_log(OS_LOG_DEFAULT, "[opd-unlockd] audio_spin_guard: audiomxd pid=%d no longer spins, left running", pid);
            }
        });
    }

    void applyDecisionLocked(const AudioSpinDecision &d, const char *reason) {
        if (d.action == AudioSpinAction::StopTarget && d.actionPid > 1) {
            if (!verifyAudioMxdPid(d.actionPid) || kill(d.actionPid, SIGSTOP) != 0) {
                guard_.onStopSignalFailed();
                os_log(OS_LOG_DEFAULT,
                       "[opd-unlockd] audio_spin_guard SIGSTOP skipped/failed pid=%d reason=%{public}s",
                       d.actionPid, reason);
            } else {
                os_log(OS_LOG_DEFAULT,
                       "[opd-unlockd] audio_spin_guard SIGSTOP audiomxd pid=%d cpu=%.1f%% reason=%{public}s",
                       d.actionPid, static_cast<double>(d.cpuPermille) / 10.0, reason);
            }
        } else if (d.action == AudioSpinAction::ResumeTarget && d.actionPid > 1) {
            if (verifyAudioMxdPid(d.actionPid)) {
                const int rc = kill(d.actionPid, SIGCONT);
                os_log(OS_LOG_DEFAULT,
                       "[opd-unlockd] audio_spin_guard SIGCONT audiomxd pid=%d rc=%d reason=%{public}s",
                       d.actionPid, rc, reason);
            }
        }
    }

    void reconcileTimerLocked() {
        if (!timer_) return;
        const bool wantPoll = guard_.shouldPoll(consoleIsUid0_, touchAcquired_);
        if (wantPoll && !timerArmed_) {
            dispatch_source_set_timer(timer_,
                                      dispatch_time(DISPATCH_TIME_NOW, 100LL * NSEC_PER_MSEC),
                                      1ULL * NSEC_PER_SEC,
                                      100ULL * NSEC_PER_MSEC);
            timerArmed_ = true;
        } else if (!wantPoll && timerArmed_) {
            dispatch_source_set_timer(timer_, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
            timerArmed_ = false;
        }
    }

    dispatch_queue_t          queue_         = nullptr;
    dispatch_source_t         timer_         = nullptr;
    SCDynamicStoreRef         store_         = nullptr;
    mach_timebase_info_data_t tb_            = {1, 1};
    AudioSpinGuard            guard_;
    bool                      touchAcquired_ = false;
    bool                      consoleIsUid0_ = false;
    bool                      timerArmed_    = false;
    bool                      started_       = false;
    int32_t                   cachedPid_     = -1;
};

AudioSpinGuardRuntime gAudioSpinGuard;

void notifyAudioSpinTouchRelease() {
    gAudioSpinGuard.notifyTouchRelease();
}

struct PeerInfo {
    pid_t pid = -1;
    uid_t uid = 65534;
    uint32_t audit = 0;
    std::string path;      // by the process number, for the idle display monitor's own checks
    std::string program;   // by the audit token; empty = not known
    PeerRights may;
};

PeerInfo inspectPeer(int fd) {
    PeerInfo p;
    pid_t pid = -1;
    socklen_t plen = sizeof(pid);
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &pid, &plen) == 0) {
        p.pid = pid;
        char pathBuf[PROC_PIDPATHINFO_MAXSIZE] = {};
        if (proc_pidpath(pid, pathBuf, sizeof(pathBuf)) > 0) {
            p.path = pathBuf;
        }
    }
    struct xucred cred = {};
    socklen_t clen = sizeof(cred);
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERCRED, &cred, &clen) == 0 &&
        cred.cr_version == XUCRED_VERSION) {
        p.uid = cred.cr_uid;
    }
    audit_token_t token{};
    socklen_t tokenLen = sizeof(token);
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERTOKEN, &token, &tokenLen) == 0 &&
        tokenLen == sizeof(token) && audit_token_to_pid(token) == pid &&
        audit_token_to_euid(token) == p.uid) {
        p.audit = static_cast<uint32_t>(audit_token_to_asid(token));
        // The token names the program for sure; a process number may belong to another one by now.
        char program[PROC_PIDPATHINFO_MAXSIZE] = {};
        if (proc_pidpath_audittoken(&token, program, sizeof(program)) > 0) {
            p.program = program;
        }
    }
    p.may = peerRights(p.uid, p.program);
    return p;
}

std::string jsonBool(bool b) { return b ? "true" : "false"; }

std::string idleDisplayFields() {
    bool available = false;
    const int mode = idleDisplayMode(available);
    return ",\"idleDisplayMode\":" + std::to_string(mode) +
           ",\"idleDisplayEnabled\":" + jsonBool(mode == 2) +
           ",\"idleDisplayAvailable\":" + jsonBool(available);
}

// Never coerce strings, numeric booleans, floats or conflicting fields into
// a privileged change. Check the top-level command as well as the payload.
int requestedIdleMode(const std::string &req) {
    NSData *data = [NSData dataWithBytes:req.data() length:req.size()];
    NSDictionary *dict = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    if (![dict isKindOfClass:NSDictionary.class] ||
        ![dict[@"cmd"] isEqual:@"set_idle_display_enable"]) return -1;
    NSNumber *enabled = dict[@"enabled"], *mode = dict[@"mode"];
    if (enabled) {
        if (mode || CFGetTypeID((__bridge CFTypeRef)enabled) != CFBooleanGetTypeID()) return -1;
        return opd_idle::modeForEnabled(enabled.boolValue);
    }
    if (![mode isKindOfClass:NSNumber.class] ||
        CFGetTypeID((__bridge CFTypeRef)mode) != CFNumberGetTypeID() ||
        CFNumberIsFloatType((__bridge CFNumberRef)mode) ||
        mode.longLongValue < 0 || mode.unsignedLongLongValue > 2) return -1;
    return mode.intValue;
}

std::string buildStatusJson() {
    VaultEnvelope env;
    bool vaultExists = (access(kVaultPath, F_OK) == 0);
    bool vaultOk = vaultExists && loadVault(env);
    bool vaultCorrupt = vaultExists && !vaultOk;
    FaceVaultEnvelope faceEnv;
    bool faceEnrolled = loadFaceVault(faceEnv) && faceEnv.templateCount > 0u;
    const int64_t nowEpoch = static_cast<int64_t>(std::time(nullptr));
    const std::string activeUser = vaultOk ? env.username : (faceEnrolled ? faceEnv.username : "macos");
    const bool faceRamArmed = faceEnrolled && gFaceRamSession.isArmed(activeUser, nowEpoch);
    LockoutState lst = loadLockout();
    LockoutDecision dec = evaluateLockout(lst, nowEpoch);
    DisplayAlignState dst;
    bool dstPresent = loadDisplayState(dst);

    std::string resp = "{";
    resp += "\"ok\":true";
    resp += ",\"authdbEnabled\":" + jsonBool(isAuthDbEnabled());
    resp += ",\"autoLoginEnabled\":" + jsonBool(isAutoLoginEnabled());
    resp += ",\"devAutoLoginBootArg\":" + jsonBool(isDevAutoLoginBootArgEnabled());
    resp += ",\"bootAutoLoginDone\":" + jsonBool(hasBootAutoLoginMarker());
    resp += ",\"vaultPresent\":" + jsonBool(vaultOk);
    resp += ",\"vaultCorrupt\":" + jsonBool(vaultCorrupt);
    resp += ",\"username\":\"" + json_detail::escape(activeUser) + "\"";
    resp += ",\"pinEnabled\":" + jsonBool(vaultOk && env.pinSlot.enabled);
    resp += ",\"pinLength\":" + std::to_string(vaultOk && env.pinSlot.enabled ? env.pinSlot.pinLength : 4u);
    resp += ",\"patternEnabled\":" + jsonBool(vaultOk && env.patternSlot.enabled);
    resp += ",\"faceEnrolled\":" + jsonBool(faceEnrolled);
    resp += ",\"faceEnabled\":" + jsonBool(faceEnrolled && faceEnv.enabled);
    resp += ",\"faceRequireLiveness\":" + jsonBool(!faceEnrolled || faceEnv.requireLiveness);
    resp += ",\"faceTemplateCount\":" + std::to_string(faceEnrolled ? faceEnv.templateCount : 0u);
    resp += ",\"faceRamArmed\":" + jsonBool(faceRamArmed);
    const bool workerOk = faceWorkerReady();
    const bool modelsOk = faceModelsReady(faceEnrolled ? faceEnv.requireLiveness : true);
    resp += ",\"faceWorkerReady\":" + jsonBool(workerOk);
    resp += ",\"faceModelsReady\":" + jsonBool(modelsOk);
    resp += ",\"faceAssetsReady\":" + jsonBool(workerOk && modelsOk);
    resp += ",\"faceConsecutiveFails\":" + std::to_string(gFaceRamSession.consecutiveFails());
    resp += ",\"defaultMode\":\"" + json_detail::escape(vaultOk ? env.defaultMode : "pin") + "\"";
    resp += ",\"handedness\":\"" + json_detail::escape(vaultOk ? env.handedness : "center") + "\"";
    resp += ",\"hidePattern\":" + jsonBool(vaultOk && env.hidePattern);
    resp += ",\"failCount\":" + std::to_string(dec.failCount);
    resp += ",\"cooldownRemaining\":" + std::to_string(dec.cooldownRemaining);
    resp += ",\"triesUntilNextLock\":" + std::to_string(dec.triesUntilNextLock);
    resp += ",\"forceNativePassword\":" + jsonBool(dec.forceNativePassword);
    resp += ",\"displayStatePresent\":" + jsonBool(dstPresent);
    resp += ",\"displayRotationDeg\":" + std::to_string(dstPresent ? dst.rotationDeg : 0u);
    resp += ",\"displayScaleMilli\":" + std::to_string(dstPresent ? dst.scaleMilli : 2500u);
    resp += ",\"autoRotateEnable\":" + jsonBool(dstPresent ? dst.autoRotateEnable : true);
    resp += ",\"rotationLocked\":" + jsonBool(dstPresent ? dst.rotationLocked : false);
    resp += ",\"dynamicVolumeKeys\":" + jsonBool(dstPresent ? dst.dynamicVolumeKeys : true);
    resp += idleDisplayFields();
    resp += "}";
    return resp;
}

std::string buildDisplayStateJson() {
    DisplayAlignState dst;
    bool present = loadDisplayState(dst);
    std::string resp = "{";
    resp += "\"ok\":true";
    resp += ",\"present\":" + jsonBool(present);
    resp += ",\"rotationDeg\":" + std::to_string(present ? dst.rotationDeg : 0u);
    resp += ",\"scaleMilli\":" + std::to_string(present ? dst.scaleMilli : 2500u);
    resp += ",\"autoRotateEnable\":" + jsonBool(present ? dst.autoRotateEnable : true);
    resp += ",\"rotationLocked\":" + jsonBool(present ? dst.rotationLocked : false);
    resp += ",\"dynamicVolumeKeys\":" + jsonBool(present ? dst.dynamicVolumeKeys : true);
    resp += "}";
    return resp;
}

std::string errJson(const std::string &code, const std::string &detail = "") {
    std::string r = "{\"ok\":false,\"error\":\"" + json_detail::escape(code) + "\"";
    if (!detail.empty()) r += ",\"detail\":\"" + json_detail::escape(detail) + "\"";
    r += "}";
    return r;
}

// Verifies that an Aqua-session keyboardHost peer belongs to the ACTIVE foreground
// console GUI session (onConsole == true, uid == ownerUid, audit == kCGSSessionAuditIDKey)
// AND that the console session is verifiably locked (IOConsoleLocked == true,
// CGSSessionScreenIsLocked == true, and kCGSessionLoginDoneKey == true; fail-closed if
// any key is omitted, ambiguous, or malformed) so an unlocked session, a switched-out
// background user, another UID, or a non-GUI SSH audit session can never pass.
KeyboardHostSessionMatch readKeyboardHostSessionMatch(uid_t peerUid, uint32_t peerAudit, uid_t ownerUid) {
    KeyboardHostSessionMatch m{};
    m.uidMatchesOwner = (peerUid >= kFirstPersonUid && peerUid == ownerUid);
    if (!m.uidMatchesOwner || peerAudit == 0u) {
        return m;
    }
    @autoreleasepool {
        io_registry_entry_t root = IORegistryGetRootEntry(kIOMainPortDefault);
        if (!root) return m;
        id lockedObj = CFBridgingRelease(IORegistryEntryCreateCFProperty(
            root, CFSTR("IOConsoleLocked"), kCFAllocatorDefault, kNilOptions));
        id usersObj = CFBridgingRelease(IORegistryEntryCreateCFProperty(
            root, CFSTR("IOConsoleUsers"), kCFAllocatorDefault, kNilOptions));
        IOObjectRelease(root);

        auto readBool = [](id obj, bool &out) -> bool {
            if (![obj isKindOfClass:[NSNumber class]]) return false;
            NSNumber *n = (NSNumber *)obj;
            CFTypeRef ref = (__bridge CFTypeRef)n;
            if (CFGetTypeID(ref) == CFBooleanGetTypeID()) {
                out = n.boolValue;
                return true;
            }
            if (CFGetTypeID(ref) == CFNumberGetTypeID() &&
                !CFNumberIsFloatType((CFNumberRef)ref) &&
                ([n isEqual:@0] || [n isEqual:@1])) {
                out = n.boolValue;
                return true;
            }
            return false;
        };
        auto readU32 = [](id obj, uint32_t &out) -> bool {
            if (![obj isKindOfClass:[NSNumber class]]) return false;
            NSNumber *n = (NSNumber *)obj;
            CFTypeRef ref = (__bridge CFTypeRef)n;
            if (CFGetTypeID(ref) != CFNumberGetTypeID()) return false;
            if (CFNumberIsFloatType((CFNumberRef)ref)) return false;
            long long v = n.longLongValue;
            if (v < 0 || v >= static_cast<long long>(UINT32_MAX)) return false;
            out = static_cast<uint32_t>(v);
            return true;
        };

        bool ioLocked = false;
        if (!readBool(lockedObj, ioLocked) || ![usersObj isKindOfClass:[NSArray class]]) {
            return m;
        }
        NSArray *users = (NSArray *)usersObj;
        unsigned foregroundCount = 0;
        NSDictionary *fgMatch = nil;
        for (id entry in users) {
            if (![entry isKindOfClass:[NSDictionary class]]) {
                return KeyboardHostSessionMatch{};
            }
            NSDictionary *u = (NSDictionary *)entry;
            bool onConsole = false;
            uint32_t uid = 0;
            uint32_t audit = 0;
            if (!readBool(u[@"kCGSSessionOnConsoleKey"], onConsole) ||
                !readU32(u[@"kCGSSessionUserIDKey"], uid)) {
                return KeyboardHostSessionMatch{};
            }
            if (onConsole) {
                if (++foregroundCount > 1) {
                    return KeyboardHostSessionMatch{};
                }
                if (uid == static_cast<uint32_t>(ownerUid) &&
                    readU32(u[@"kCGSSessionAuditIDKey"], audit)) {
                    fgMatch = u;
                }
            }
        }
        if (!fgMatch) {
            return m;
        }
        uint32_t fgAudit = 0;
        if (!readU32(fgMatch[@"kCGSSessionAuditIDKey"], fgAudit) || fgAudit == 0u) {
            return m;
        }
        ConsoleLockEvidence ev{};
        ev.ioConsoleLocked = ioLocked;
        if (id sLockedObj = fgMatch[@"CGSSessionScreenIsLocked"]) {
            bool sLocked = false;
            if (!readBool(sLockedObj, sLocked)) {
                return KeyboardHostSessionMatch{};
            }
            ev.hasSessionScreenLocked = true;
            ev.sessionScreenLocked = sLocked;
        }
        if (id loginDoneObj = fgMatch[@"kCGSessionLoginDoneKey"]) {
            bool loginDone = false;
            if (!readBool(loginDoneObj, loginDone)) {
                return KeyboardHostSessionMatch{};
            }
            ev.hasLoginDone = true;
            ev.loginDone = loginDone;
        }
        // Cross-check active console user from SystemConfiguration so fast-user
        // switch / loginwindow handoffs never falsely match a departing session.
        uid_t scUid = UINT32_MAX;
        NSString *scName = CFBridgingRelease(SCDynamicStoreCopyConsoleUser(nullptr, &scUid, nullptr));
        if (!scName || [scName isEqualToString:@"loginwindow"] || scUid != ownerUid) {
            return m;
        }
        m.consoleLocked = consoleLockEvidenceConfirmed(ev);
        m.onConsole = true;
        m.auditMatchesConsole = (fgAudit == peerAudit);
        return m;
    }
}

bool isVerifiedCurtainOwner(const PeerInfo &peer, uint32_t *outOwnerUid = nullptr) {
    if (!peer.may.controlCentre || peer.uid < 500u) return false;
    const uint64_t birthUs = procBirthUs(peer.pid, peer.uid, kControlCentreProgram);
    if (birthUs == 0ULL) return false;
    std::lock_guard<std::mutex> lk(gCurtainMutex);
    if (!gCurtainPolicy.isOwner(peer.pid, peer.uid, birthUs)) return false;
    if (outOwnerUid) *outOwnerUid = gCurtainPolicy.state().ownerUid;
    return true;
}

std::string handleRequest(const std::string &req, const PeerInfo &peer) {
    std::string cmd;
    if (!json_detail::findJsonString(req, "cmd", cmd)) {
        return errJson("bad_request", "missing cmd");
    }

    if (cmd == "curtain_lock") {
        // Only the logged-in user's verified OPDTouchControl (uid >= 500) may lock a curtain session.
        if (!peer.may.controlCentre || peer.uid < 500u) {
            return errJson("unauthorized");
        }
        const uint64_t birthUs = procBirthUs(peer.pid, peer.uid, kControlCentreProgram);
        if (birthUs == 0ULL) {
            return errJson("invalid_owner");
        }
        opd_idle::Hardware hw = {};
        const bool hwOk = opd_idle::readHardware(hw);
        const uint64_t nowMono = monoRawMs();
        const uint64_t ep = hwOk ? hw.epoch : 0ULL;
        const bool screenOff = hwOk ? hw.screenOff : false;
        {
            std::lock_guard<std::mutex> lk(gCurtainMutex);
            if (gCurtainPolicy.isActive()) {
                // Never overwrite lockedMonoMs (preserves Iron Rule #6 4h passive escalation) or hijack owner!
                if (!gCurtainPolicy.isOwner(peer.pid, peer.uid, birthUs)) {
                    return errJson("curtain_already_owned");
                }
                return "{\"ok\":true,\"curtainActive\":true,\"alreadyActive\":true,\"epoch\":" +
                       std::to_string(ep) + ",\"screenOff\":" + jsonBool(screenOff) + "}";
            }
            gCurtainPolicy.activate(peer.pid, peer.uid, birthUs, nowMono, ep);
        }
        writeCurtainStateFile(true, peer.pid, peer.uid, ep);
        armCurtainWatchdog(peer.pid, peer.uid, birthUs);
        uint32_t prevMode = 0u;
        std::string statusJson;
        {
            std::lock_guard<std::mutex> lk(gStateMutex);
            prevMode = gHidGuard.acquireDirectTouch();
            statusJson = buildStatusJson();
        }
        kickIdleDisplayMonitor();
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] curtain_lock active pid=%d uid=%u epoch=%llu screenOff=%d prevTouch=%u",
               peer.pid, peer.uid, ep, screenOff ? 1 : 0, prevMode);
        // Merge status fields into the single curtain_lock reply so @MainActor avoids a second
        // sequential blocking RPC during lock activation.
        std::string merged = "{\"ok\":true,\"curtainActive\":true,\"epoch\":" + std::to_string(ep) +
                             ",\"screenOff\":" + jsonBool(screenOff) +
                             ",\"prevMode\":" + std::to_string(prevMode);
        if (statusJson.size() > 2u && statusJson.front() == '{' && statusJson.back() == '}') {
            // Strip leading `{"ok":true,` (or `{`) and trailing `}` cleanly
            size_t bodyPos = statusJson.find("\"ok\":true,");
            size_t start = (bodyPos != std::string::npos) ? (bodyPos + 10u) : 1u;
            if (start < statusJson.size() - 1u) {
                merged += ",";
                merged.append(statusJson, start, statusJson.size() - 1u - start);
            }
        }
        merged += "}";
        return merged;
    }

    if (cmd == "curtain_touch_ping") {
        if (!peer.may.root && !isVerifiedCurtainOwner(peer)) {
            return errJson("unauthorized");
        }
        std::lock_guard<std::mutex> lk(gCurtainMutex);
        if (gCurtainPolicy.isActive()) {
            gCurtainPolicy.recordTouch(monoRawMs());
        }
        return "{\"ok\":true}";
    }

    if (cmd == "curtain_unlock") {
        const bool ownerOk = isVerifiedCurtainOwner(peer);
        if (!peer.may.root && !ownerOk) {
            return errJson("unauthorized");
        }
        uint64_t faceToken = 0ULL;
        (void)json_detail::findJsonU64(req, "faceToken", faceToken);
        const uint64_t nowMono = monoRawMs();
        bool allowed = peer.may.root;
        bool wasActive = false;
        {
            std::lock_guard<std::mutex> lk(gCurtainMutex);
            wasActive = gCurtainPolicy.isActive();
            if (wasActive) {
                if (!allowed && faceToken != 0ULL) {
                    allowed = gCurtainPolicy.consumeFaceVerifiedToken(faceToken, nowMono);
                }
                if (!allowed) {
                    return errJson("curtain_unlock_unauthorized");
                }
                gCurtainPolicy.deactivate();
            }
        }
        cancelCurtainWatchdogAsync();
        writeCurtainStateFile(false, -1, 0u, 0ULL);
        cancelActiveFaceWorker();
        uint32_t restoredMode = 0u;
        if (wasActive) {
            std::lock_guard<std::mutex> lk(gStateMutex);
            gAudioSpinGuard.notifyTouchRelease();
            restoredMode = gHidGuard.releaseDirectTouch();
        }
        kickIdleDisplayMonitor();
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] curtain_unlock OK pid=%d wasActive=%d restoredTouch=%u",
               peer.pid, wasActive ? 1 : 0, restoredMode);
        return "{\"ok\":true,\"curtainActive\":false,\"restoredMode\":" + std::to_string(restoredMode) + "}";
    }

    if (cmd == "cancel_face") {
        const bool curtainOk = isVerifiedCurtainOwner(peer);
        if (!peer.may.lockScreen && !peer.may.root && !curtainOk) {
            return errJson("unauthorized");
        }
        cancelActiveFaceWorker();
        return "{\"ok\":true}";
    }

    if (cmd == "verify_face") {
        const bool isCurtainCaller = isVerifiedCurtainOwner(peer);
        if (!peer.may.lockScreen && !peer.may.root && !isCurtainCaller) {
            return errJson("unauthorized");
        }
        // Iron Rule #6: Zero-wakeup passive sleep-duration & failure escalation check on wake.
        if (isCurtainCaller) {
            uint32_t consecFails = 0u;
            {
                std::lock_guard<std::mutex> lk(gStateMutex);
                consecFails = gFaceRamSession.consecutiveFails();
            }
            opd_curtain::EscalationReason esc = opd_curtain::EscalationReason::None;
            {
                std::lock_guard<std::mutex> lk(gCurtainMutex);
                esc = gCurtainPolicy.checkPassiveEscalation(monoRawMs(), consecFails);
            }
            if (esc != opd_curtain::EscalationReason::None) {
                {
                    std::lock_guard<std::mutex> lk(gStateMutex);
                    gFaceRamSession.disarm();
                }
                os_log(OS_LOG_DEFAULT, "[opd-unlockd] Passive escalation disarmed face (reason=%u)",
                       static_cast<unsigned>(esc));
                return "{\"ok\":false,\"error\":\"face_requires_pin_first\",\"faceRamArmed\":false}";
            }
        }
        // Snapshot policy, decrypted templates, and RAM session under gStateMutex, then release
        // gStateMutex BEFORE spawning the worker so PIN/Pattern/status RPCs never block!
        std::string user;
        bool requireLive = true;
        std::vector<uint8_t> rawTplBlob;
        uint32_t tplCount = 0u;
        bool hasDispRot = false;
        uint32_t dispRotDeg = 0u;
        {
            uint64_t reqRot = 0u;
            if (json_detail::findJsonU64(req, "displayRotDeg", reqRot)) {
                hasDispRot = true;
                dispRotDeg = normalizeDisplayRotationDeg(static_cast<int>(reqRot));
            }
        }
        {
            std::lock_guard<std::mutex> lock(gStateMutex);
            if (!hasDispRot) {
                DisplayAlignState dst;
                if (loadDisplayState(dst)) {
                    hasDispRot = true;
                    dispRotDeg = normalizeDisplayRotationDeg(static_cast<int>(dst.rotationDeg));
                }
            }
            const int64_t now = static_cast<int64_t>(std::time(nullptr));
            LockoutState lst = loadLockout();
            LockoutDecision pre = evaluateLockout(lst, now);
            if (!pre.allowed) {
                return "{\"ok\":false,\"error\":\"locked_out\",\"forceNativePassword\":" +
                       jsonBool(pre.forceNativePassword) + "}";
            }
            FaceVaultEnvelope fenv;
            if (!loadFaceVault(fenv) || !fenv.enabled || fenv.templateCount == 0u) {
                return errJson("face_not_enabled");
            }
            if (!faceAssetsReady(fenv.requireLiveness)) {
                return errJson("face_assets_missing");
            }
            if (!gFaceRamSession.isArmed(fenv.username, now)) {
                return errJson("face_requires_pin_first");
            }
            std::string hwUuid = getHardwareUuid();
            if (hwUuid.empty() || !decryptFaceTemplates(fenv, hwUuid, rawTplBlob)) {
                return errJson("face_vault_corrupt");
            }
            user = fenv.username;
            requireLive = fenv.requireLiveness;
            tplCount = fenv.templateCount;
        }

        // Fast hardware screenOff pre-check (0 camera power-up if screen is off).
        opd_idle::Hardware hw0 = {};
        if (opd_idle::readHardware(hw0) && hw0.screenOff) {
            if (!rawTplBlob.empty()) secureZero(rawTplBlob.data(), rawTplBlob.size());
            return errJson("screen_off");
        }

        // Prevent overlapping face scans and clear any stale cancel latch for this fresh session.
        {
            std::lock_guard<std::mutex> lk(gFaceWorkerMutex);
            if (gFaceAuthInProgress) {
                if (!rawTplBlob.empty()) secureZero(rawTplBlob.data(), rawTplBlob.size());
                return errJson("face_busy");
            }
            gFaceAuthInProgress = true;
            gFaceCancelRequested = false;
        }

        struct WorkerSessionGuard {
            std::string tmpPath;
            ~WorkerSessionGuard() {
                if (!tmpPath.empty()) unlink(tmpPath.c_str());
                {
                    std::lock_guard<std::mutex> lk(gFaceWorkerMutex);
                    gActiveFaceWorkerPid = -1;
                    gFaceAuthInProgress = false;
                    gFaceCancelRequested = false;
                }
                kickIdleDisplayMonitor();
            }
        } wsGuard;

        // Write decrypted templates to a 0600 root:wheel ephemeral file for opd-face-worker.
        char tmpTpl[] = "/var/run/org.unixnu.opdface.tpl.XXXXXX";
        int tfd = mkstemp(tmpTpl);
        if (tfd < 0) {
            if (!rawTplBlob.empty()) secureZero(rawTplBlob.data(), rawTplBlob.size());
            return errJson("tmp_template_failed");
        }
        wsGuard.tmpPath = tmpTpl;
        (void)fchown(tfd, 0, 0);
        (void)fchmod(tfd, 0600);
        const uint32_t hdr[4] = { 0x4f464143u, 1u, tplCount, kFaceEmbedFloats };
        auto writeAllFd = [](int fd, const void *buf, size_t len) -> bool {
            const uint8_t *p = static_cast<const uint8_t *>(buf);
            size_t off = 0;
            while (off < len) {
                ssize_t wn = write(fd, p + off, len - off);
                if (wn < 0 && errno == EINTR) continue;
                if (wn <= 0) return false;
                off += static_cast<size_t>(wn);
            }
            return true;
        };
        const bool wOk = writeAllFd(tfd, hdr, sizeof(hdr)) &&
                         writeAllFd(tfd, rawTplBlob.data(), rawTplBlob.size());
        close(tfd);
        if (!rawTplBlob.empty()) secureZero(rawTplBlob.data(), rawTplBlob.size());
        if (!wOk) return errJson("tmp_template_write_failed");

        // Check if cancel arrived before spawning worker (closes TOCTOU window).
        {
            std::lock_guard<std::mutex> lk(gFaceWorkerMutex);
            if (gFaceCancelRequested) return errJson("cancelled");
        }

        int pipefd[2];
        if (pipe(pipefd) != 0) return errJson("pipe_failed");

        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_adddup2(&fa, pipefd[1], STDOUT_FILENO);
        posix_spawn_file_actions_addclose(&fa, pipefd[0]);
        posix_spawn_file_actions_addclose(&fa, pipefd[1]);

        std::string liveArg = requireLive ? "1" : "0";
        std::string rotArg  = std::to_string(dispRotDeg);
        std::vector<char *> argvVec = {
            const_cast<char *>(kFaceWorkerPath),
            const_cast<char *>("--mode"), const_cast<char *>("auth"),
            const_cast<char *>("--models"), const_cast<char *>(kFaceModelsDir),
            const_cast<char *>("--templates"), const_cast<char *>(wsGuard.tmpPath.c_str()),
            const_cast<char *>("--user"), const_cast<char *>(user.c_str()),
            const_cast<char *>("--require-live"), const_cast<char *>(liveArg.c_str()),
            const_cast<char *>("--timeout-ms"), const_cast<char *>("3500"),
        };
        if (hasDispRot) {
            argvVec.push_back(const_cast<char *>("--display-rot"));
            argvVec.push_back(const_cast<char *>(rotArg.c_str()));
        }
        argvVec.push_back(nullptr);
        pid_t wpid = -1;
        int rc = posix_spawn(&wpid, kFaceWorkerPath, &fa, nullptr, argvVec.data(), environ);
        posix_spawn_file_actions_destroy(&fa);
        close(pipefd[1]);
        if (rc != 0 || wpid <= 1) {
            close(pipefd[0]);
            return errJson("worker_spawn_failed");
        }
        {
            std::lock_guard<std::mutex> lk(gFaceWorkerMutex);
            gActiveFaceWorkerPid = wpid;
            if (gFaceCancelRequested) {
                (void)kill(wpid, SIGTERM);
            }
        }

        // Bounded poll()+read() with SIGTERM -> SIGKILL escalation so a hung worker can NEVER wedge gFaceAuthInProgress.
        std::string workerOut;
        const uint64_t deadlineMs = opd_idle::uptimeMs() + 4800ULL;
        bool timedOutHard = false;
        for (;;) {
            const uint64_t nowMs = opd_idle::uptimeMs();
            if (nowMs >= deadlineMs) {
                timedOutHard = true;
                (void)kill(wpid, SIGTERM);
                break;
            }
            struct pollfd pfd = { pipefd[0], POLLIN, 0 };
            const int waitMs = static_cast<int>(std::min<uint64_t>(250ULL, deadlineMs - nowMs));
            int pr = poll(&pfd, 1, waitMs);
            if (pr < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (pr == 0) continue;
            if (pfd.revents & (POLLIN | POLLHUP)) {
                char rbuf[1024];
                ssize_t rn = read(pipefd[0], rbuf, sizeof(rbuf));
                if (rn < 0 && errno == EINTR) continue;
                if (rn <= 0) break;
                workerOut.append(rbuf, static_cast<size_t>(rn));
                if (workerOut.size() > 8192) break;
            } else {
                break;
            }
        }
        close(pipefd[0]);

        // Reap worker with bounded waitpid + SIGKILL escalation.
        int status = 0;
        bool reaped = false;
        const uint64_t reapDeadlineMs = opd_idle::uptimeMs() + 500ULL;
        while (opd_idle::uptimeMs() < reapDeadlineMs) {
            pid_t wr = waitpid(wpid, &status, WNOHANG);
            if (wr == wpid || (wr < 0 && errno != EINTR)) {
                reaped = true;
                break;
            }
            usleep(15000);
        }
        if (!reaped) {
            (void)kill(wpid, SIGKILL);
            while (waitpid(wpid, &status, 0) < 0 && errno == EINTR) {}
        }

        bool wasCancelled = false;
        {
            std::lock_guard<std::mutex> lk(gFaceWorkerMutex);
            gActiveFaceWorkerPid = -1;
            wasCancelled = gFaceCancelRequested;
        }

        bool workerOk = false;
        std::string verdict = wasCancelled ? "cancelled" : (timedOutHard ? "timeout" : "timeout");
        if (!wasCancelled) {
            (void)json_detail::findJsonBool(workerOut, "ok", workerOk);
            (void)json_detail::findJsonString(workerOut, "verdict", verdict);
        }

        std::lock_guard<std::mutex> lock(gStateMutex);
        const int64_t now = static_cast<int64_t>(std::time(nullptr));

        if (!workerOk || verdict != "unlocked") {
            bool disarmed = false;
            if (verdict == "spoof" || verdict == "mismatch") {
                disarmed = gFaceRamSession.recordFaceFailure();
            }
            os_log(OS_LOG_DEFAULT, "[opd-unlockd] verify_face failed verdict=%{public}s consecFails=%u disarmed=%d",
                   verdict.c_str(), gFaceRamSession.consecutiveFails(), disarmed ? 1 : 0);
            std::string r = "{\"ok\":false,\"error\":\"" + json_detail::escape(verdict) + "\"";
            r += ",\"faceRamArmed\":" + jsonBool(!disarmed && gFaceRamSession.isArmed(user, now));
            r += ",\"faceConsecutiveFails\":" + std::to_string(gFaceRamSession.consecutiveFails());
            r += "}";
            return r;
        }

        std::string plainPass;
        if (!gFaceRamSession.copyPasswordIfArmed(user, now, plainPass)) {
            return errJson("face_requires_pin_first");
        }
        if (!verifyMacOSPassword(user, plainPass)) {
            secureZeroString(plainPass);
            gFaceRamSession.disarm();
            return "{\"ok\":false,\"error\":\"system_password_changed\",\"forceNativePassword\":true,\"faceRamArmed\":false}";
        }
        gFaceRamSession.recordFaceSuccess(now);
        LockoutState lst = loadLockout();
        recordSuccessfulAuth(lst, now);
        saveLockout(lst);
        if (peer.may.lockScreen) {
            bool clearedStaleCurtain = false;
            {
                std::lock_guard<std::mutex> lk(gCurtainMutex);
                if (gCurtainPolicy.isActive()) {
                    gCurtainPolicy.deactivate();
                    clearedStaleCurtain = true;
                }
            }
            if (clearedStaleCurtain) {
                cancelCurtainWatchdogAsync();
                writeCurtainStateFile(false, -1, 0u, 0ULL);
                kickIdleDisplayMonitor();
                os_log(OS_LOG_DEFAULT, "[opd-unlockd] verify_face (SecurityAgentHelper) cleared preempted curtain state");
            }
        }
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] verify_face OK for user=%{public}s", user.c_str());

        std::string resp = "{\"ok\":true,\"username\":\"" + json_detail::escape(user) + "\"";
        if (peer.may.lockScreen) {
            resp += ",\"password\":\"" + json_detail::escape(plainPass) + "\"";
        } else if (isCurtainCaller) {
            // Hot Curtain Lock NEVER receives the plaintext macOS password; only a one-shot
            // CSPRNG RAM-bound faceToken consumed by curtain_unlock (wiped on screenOff).
            uint64_t nonce = 0ULL;
            if (!randomBytes(reinterpret_cast<uint8_t *>(&nonce), sizeof(nonce)) || nonce == 0ULL) {
                secureZeroString(plainPass);
                return errJson("rng_failed");
            }
            uint64_t tok = 0ULL;
            {
                std::lock_guard<std::mutex> lk(gCurtainMutex);
                tok = gCurtainPolicy.issueFaceVerifiedToken(monoRawMs(), nonce);
            }
            if (tok == 0ULL) {
                secureZeroString(plainPass);
                return errJson("curtain_not_active");
            }
            resp += ",\"faceToken\":" + std::to_string(tok);
        }
        resp += "}";
        secureZeroString(plainPass);
        return resp;
    }

    if (cmd == "claim_idle_lock") {
        return claimIdleLock(peer.uid, peer.pid, peer.audit, peer.path);
    }
    if (cmd == "set_idle_display_enable") {
        @autoreleasepool {
            if (!peer.may.root && !idleDisplayPeerAllowed(peer.uid, peer.pid, peer.audit, peer.path))
                return errJson("unauthorized");
            const int mode = requestedIdleMode(req);
            if (mode < 0) return errJson("bad_request", "expected enabled: bool or mode: 0, 1, 2");
            if (const char *error = setIdleDisplayMode(mode)) return errJson(error);
            return "{\"ok\":true" + idleDisplayFields() + "}";
        }
    }
    if (cmd == "install_face_models") {
        if (!peer.may.root && !peer.may.controlCentre) {
            return errJson("unauthorized");
        }
        std::string srcDir;
        if (!json_detail::findJsonString(req, "dir", srcDir) || srcDir.empty()) {
            return errJson("bad_request", "missing staging dir");
        }
        static std::mutex gFaceInstallMutex;
        std::lock_guard<std::mutex> installLock(gFaceInstallMutex);
        std::string errCode;
        std::string errDetail;
        if (!installFaceModelsFromDir(srcDir, errCode, errDetail)) {
            os_log(OS_LOG_DEFAULT,
                   "[opd-unlockd] install_face_models failed: %{public}s (%{public}s) pid=%d",
                   errCode.c_str(), errDetail.c_str(), peer.pid);
            return errJson(errCode, errDetail);
        }
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] install_face_models PASS (3 MNN models verified, pid=%d)", peer.pid);
        std::lock_guard<std::mutex> stLock(gStateMutex);
        return buildStatusJson();
    }
    std::lock_guard<std::mutex> lock(gStateMutex);
    const int64_t now = static_cast<int64_t>(std::time(nullptr));

    if (cmd == "status") {
        return buildStatusJson();
    }

    if (cmd == "get_display_state") {
        return buildDisplayStateJson();
    }

    if (cmd == "sync_display_state") {
        if (!peer.may.root && !peer.may.controlCentre) {
            return errJson("unauthorized");
        }
        DisplayAlignState prev;
        bool hadPrev = loadDisplayState(prev);
        DisplayAlignState next = hadPrev ? prev : DisplayAlignState{};

        uint64_t u64 = 0;
        bool b = false;
        if (json_detail::findJsonU64(req, "rotationDeg", u64)) {
            next.rotationDeg = normalizeDisplayRotationDeg(static_cast<int>(u64));
        }
        if (json_detail::findJsonU64(req, "scaleMilli", u64)) {
            next.scaleMilli = clampDisplayScaleMilli(static_cast<uint32_t>(u64));
        }
        if (json_detail::findJsonBool(req, "autoRotateEnable", b)) {
            next.autoRotateEnable = b;
        }
        if (json_detail::findJsonBool(req, "rotationLocked", b)) {
            next.rotationLocked = b;
        }
        if (json_detail::findJsonBool(req, "dynamicVolumeKeys", b)) {
            next.dynamicVolumeKeys = b;
        }
        std::string builtinUuid;
        if (json_detail::findJsonString(req, "builtinDisplayUuid", builtinUuid) && !builtinUuid.empty()) {
            next.builtinDisplayUuid = builtinUuid;
        } else if (next.builtinDisplayUuid.empty()) {
            next.builtinDisplayUuid = resolveBuiltinDisplayUuidFromIORegistry();
        }
        next.hasSaved = true;

        if (!hadPrev || !displayAlignStatesEqual(prev, next)) {
            if (!saveDisplayState(next)) {
                return errJson("display_state_save_failed");
            }
            os_log(OS_LOG_DEFAULT,
                   "[opd-unlockd] sync_display_state rot=%u scale=%u autoRot=%d locked=%d dynVol=%d (pid=%d)",
                   next.rotationDeg, next.scaleMilli, (int)next.autoRotateEnable,
                   (int)next.rotationLocked, (int)next.dynamicVolumeKeys, peer.pid);
        }
        bool wsChanged = false;
        bool wsOk = syncSystemWindowServerDisplayRotation(next.rotationDeg, next.scaleMilli, &wsChanged, next.builtinDisplayUuid);
        if (wsChanged || !wsOk) {
            os_log(OS_LOG_DEFAULT,
                   "[opd-unlockd] sync_windowserver_displays rot=%u scale=%u ok=%d changed=%d",
                   next.rotationDeg, next.scaleMilli, wsOk ? 1 : 0, wsChanged ? 1 : 0);
        }
        return buildDisplayStateJson();
    }

    if (cmd == "apply_kernel_rot") {
        if (!peer.may.screenControls) {
            return errJson("unauthorized");
        }
        DisplayAlignState dst;
        bool hasSaved = loadDisplayState(dst);
        uint64_t u64 = 0;
        uint32_t rotDeg = hasSaved ? dst.rotationDeg : 0u;
        if (json_detail::findJsonU64(req, "rotationDeg", u64)) {
            rotDeg = normalizeDisplayRotationDeg(static_cast<int>(u64));
        }
        bool ok = gHidGuard.writeRotation(rotDeg,
                                          hasSaved ? dst.autoRotateEnable : true,
                                          hasSaved ? dst.rotationLocked : false,
                                          hasSaved ? dst.dynamicVolumeKeys : true);
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] apply_kernel_rot rot=%u ok=%d (pid=%d)",
               rotDeg, ok ? 1 : 0, peer.pid);
        return std::string("{\"ok\":") + (ok ? "true" : "false") +
               ",\"rotationDeg\":" + std::to_string(rotDeg) + "}";
    }

    if (cmd == "try_boot_autologin") {
        if (!peer.may.lockScreen) {
            return errJson("unauthorized");
        }
        const bool bootArgOn = isDevAutoLoginBootArgEnabled();
        const bool autoLoginOn = isAutoLoginEnabled();
        const bool markerDone = hasBootAutoLoginMarker();
        if (!shouldAllowColdBootAutoLogin(bootArgOn, autoLoginOn, markerDone, peer.may.lockScreen)) {
            const char *why = !bootArgOn ? "boot_arg_disabled"
                            : !autoLoginOn ? "autologin_disabled"
                            : "already_used_this_boot";
            os_log(OS_LOG_DEFAULT, "[opd-unlockd] try_boot_autologin skipped: %{public}s", why);
            return errJson(why);
        }
        std::string user;
        if (!getAutoLoginUser(user)) {
            return errJson("autologin_user_missing");
        }
        std::string plainPass;
        if (!readKcPasswordFile(plainPass)) {
            os_log(OS_LOG_DEFAULT, "[opd-unlockd] try_boot_autologin skipped: /etc/kcpassword unreadable");
            return errJson("kcpassword_missing");
        }
        if (!verifyMacOSPassword(user, plainPass)) {
            secureZeroString(plainPass);
            os_log(OS_LOG_DEFAULT, "[opd-unlockd] try_boot_autologin skipped: /etc/kcpassword password mismatch");
            return errJson("kcpassword_mismatch");
        }
        // Mark BEFORE returning so subsequent power-button locks / logouts ALWAYS show lockscreen UI.
        (void)markBootAutoLoginDone();
        gFaceRamSession.arm(user, plainPass, now);
        LockoutState lst = loadLockout();
        recordSuccessfulAuth(lst, now);
        saveLockout(lst);
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] try_boot_autologin OK for user=%{public}s (autologin=1 cold boot)",
               user.c_str());

        std::string resp = "{\"ok\":true,\"username\":\"" + json_detail::escape(user) +
                           "\",\"password\":\"" + json_detail::escape(plainPass) + "\"}";
        secureZeroString(plainPass);
        return resp;
    }

    if (cmd == "touch_acquire") {
        if (!peer.may.screenControls) {
            return errJson("unauthorized");
        }
        // If Path 2B SecurityAgentHelper preempts an active Hot Curtain Lock (external hard lock),
        // deactivate the orphaned root curtain state immediately so the watchdog, 12s auto-off,
        // and /var/run/opd-unlock-curtain.state never linger onto the unlocked desktop.
        if (peer.may.lockScreen) {
            bool clearedCurtain = false;
            {
                std::lock_guard<std::mutex> lk(gCurtainMutex);
                if (gCurtainPolicy.isActive()) {
                    gCurtainPolicy.deactivate();
                    clearedCurtain = true;
                }
            }
            if (clearedCurtain) {
                cancelCurtainWatchdogAsync();
                writeCurtainStateFile(false, -1, 0u, 0ULL);
                cancelActiveFaceWorker();
                kickIdleDisplayMonitor();
                os_log(OS_LOG_DEFAULT, "[opd-unlockd] touch_acquire (SecurityAgentHelper) deactivated preempted curtain state");
            }
        }
        uint32_t prev = gHidGuard.acquireDirectTouch();
        gAudioSpinGuard.notifyTouchAcquire();
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] touch_acquire prevMode=%u (pid=%d uid=%u lockScreen=%d program=%{public}s)",
               prev, peer.pid, peer.uid, (int)peer.may.lockScreen, peer.program.c_str());
        return "{\"ok\":true,\"prevMode\":" + std::to_string(prev) + "}";
    }

    if (cmd == "touch_release") {
        if (!peer.may.screenControls) {
            return errJson("unauthorized");
        }
        gAudioSpinGuard.notifyTouchRelease();
        uint32_t restored = gHidGuard.releaseDirectTouch();
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] touch_release restoredMode=%u (pid=%d)", restored, peer.pid);
        return "{\"ok\":true,\"restoredMode\":" + std::to_string(restored) + "}";
    }

    if (cmd == "verify_pin" || cmd == "verify_pattern") {
        std::string rawSecret;
        if (!json_detail::findJsonString(req, "secret", rawSecret)) {
            return errJson("bad_request", "missing secret");
        }
        const bool isCurtainOwner = isVerifiedCurtainOwner(peer);
        if (!mayTrySecret(peer.may) && !peer.may.keyboardHost && !isCurtainOwner) {
            // Not an attempt. If this is the lock screen after all, at a place we do not know, it goes to the macOS password (verify_native).
            secureZeroString(rawSecret);
            os_log(OS_LOG_DEFAULT, "[opd-unlockd] %{public}s refused: uid=%u program=%{public}s",
                   cmd.c_str(), peer.uid, peer.program.c_str());
            return "{\"ok\":false,\"error\":\"helper_unrecognised\",\"forceNativePassword\":true}";
        }
        const bool isKeyboardHostOnly = peer.may.keyboardHost && !mayTrySecret(peer.may) && !isCurtainOwner;
        if (isKeyboardHostOnly) {
            // Reject unlocked, off-console, or non-GUI audit peers before touching the vault.
            const KeyboardHostSessionMatch preVaultMatch =
                readKeyboardHostSessionMatch(peer.uid, peer.audit, static_cast<uid_t>(peer.uid));
            if (!keyboardHostSessionAuthorized(preVaultMatch)) {
                secureZeroString(rawSecret);
                os_log_error(OS_LOG_DEFAULT,
                             "[opd-unlockd] %{public}s refused pre-vault: keyboardHost uid=%u audit=%u locked=%d onConsole=%d auditOk=%d",
                             cmd.c_str(), peer.uid, peer.audit,
                             (int)preVaultMatch.consoleLocked, (int)preVaultMatch.onConsole,
                             (int)preVaultMatch.auditMatchesConsole);
                return "{\"ok\":false,\"error\":\"lock_host_inactive\"}";
            }
        }

        VaultEnvelope env;
        if (!loadVault(env)) {
            secureZeroString(rawSecret);
            return "{\"ok\":false,\"error\":\"vault_corrupt\",\"forceNativePassword\":true}";
        }

        uid_t ownerUid = UINT32_MAX;
        KeyboardHostSessionMatch sessionMatch{};
        if (isKeyboardHostOnly) {
            struct passwd pwBuf{};
            struct passwd *ownerPw = nullptr;
            char strBuf[1024];
            if (getpwnam_r(env.username.c_str(), &pwBuf, strBuf, sizeof(strBuf), &ownerPw) == 0 &&
                ownerPw != nullptr) {
                ownerUid = ownerPw->pw_uid;
                sessionMatch = readKeyboardHostSessionMatch(peer.uid, peer.audit, ownerUid);
            }
        }
        const SecretVerifyAccess access = checkSecretVerifyAccess(
            peer.may, isCurtainOwner, sessionMatch);
        if (access == SecretVerifyAccess::LockHostInactive) {
            secureZeroString(rawSecret);
            os_log_error(OS_LOG_DEFAULT,
                         "[opd-unlockd] %{public}s refused: keyboardHost uid=%u audit=%u locked=%d onConsole=%d uidOk=%d auditOk=%d",
                         cmd.c_str(), peer.uid, peer.audit,
                         (int)sessionMatch.consoleLocked, (int)sessionMatch.onConsole,
                         (int)sessionMatch.uidMatchesOwner, (int)sessionMatch.auditMatchesConsole);
            return "{\"ok\":false,\"error\":\"lock_host_inactive\"}";
        }
        if (access == SecretVerifyAccess::HelperUnrecognised) {
            secureZeroString(rawSecret);
            return "{\"ok\":false,\"error\":\"helper_unrecognised\",\"forceNativePassword\":true}";
        }

        LockoutState lst = loadLockout();
        LockoutDecision pre = evaluateLockout(lst, now);
        if (!pre.allowed) {
            secureZeroString(rawSecret);
            std::string r = "{\"ok\":false,\"error\":\"locked_out\"";
            r += ",\"failCount\":" + std::to_string(pre.failCount);
            r += ",\"cooldownRemaining\":" + std::to_string(pre.cooldownRemaining);
            r += ",\"triesUntilNextLock\":" + std::to_string(pre.triesUntilNextLock);
            r += ",\"forceNativePassword\":" + jsonBool(pre.forceNativePassword) + "}";
            return r;
        }

        std::string hwUuid = getHardwareUuid();
        if (hwUuid.empty()) {
            secureZeroString(rawSecret);
            return "{\"ok\":false,\"error\":\"hw_uuid_missing\",\"forceNativePassword\":true}";
        }

        std::string canonical;
        const VaultSlot *slot = nullptr;
        const char *slotName = nullptr;
        if (cmd == "verify_pin") {
            if (!normalizePin(rawSecret, canonical)) {
                secureZeroString(rawSecret);
                return errJson("invalid_pin_format");
            }
            slot = &env.pinSlot;
            slotName = "pin";
        } else {
            std::vector<uint8_t> rawNodes, normNodes;
            if (!parsePatternString(rawSecret, rawNodes) || !normalizePattern(rawNodes, normNodes)) {
                secureZeroString(rawSecret);
                return errJson("invalid_pattern_format");
            }
            canonical = patternToCanonicalString(normNodes);
            slot = &env.patternSlot;
            slotName = "pattern";
        }
        secureZeroString(rawSecret);

        std::string plainPass;
        bool decOk = decryptSlot(*slot, canonical, env.username, hwUuid, env.version, slotName, plainPass);
        secureZeroString(canonical);

        if (!decOk) {
            LockoutDecision after = recordFailedAttempt(lst, now);
            saveLockout(lst);
            os_log(OS_LOG_DEFAULT, "[opd-unlockd] %{public}s failed (failCount=%u cooldown=%us forceNative=%d)",
                   cmd.c_str(), after.failCount, after.cooldownRemaining, (int)after.forceNativePassword);
            std::string r = "{\"ok\":false,\"error\":\"wrong_secret\"";
            r += ",\"failCount\":" + std::to_string(after.failCount);
            r += ",\"cooldownRemaining\":" + std::to_string(after.cooldownRemaining);
            r += ",\"triesUntilNextLock\":" + std::to_string(after.triesUntilNextLock);
            r += ",\"forceNativePassword\":" + jsonBool(after.forceNativePassword) + "}";
            return r;
        }

        // Verify decrypted password still matches live macOS OpenDirectory password (self-healing!)
        if (!verifyMacOSPassword(env.username, plainPass)) {
            secureZeroString(plainPass);
            gFaceRamSession.disarm();
            os_log(OS_LOG_DEFAULT, "[opd-unlockd] Vault decrypted OK but macOS password has changed!");
            return "{\"ok\":false,\"error\":\"system_password_changed\",\"forceNativePassword\":true,\"faceRamArmed\":false}";
        }

        // Re-verify active foreground console lock + audit session BEFORE any
        // state mutation (face-RAM arm / lockout reset) and BEFORE releasing the
        // decrypted password to a keyboardHost peer: if the user unlocked or
        // switched off console during PBKDF2, fail closed with zero side effects.
        const KeyboardHostSessionMatch postMatch = isKeyboardHostOnly
            ? readKeyboardHostSessionMatch(peer.uid, peer.audit, ownerUid)
            : KeyboardHostSessionMatch{};
        const bool keyboardMayReceive = isKeyboardHostOnly && keyboardHostSessionAuthorized(postMatch);
        if (isKeyboardHostOnly && !keyboardMayReceive) {
            secureZeroString(plainPass);
            os_log(OS_LOG_DEFAULT,
                   "[opd-unlockd] %{public}s OK but password withheld (peer=keyboardHost uid=%u audit=%u locked=%d onConsole=%d auditOk=%d)",
                   cmd.c_str(), peer.uid, peer.audit,
                   (int)postMatch.consoleLocked, (int)postMatch.onConsole, (int)postMatch.auditMatchesConsole);
            return "{\"ok\":false,\"error\":\"lock_host_inactive\"}";
        }

        gFaceRamSession.arm(env.username, plainPass, now);
        recordSuccessfulAuth(lst, now);
        saveLockout(lst);
        if (isCurtainOwner || peer.may.lockScreen) {
            bool hadCurtain = false;
            {
                std::lock_guard<std::mutex> lk(gCurtainMutex);
                hadCurtain = gCurtainPolicy.isActive();
                if (hadCurtain) gCurtainPolicy.deactivate();
            }
            if (hadCurtain || isCurtainOwner) {
                cancelCurtainWatchdogAsync();
                writeCurtainStateFile(false, -1, 0u, 0ULL);
                cancelActiveFaceWorker();
                if (isCurtainOwner) {
                    gAudioSpinGuard.notifyTouchRelease();
                    (void)gHidGuard.releaseDirectTouch();
                }
                kickIdleDisplayMonitor();
            }
        }

        os_log(OS_LOG_DEFAULT, "[opd-unlockd] %{public}s OK for user=%{public}s (peer=%{public}s)",
               cmd.c_str(), env.username.c_str(),
               peer.may.lockScreen ? "SecurityAgentHelper" : (isCurtainOwner ? "curtain" : (isKeyboardHostOnly ? "keyboardHost" : "root")));

        std::string resp = "{\"ok\":true,\"username\":\"" + json_detail::escape(env.username) + "\"";
        // ONLY release decrypted password to verified SecurityAgentHelper-arm64,
        // or to the owner's OPDTouchControl keyboard host while the Aqua session
        // is verifiably locked.
        if (peer.may.lockScreen || keyboardMayReceive) {
            resp += ",\"password\":\"" + json_detail::escape(plainPass) + "\"";
        }
        resp += "}";
        secureZeroString(plainPass);
        return resp;
    }

    if (cmd == "verify_native") {
        std::string user, pass;
        if (!json_detail::findJsonString(req, "username", user) ||
            !json_detail::findJsonString(req, "password", pass)) {
            secureZeroString(pass);
            return errJson("bad_request");
        }
        bool ok = verifyMacOSPassword(user, pass);
        if (ok) {
            bool clearedCurtain = false;
            bool isCurtainCaller = false;
            uint32_t curtainOwnerUid = 0u;
            if (isVerifiedCurtainOwner(peer, &curtainOwnerUid)) {
                isCurtainCaller = true;
                // Security: verify that the authenticated macOS username actually belongs to the locked
                // curtain owner UID BEFORE mutating gFaceRamSession or clearing global lockout!
                struct passwd *pw = getpwnam(user.c_str());
                if (!pw || static_cast<uint32_t>(pw->pw_uid) != curtainOwnerUid) {
                    secureZeroString(pass);
                    os_log_error(OS_LOG_DEFAULT,
                                 "[opd-unlockd] verify_native user=%{public}s does not match curtain ownerUid=%u; curtain kept locked",
                                 user.c_str(), curtainOwnerUid);
                    return errJson("wrong_user_for_curtain");
                }
            }
            // Only arm gFaceRamSession if no enrolled face_vault belongs to a different user.
            FaceVaultEnvelope fenvCheck;
            const bool canArmFaceForUser = !loadFaceVault(fenvCheck) || fenvCheck.username.empty() || fenvCheck.username == user;
            if (canArmFaceForUser) {
                gFaceRamSession.arm(user, pass, now);
            }
            secureZeroString(pass);
            LockoutState lst = loadLockout();
            recordSuccessfulAuth(lst, now);
            saveLockout(lst);
            if (isCurtainCaller || peer.may.lockScreen) {
                std::lock_guard<std::mutex> lk(gCurtainMutex);
                if (gCurtainPolicy.isActive() && (!isCurtainCaller || gCurtainPolicy.state().ownerUid == curtainOwnerUid)) {
                    gCurtainPolicy.deactivate();
                    clearedCurtain = true;
                }
            }
            if (clearedCurtain) {
                cancelCurtainWatchdogAsync();
                writeCurtainStateFile(false, -1, 0u, 0ULL);
                cancelActiveFaceWorker();
                if (isCurtainCaller) {
                    gAudioSpinGuard.notifyTouchRelease();
                    (void)gHidGuard.releaseDirectTouch();
                }
                kickIdleDisplayMonitor();
            }
            os_log(OS_LOG_DEFAULT, "[opd-unlockd] verify_native OK for user=%{public}s; lockout cleared", user.c_str());
            return "{\"ok\":true}";
        }
        secureZeroString(pass);
        return errJson("wrong_password");
    }

    // ---- Admin / Configuration Mutations ----
    if (cmd == "setup_pin" || cmd == "setup_pattern") {
        std::string user, pass, secret;
        if (!json_detail::findJsonString(req, "username", user) ||
            !json_detail::findJsonString(req, "password", pass) ||
            !json_detail::findJsonString(req, "secret", secret)) {
            secureZeroString(pass);
            secureZeroString(secret);
            return errJson("bad_request");
        }
        if (!verifyMacOSPassword(user, pass)) {
            secureZeroString(pass);
            secureZeroString(secret);
            return errJson("invalid_macos_password");
        }
        std::string hwUuid = getHardwareUuid();
        if (hwUuid.empty()) {
            secureZeroString(pass);
            secureZeroString(secret);
            return errJson("hw_uuid_missing");
        }

        VaultEnvelope env;
        if (!loadVault(env)) {
            env = VaultEnvelope{};
            env.username = user;
        } else {
            env.username = user;
        }

        uint8_t salt[kSaltLen], iv[kIvLen];
        if (!randomBytes(salt, sizeof(salt)) || !randomBytes(iv, sizeof(iv))) {
            secureZeroString(pass);
            secureZeroString(secret);
            return errJson("rng_failed");
        }

        bool encOk = false;
        if (cmd == "setup_pin") {
            std::string normPin;
            if (!normalizePin(secret, normPin)) {
                secureZeroString(pass);
                secureZeroString(secret);
                return errJson("invalid_pin_format");
            }
            encOk = encryptSlot(normPin, pass, user, hwUuid, "pin", salt, iv, kDefaultPbkdf2Iters, env.pinSlot);
            env.pinSlot.pinLength = static_cast<uint32_t>(normPin.size());
            if (!env.patternSlot.enabled) env.defaultMode = "pin";
            secureZeroString(normPin);
        } else {
            std::vector<uint8_t> rawNodes, normNodes;
            if (!parsePatternString(secret, rawNodes) || !normalizePattern(rawNodes, normNodes)) {
                secureZeroString(pass);
                secureZeroString(secret);
                return errJson("invalid_pattern_format");
            }
            std::string canonical = patternToCanonicalString(normNodes);
            encOk = encryptSlot(canonical, pass, user, hwUuid, "pattern", salt, iv, kDefaultPbkdf2Iters, env.patternSlot);
            if (!env.pinSlot.enabled) env.defaultMode = "pattern";
            secureZeroString(canonical);
        }
        secureZeroString(pass);
        secureZeroString(secret);

        if (!encOk || !saveVault(env)) {
            return errJson("vault_save_failed");
        }
        LockoutState lst = loadLockout();
        recordSuccessfulAuth(lst, now);
        saveLockout(lst);
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] %{public}s saved for user=%{public}s", cmd.c_str(), user.c_str());
        return buildStatusJson();
    }

    if (cmd == "setup_face") {
        if (!peer.may.root && !peer.may.controlCentre) {
            return errJson("unauthorized");
        }
        std::string user, pass, tplHex;
        uint64_t tplCount = 0;
        bool requireLive = true;
        if (!json_detail::findJsonString(req, "username", user) ||
            !json_detail::findJsonString(req, "password", pass) ||
            !json_detail::findJsonString(req, "templatesHex", tplHex) ||
            !json_detail::findJsonU64(req, "templateCount", tplCount)) {
            secureZeroString(pass);
            return errJson("bad_request");
        }
        (void)json_detail::findJsonBool(req, "requireLiveness", requireLive);
        if (!verifyMacOSPassword(user, pass)) {
            secureZeroString(pass);
            return errJson("invalid_macos_password");
        }
        if (tplCount == 0u || tplCount > kFaceMaxTemplates) {
            secureZeroString(pass);
            return errJson("invalid_template_count");
        }
        std::vector<uint8_t> rawBlob;
        if (!fromHex(tplHex, rawBlob) || rawBlob.size() != static_cast<size_t>(tplCount) * kFaceEmbedBytes) {
            secureZeroString(pass);
            return errJson("invalid_template_blob");
        }
        constexpr size_t kDim = kFaceEmbedBytes / sizeof(float);
        for (uint64_t t = 0; t < tplCount; ++t) {
            double normSq = 0.0;
            for (size_t i = 0; i < kDim; ++i) {
                float v = 0.0f;
                std::memcpy(&v, rawBlob.data() + (static_cast<size_t>(t) * kDim + i) * sizeof(float), sizeof(float));
                if (!std::isfinite(v)) {
                    secureZero(rawBlob.data(), rawBlob.size());
                    secureZeroString(pass);
                    return errJson("invalid_template_values");
                }
                normSq += static_cast<double>(v) * static_cast<double>(v);
            }
            if (!(normSq > 1e-12)) {
                secureZero(rawBlob.data(), rawBlob.size());
                secureZeroString(pass);
                return errJson("invalid_template_values");
            }
        }
        std::string hwUuid = getHardwareUuid();
        if (hwUuid.empty()) {
            secureZeroString(pass);
            return errJson("hw_uuid_missing");
        }
        uint8_t salt[kSaltLen], iv[kIvLen];
        if (!randomBytes(salt, sizeof(salt)) || !randomBytes(iv, sizeof(iv))) {
            secureZeroString(pass);
            return errJson("rng_failed");
        }
        FaceVaultEnvelope fenv;
        const bool encOk = encryptFaceTemplates(rawBlob, static_cast<uint32_t>(tplCount),
                                                user, hwUuid, /*enabled=*/true, requireLive,
                                                salt, iv, fenv);
        if (!rawBlob.empty()) secureZero(rawBlob.data(), rawBlob.size());
        if (!encOk || !saveFaceVault(fenv)) {
            secureZeroString(pass);
            return errJson("face_vault_save_failed");
        }
        // Immediately arm RAM session so user can test face unlock on next lock without re-entering PIN.
        gFaceRamSession.arm(user, pass, now);
        secureZeroString(pass);
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] setup_face saved %llu templates for user=%{public}s live=%d",
               static_cast<unsigned long long>(tplCount), user.c_str(), requireLive ? 1 : 0);
        return buildStatusJson();
    }

    if (cmd == "delete_face") {
        if (!peer.may.root) {
            FaceVaultEnvelope fenv;
            const bool hasVault = loadFaceVault(fenv);
            std::string user, pass;
            if (!json_detail::findJsonString(req, "username", user) ||
                !json_detail::findJsonString(req, "password", pass) ||
                (hasVault && user != fenv.username) ||
                !verifyMacOSPassword(user, pass)) {
                secureZeroString(pass);
                return errJson("invalid_macos_password");
            }
            secureZeroString(pass);
        }
        cancelActiveFaceWorker();
        gFaceRamSession.disarm();
        if (!deleteFaceVault()) return errJson("face_vault_delete_failed");
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] delete_face OK");
        return buildStatusJson();
    }

    if (cmd == "set_face_prefs") {
        FaceVaultEnvelope fenv;
        if (!loadFaceVault(fenv)) return errJson("face_not_enrolled");

        bool hasEnabled = false, reqEnabled = fenv.enabled;
        bool hasLive = false, reqLive = fenv.requireLiveness;
        hasEnabled = json_detail::findJsonBool(req, "faceEnabled", reqEnabled);
        hasLive    = json_detail::findJsonBool(req, "faceRequireLiveness", reqLive);
        const bool wantsEnableFace      = hasEnabled && reqEnabled && !fenv.enabled;
        const bool wantsDisableLiveness = hasLive && !reqLive && fenv.requireLiveness;

        bool passwordOk = false;
        std::string pass;
        if (!peer.may.root && (wantsEnableFace || wantsDisableLiveness)) {
            std::string user;
            if (json_detail::findJsonString(req, "username", user) &&
                json_detail::findJsonString(req, "password", pass) &&
                user == fenv.username) {
                passwordOk = verifyMacOSPassword(user, pass);
            }
        }
        if (!mayMutateFacePrefs(peer.may, wantsEnableFace, wantsDisableLiveness, passwordOk)) {
            secureZeroString(pass);
            return errJson((wantsEnableFace || wantsDisableLiveness) ? "invalid_macos_password" : "unauthorized");
        }

        if (hasEnabled) {
            fenv.enabled = reqEnabled;
            if (!reqEnabled) {
                cancelActiveFaceWorker();
                gFaceRamSession.disarm();
            } else if (passwordOk && !pass.empty()) {
                gFaceRamSession.arm(fenv.username, pass, now);
            }
        }
        secureZeroString(pass);
        if (hasLive) {
            fenv.requireLiveness = reqLive;
        }
        if (!saveFaceVault(fenv)) return errJson("face_vault_save_failed");
        return buildStatusJson();
    }

    if (cmd == "set_prefs") {
        VaultEnvelope env;
        if (!loadVault(env)) {
            return errJson("vault_missing");
        }
        std::string dm, hand;
        bool hp = false;
        if (json_detail::findJsonString(req, "defaultMode", dm)) {
            if ((dm == "pin" && env.pinSlot.enabled) || (dm == "pattern" && env.patternSlot.enabled)) {
                env.defaultMode = dm;
            }
        }
        if (json_detail::findJsonString(req, "handedness", hand)) {
            if (hand == "center" || hand == "left" || hand == "right") {
                env.handedness = hand;
            }
        }
        if (json_detail::findJsonBool(req, "hidePattern", hp)) {
            env.hidePattern = hp;
        }
        if (!saveVault(env)) return errJson("vault_save_failed");
        return buildStatusJson();
    }

    if (cmd == "enable_authdb") {
        if (!peer.may.root) {
            std::string user, pass;
            if (!json_detail::findJsonString(req, "username", user) ||
                !json_detail::findJsonString(req, "password", pass) ||
                !verifyMacOSPassword(user, pass)) {
                secureZeroString(pass);
                return errJson("invalid_macos_password");
            }
            secureZeroString(pass);
        }
        std::string err;
        if (!enableAuthDb(err)) return errJson("enable_authdb_failed", err);
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] enable_authdb OK");
        return buildStatusJson();
    }

    if (cmd == "disable_authdb") {
        bool reAuto = false;
        (void)json_detail::findJsonBool(req, "reenableAutoLogin", reAuto);
        if (!peer.may.root && !peer.may.controlCentre) {
            return errJson("unauthorized");
        }
        bool passwordOk = false;
        if (!peer.may.root) {
            std::string user, pass;
            passwordOk = json_detail::findJsonString(req, "username", user) &&
                         json_detail::findJsonString(req, "password", pass) &&
                         verifyMacOSPassword(user, pass);
            secureZeroString(pass);
        }
        if (!mayDisableAuthDb(peer.may, passwordOk)) {
            return errJson("invalid_macos_password");
        }
        std::string err;
        if (!disableAuthDb(reAuto, err)) return errJson("disable_authdb_failed", err);
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] disable_authdb OK (autoLogin=%d)", (int)reAuto);
        return buildStatusJson();
    }

    if (cmd == "reset_lockout") {
        if (!peer.may.root) {
            std::string user, pass;
            if (!json_detail::findJsonString(req, "username", user) ||
                !json_detail::findJsonString(req, "password", pass) ||
                !verifyMacOSPassword(user, pass)) {
                secureZeroString(pass);
                return errJson("invalid_macos_password");
            }
            secureZeroString(pass);
        }
        LockoutState lst;
        recordSuccessfulAuth(lst, now);
        saveLockout(lst);
        return buildStatusJson();
    }

    return errJson("unknown_cmd", cmd);
}

void handleClient(int cfd) {
    int one = 1;
    setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    struct timeval tv = { 5, 0 };
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    PeerInfo peer = inspectPeer(cfd);
    std::string req;
    char buf[4096];
    ssize_t n;
    while ((n = read(cfd, buf, sizeof(buf))) > 0) {
        req.append(buf, static_cast<size_t>(n));
        if (req.find('\n') != std::string::npos || req.size() > 65536) break;
    }
    secureZero(buf, sizeof(buf));

    std::string resp = handleRequest(req, peer);
    secureZeroString(req);
    resp.push_back('\n');

    size_t off = 0;
    while (off < resp.size()) {
        ssize_t w = write(cfd, resp.data() + off, resp.size() - off);
        if (w <= 0) break;
        off += static_cast<size_t>(w);
    }
    secureZeroString(resp);
    close(cfd);
}

} // namespace

int main() {
    if (getuid() != 0) {
        fprintf(stderr, "opd-unlockd must run as root\n");
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa = {};
    sa.sa_handler = onSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; // No SA_RESTART so SIGTERM/SIGINT wakes accept() for clean SIGCONT shutdown
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGINT, &sa, nullptr);

    ensureBaseDir();
    {
        DisplayAlignState bootDst;
        if (loadDisplayState(bootDst)) {
            bool wsChanged = false;
            bool wsOk = syncSystemWindowServerDisplayRotation(bootDst.rotationDeg, bootDst.scaleMilli, &wsChanged, bootDst.builtinDisplayUuid);
            if (wsChanged || !wsOk) {
                os_log(OS_LOG_DEFAULT,
                       "[opd-unlockd] startup sync_windowserver_displays rot=%u scale=%u ok=%d changed=%d",
                       bootDst.rotationDeg, bootDst.scaleMilli, wsOk ? 1 : 0, wsChanged ? 1 : 0);
            }
        }
    }
    gAudioSpinGuard.start();

    unlink(kSockPath);
    int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sfd < 0) {
        perror("socket");
        return 1;
    }
    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    strlcpy(addr.sun_path, kSockPath, sizeof(addr.sun_path));
    if (bind(sfd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        perror("bind");
        close(sfd);
        return 1;
    }
    chmod(kSockPath, 0666);
    if (listen(sfd, 16) != 0) {
        perror("listen");
        close(sfd);
        return 1;
    }

    os_log(OS_LOG_DEFAULT, "[opd-unlockd] Listening on %{public}s (pid=%d)", kSockPath, getpid());

    // Clean any stale curtain state file from a previous daemon crash/reboot before serving.
    writeCurtainStateFile(false, -1, 0u, 0ULL);
    gCurtainWatchdogQueue = dispatch_queue_create("org.unixnu.opdunlock.curtain-watchdog", DISPATCH_QUEUE_SERIAL);

    startIdleDisplayMonitor();
    startScreenWaitBridge();
    while (gRunning) {
        int cfd = accept(sfd, nullptr, nullptr);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        std::thread(handleClient, cfd).detach();
    }

    cancelCurtainWatchdogAsync();
    writeCurtainStateFile(false, -1, 0u, 0ULL);
    cancelActiveFaceWorker();
    {
        std::lock_guard<std::mutex> lock(gStateMutex);
        gFaceRamSession.disarm();
    }
    gAudioSpinGuard.shutdown();
    close(sfd);
    unlink(kSockPath);
    _exit(0); // Clean fast exit so detached kernel-blocking screen_wait thread never touches destroyed globals.
}

void evaluateCurtainForIdle(uint32_t expectedUid,
                            bool screenOff,
                            bool hwClear,
                            uint64_t wakeAgeSec,
                            uint64_t hidIdleSec,
                            uint64_t inputAgeSec,
                            bool &outCurtainLocked,
                            bool &outShouldAutoOff,
                            uint64_t &outSecondsLeft) {
    outCurtainLocked = false;
    outShouldAutoOff = false;
    outSecondsLeft = UINT64_MAX;
    if (expectedUid == 0u) return;

    opd_curtain::CurtainSnapshot snap;
    bool shouldOff = false;
    uint64_t leftSec = UINT64_MAX;
    {
        std::lock_guard<std::mutex> lk(gCurtainMutex);
        if (!gCurtainPolicy.isActive()) return;
        snap = gCurtainPolicy.state();
        if (snap.ownerUid != expectedUid) return;
        const uint64_t nowMono = monoRawMs();
        shouldOff = gCurtainPolicy.shouldAutoScreenOff(screenOff, hwClear, wakeAgeSec, hidIdleSec, inputAgeSec, nowMono);
        leftSec = gCurtainPolicy.secondsUntilAutoScreenOff(wakeAgeSec, hidIdleSec, inputAgeSec, nowMono);
    }
    // Independently verify owner process is still alive (prevents stale state if exit races).
    if (procBirthUs(snap.ownerPid, snap.ownerUid, kControlCentreProgram) != snap.ownerBirthUs) {
        return;
    }
    outCurtainLocked = true;
    outShouldAutoOff = shouldOff;
    outSecondsLeft = leftSec;
}
