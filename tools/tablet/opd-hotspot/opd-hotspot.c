// SPDX-License-Identifier: BSD-2-Clause-Patent
// opd-hotspot: the tablet's own hotspot, for other devices to use its internet connection.
//
// Three parts belong together: the access point (kern.opd2515.hotspot, WPA2 on the channel of the tablet's own Wi-Fi connection), macOS's address
// server and translation (vmnet in shared mode, which makes a bridge), and the access point's interface as a member of that bridge. What to do when is
// decided in hotspot-core.h; this file does it.
//
// launchd holds the socket and starts the service when somebody asks (../OPDTouchControl/OPDHotspotView.swift, or this program with an argument). It
// ends by itself some seconds after the last question while the hotspot is off. SIGTERM takes everything down first.
// Name and passphrase are in a file that only root reads; they are in no log and no program's arguments, the passphrase in no answer to `status`.
// Administrators can get at the passphrase, see hotMaySee.
//
//   opd-hotspot status | on | off | show | keep <0|1> | idle <minutes, 0 = never> | set      needs root or an administrator
//     set: reads the name and then the passphrase from the input, an empty line leaves it as it is      show: root only, prints the passphrase
// Build on the tablet: clang -O2 -Wall -o opd-hotspot opd-hotspot.c -framework vmnet -framework IOKit -framework CoreFoundation
#define __STDC_WANT_LIB_EXT1__ 1   // memset_s
#include "hotspot-core.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <arpa/inet.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <launch.h>
#include <libproc.h>
#include <mach/mach.h>
#include <net/if.h>
#include <notify.h>
#include <readpassphrase.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/qos.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/ucred.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <vmnet/vmnet.h>
#include <xpc/xpc.h>

#define SOCKET_PATH  "/var/run/org.unixnu.opd-hotspot.sock"
#define SETTINGS_DIR "/var/db/opd-hotspot"
#define SETTINGS     SETTINGS_DIR "/settings"
#define NOTE         "org.unixnu.opd.hotspot"   // posted when the state has changed
enum { LINGER = 15 };                           // seconds; more than launchd's 10 between two starts

static dispatch_queue_t queue, vmQueue;         // everything below belongs to `queue`
static HotConf conf;
static HotRun run;
static char bootId[40];
static bool leaving;
static double lastAsked;

static double now(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9; }

static void say(const char *what, const char *detail) {
    char at[32];
    const time_t t = time(NULL);
    struct tm tm;
    strftime(at, sizeof(at), "%m-%d %H:%M:%S", localtime_r(&t, &tm));
    printf("%s %s%s%s\n", at, what, detail[0] ? ": " : "", detail);
    fflush(stdout);
    if (ftello(stdout) > 256 * 1024) { rewind(stdout); (void)ftruncate(fileno(stdout), 0); }
}

// ---- Settings ----

static void save(void) {
    char text[HOT_TEXT];
    strlcpy(conf.boot, bootId, sizeof(conf.boot));
    const size_t len = hotConfWrite(&conf, text, sizeof(text));
    (void)mkdir(SETTINGS_DIR, 0700);
    (void)unlink(SETTINGS ".new");
    const int fd = open(SETTINGS ".new", O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    bool ok = fd >= 0 && len > 0 && write(fd, text, len) == (ssize_t)len && fsync(fd) == 0;
    if (fd >= 0) close(fd);
    ok = ok && rename(SETTINGS ".new", SETTINGS) == 0;
    memset_s(text, sizeof(text), 0, sizeof(text));
    if (!ok) say("settings not saved", strerror(errno));
}

static void load(void) {
    char text[HOT_TEXT] = "";
    const int fd = open(SETTINGS, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    struct stat st;
    if (fd >= 0) {
        if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == 0 && (st.st_mode & 077) == 0) {
            const ssize_t n = read(fd, text, sizeof(text) - 1);
            text[n > 0 ? n : 0] = 0;
        } else {
            say("settings not used", "the file is not root's alone");
        }
        close(fd);
    }
    hotConfRead(text, &conf);
    memset_s(text, sizeof(text), 0, sizeof(text));
    if (hotConfOk(&conf)) return;
    for (int i = 0; i < HOT_FIRST_PASS; ++i) conf.pass[i] = hotAlphabet[arc4random_uniform(sizeof(hotAlphabet) - 1)];
    conf.pass[HOT_FIRST_PASS] = 0;
    conf.passLen = HOT_FIRST_PASS;
    save();
}

// ---- Interfaces and bridges ----
// The bridge's requests go through SIOCSDRVSPEC and SIOCGDRVSPEC. Their numbers and these two structures are those of xnu, bsd/net/if_bridgevar.h.

enum { BRIDGE_ADD = 0, BRIDGE_REMOVE = 1, BRIDGE_MEMBERS = 6 };
#pragma pack(4)
typedef struct {
    char     name[IFNAMSIZ];
    uint32_t flags, stpFlags, cost;
    uint8_t  port, priority, protocol, role, state;
    uint32_t addresses, addressesMost, addressesOver;
    uint8_t  pad[32];
} BridgeMember;
typedef struct { uint32_t len; void *list; } BridgeList;
#pragma pack()
_Static_assert(sizeof(BridgeMember) == 80 && sizeof(BridgeList) == 12, "if_bridgevar.h");

static int control(unsigned long request, void *with) {
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    const int rc = ioctl(fd, request, with), why = errno;
    close(fd);
    errno = why;
    return rc;
}

static int bridgeDo(const char *bridge, unsigned long what, void *with, size_t len) {
    struct ifdrv d;
    memset(&d, 0, sizeof(d));
    strlcpy(d.ifd_name, bridge, sizeof(d.ifd_name));
    d.ifd_cmd = what;
    d.ifd_len = len;
    d.ifd_data = with;
    return control(what == BRIDGE_MEMBERS ? SIOCGDRVSPEC : SIOCSDRVSPEC, &d);
}

static int bridgeMember(const char *bridge, const char *member, unsigned long what) {
    BridgeMember m;
    memset(&m, 0, sizeof(m));
    strlcpy(m.name, member, sizeof(m.name));
    return bridgeDo(bridge, what, &m, sizeof(m));
}

// All bridges with their members and first address, and (nets) the networks of all interfaces.
static int bridges(HotBridge *out, HotNet *nets, int *numNets, int mostNets) {
    struct ifaddrs *all = NULL;
    int n = 0;
    if (getifaddrs(&all) != 0) return 0;
    for (const struct ifaddrs *a = all; a; a = a->ifa_next) {
        if (!a->ifa_addr) continue;
        if (a->ifa_addr->sa_family == AF_LINK && strncmp(a->ifa_name, "bridge", 6) == 0 && n < HOT_BRIDGES) {
            HotBridge *b = &out[n++];
            memset(b, 0, sizeof(*b));
            strlcpy(b->name, a->ifa_name, sizeof(b->name));
            BridgeMember list[HOT_MEMBERS];
            memset(list, 0, sizeof(list));
            BridgeList ask = { sizeof(list), list };
            if (bridgeDo(b->name, BRIDGE_MEMBERS, &ask, sizeof(ask)) != 0) continue;
            for (; b->members < HOT_MEMBERS && (size_t)b->members < ask.len / sizeof(list[0]); ++b->members) {
                strlcpy(b->member[b->members], list[b->members].name, sizeof(b->member[0]));
            }
        }
        if (nets && a->ifa_addr->sa_family == AF_INET && a->ifa_netmask && *numNets < mostNets) {
            nets[*numNets].addr = ntohl(((const struct sockaddr_in *)(const void *)a->ifa_addr)->sin_addr.s_addr);
            nets[(*numNets)++].mask = ntohl(((const struct sockaddr_in *)(const void *)a->ifa_netmask)->sin_addr.s_addr);
        }
    }
    for (const struct ifaddrs *a = all; a; a = a->ifa_next) {   // the addresses come after the links of the same interface, but nobody promises it
        if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET) continue;
        for (int i = 0; i < n; ++i) {
            if (out[i].addr == 0 && strcmp(out[i].name, a->ifa_name) == 0) out[i].addr = ntohl(((const struct sockaddr_in *)(const void *)a->ifa_addr)->sin_addr.s_addr);
        }
    }
    freeifaddrs(all);
    return n;
}

// ---- Sharing: vmnet ----

static interface_ref shareRef;
static uint32_t shareGateway;
static char shareBridge[16];

static void unshare(void) {
    if (!shareRef) return;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    const vmnet_return_t rc = vmnet_stop_interface(shareRef, vmQueue, ^(vmnet_return_t r) { (void)r; dispatch_semaphore_signal(done); });
    if (rc != VMNET_SUCCESS || dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * (int64_t)NSEC_PER_SEC)) != 0) say("sharing", "vmnet did not stop");
    else dispatch_release(done);     // else its block may still come
    shareRef = NULL;
    shareGateway = 0;
    shareBridge[0] = 0;
}

static void addressText(char out[INET_ADDRSTRLEN], uint32_t addr) {
    const struct in_addr a = { htonl(addr) };
    (void)inet_ntop(AF_INET, &a, out, INET_ADDRSTRLEN);
}

static bool share(void) {
    static HotBridge before[HOT_BRIDGES], after[HOT_BRIDGES];
    HotNet nets[64];
    int numNets = 0;
    unshare();
    const int nBefore = bridges(before, nets, &numNets, 64);
    const uint32_t net = hotPickNet(nets, numNets);
    if (net == 0) { say("sharing", "no free network"); return false; }
    char first[INET_ADDRSTRLEN], last[INET_ADDRSTRLEN], text[64];
    addressText(first, net + 1);
    addressText(last, net + 254);
    xpc_object_t want = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_uint64(want, vmnet_operation_mode_key, VMNET_SHARED_MODE);
    xpc_dictionary_set_string(want, vmnet_start_address_key, first);   // the tablet itself: gateway, addresses, names
    xpc_dictionary_set_string(want, vmnet_end_address_key, last);
    xpc_dictionary_set_string(want, vmnet_subnet_mask_key, "255.255.255.0");
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block vmnet_return_t status = VMNET_FAILURE;
    shareRef = vmnet_start_interface(want, vmQueue, ^(vmnet_return_t r, xpc_object_t params) { (void)params; status = r; dispatch_semaphore_signal(done); });
    xpc_release(want);
    const bool answered = shareRef && dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 15 * (int64_t)NSEC_PER_SEC)) == 0;
    if (answered) dispatch_release(done);   // without an answer it stays: a late one still signals it, and a block in C does not hold it
    if (!shareRef || (answered && status != VMNET_SUCCESS)) {
        snprintf(text, sizeof(text), "vmnet refused (%u)", (unsigned)status);
        say("sharing", text);
        shareRef = NULL;                // it was never started, there is nothing to stop
        return false;
    }
    if (!answered) { say("sharing", "vmnet did not answer"); unshare(); return false; }
    for (int i = 0; i < 50; ++i) {      // the bridge has its address a moment later
        const int n = bridges(after, NULL, NULL, 0), mine = hotPickBridge(before, nBefore, after, n, net + 1);
        if (mine >= 0) {
            strlcpy(shareBridge, after[mine].name, sizeof(shareBridge));
            shareGateway = net + 1;
            snprintf(text, sizeof(text), "%s, %s", shareBridge, first);
            say("sharing", text);
            return true;
        }
        usleep(100000);
    }
    say("sharing", "vmnet's bridge did not appear");
    unshare();
    return false;
}

// ---- The access point ----

static int accessPoint(bool on) {
    OpdHotspotSet s;
    memset(&s, 0, sizeof(s));
    s.version = OPD_HOTSPOT_VERSION;
    if (on) {
        s.on = 1;
        s.nameLen = conf.nameLen;
        s.passLen = conf.passLen;
        memcpy(s.name, conf.name, sizeof(s.name));
        memcpy(s.pass, conf.pass, sizeof(s.pass));
    }
    const int rc = sysctlbyname("kern.opd2515.hotspot", NULL, NULL, &s, sizeof(s)), why = errno;
    memset_s(&s, sizeof(s), 0, sizeof(s));
    return rc == 0 ? 0 : why;
}

static bool join(const char *member) {
    struct ifreq r;
    memset(&r, 0, sizeof(r));
    strlcpy(r.ifr_name, member, sizeof(r.ifr_name));
    if (control(SIOCGIFFLAGS, &r) == 0 && !(r.ifr_flags & IFF_UP)) {
        r.ifr_flags |= IFF_UP;
        (void)control(SIOCSIFFLAGS, &r);
    }
    if (bridgeMember(shareBridge, member, BRIDGE_ADD) == 0 || errno == EEXIST) return true;
    say("the access point's interface did not get into the bridge", strerror(errno));
    return false;
}

static HotSeen look(void) {
    static HotBridge list[HOT_BRIDGES];
    HotSeen s;
    memset(&s, 0, sizeof(s));
    s.now = now();
    size_t len = sizeof(s.ap);
    s.kernel = sysctlbyname("kern.opd2515.hotspot", &s.ap, &len, NULL, 0) == 0 && len == sizeof(s.ap) && s.ap.version == OPD_HOTSPOT_VERSION;
    if (!s.kernel) memset(&s.ap, 0, sizeof(s.ap));
    s.ap.ifname[sizeof(s.ap.ifname) - 1] = 0;
    if (!shareRef) return s;
    const int n = bridges(list, NULL, NULL, 0);
    for (int i = 0; i < n; ++i) {
        if (strcmp(list[i].name, shareBridge) != 0 || list[i].addr != shareGateway) continue;
        s.shared = true;
        s.joined = s.ap.ifname[0] && hotHas(&list[i], s.ap.ifname);
    }
    return s;
}

static bool perform(HotDo what, const HotSeen *s, bool *again) {
    int rc = 0;
    switch (what) {
    case DO_SHARE:   return share();
    case DO_UNSHARE: unshare(); return true;
    case DO_AP_ON:
    case DO_AP_OFF:
        rc = accessPoint(what == DO_AP_ON);
        *again = rc == ENXIO;          // the driver does not know its own address yet
        if (rc != 0 && !*again) say(what == DO_AP_ON ? "access point on" : "access point off", strerror(rc));
        return rc == 0;
    case DO_JOIN:    return join(s->ap.ifname);
    case DO_LEAVE:
        if (bridgeMember(shareBridge, s->ap.ifname, BRIDGE_REMOVE) != 0) unshare();   // the bridge goes and lets go of everything
        return true;
    default:         return true;
    }
}

static void stayAwake(bool on) {
    static IOPMAssertionID id = kIOPMNullAssertionID;
    if (on == (id != kIOPMNullAssertionID)) return;
    if (!on) { IOPMAssertionRelease(id); id = kIOPMNullAssertionID; return; }
    if (IOPMAssertionCreateWithName(kIOPMAssertionTypePreventUserIdleSystemSleep, kIOPMAssertionLevelOn, CFSTR("Hotspot is on"), &id) != kIOReturnSuccess) {
        id = kIOPMNullAssertionID;
    }
}

// ---- The turn ----

static dispatch_source_t timer;

static void turn(void) {
    static HotState toldState = HOT_OFF;
    static HotEnd toldEnd = END_NONE;
    static int toldClients;
    HotSeen s = look();
    for (int i = 0; i < 10; ++i) {
        const HotDo what = hotStep(&run, &s, conf.idleMin);
        if (what == DO_NOTHING) break;
        bool again = false;
        const bool ok = perform(what, &s, &again);
        hotDone(&run, what, ok, again, now());
        s = look();
    }
    stayAwake(!leaving && hotAwake(&run, &s, conf.idleMin));
    if (!leaving && conf.on != run.want) { conf.on = run.want; save(); }   // it has ended by itself
    const int clients = run.state == HOT_UP ? s.ap.clients : 0;
    if (run.state != toldState || run.ended != toldEnd || clients != toldClients) {
        char text[96];
        snprintf(text, sizeof(text), "%s%s%s, %d connected, %u MHz", hotStateWord(run.state), run.ended ? " because: " : "", run.ended ? hotEndWord(run.ended) : "", clients,
                 run.state == HOT_UP ? s.ap.mhz : 0u);
        say("hotspot", text);
        toldState = run.state;
        toldEnd = run.ended;
        toldClients = clients;
        notify_post(NOTE);
    }
    double next = run.state == HOT_STOPPING ? 0.2 : run.state == HOT_STARTING ? 0.5 : 2;
    if (run.state == HOT_OFF && !run.want) {
        next = lastAsked + LINGER - s.now;
        if (leaving || next <= 0) exit(0);   // launchd keeps the socket
    }
    dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(next * NSEC_PER_SEC)), DISPATCH_TIME_FOREVER, NSEC_PER_SEC / 10);
}

// ---- Requests ----

typedef struct { uint32_t uid; bool may, maySee; } Peer;

static Peer peerOf(int fd) {
    Peer p = { UINT32_MAX, false, false };
    struct xucred who;
    socklen_t len = sizeof(who);
    memset(&who, 0, sizeof(who));
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERCRED, &who, &len) != 0 || who.cr_version != XUCRED_VERSION) return p;
    uint32_t groups[NGROUPS];
    int n = 0;
    for (; n < who.cr_ngroups && n < NGROUPS; ++n) groups[n] = who.cr_groups[n];
    p.uid = who.cr_uid;
    p.may = hotMayAsk(p.uid, groups, n);
    audit_token_t token;
    char program[PROC_PIDPATHINFO_MAXSIZE] = "";
    len = sizeof(token);
    // The token names the program for sure; a process number may belong to another one by now.
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERTOKEN, &token, &len) != 0 || len != sizeof(token) || proc_pidpath_audittoken(&token, program, sizeof(program)) <= 0) program[0] = 0;
    p.maySee = p.may && hotMaySee(p.uid, program);
    return p;
}

static size_t answer(const char *line, size_t len, Peer who, char *text, size_t size) {
    lastAsked = now();
    if (!who.may) return (size_t)snprintf(text, size, "ok=0 error=rights\n");
    HotAsk a = hotAsk(line, len);
    const char *const wrong = hotRefuse(&a, who.maySee, leaving);
    if (wrong) {
        memset_s(&a, sizeof(a), 0, sizeof(a));
        return (size_t)snprintf(text, size, "ok=0 error=%s\n", wrong);
    }
    if (a.kind == ASK_SET) {
        if (hotTake(&conf, &a) && run.want) run.renew = true;
        save();
    } else if (a.kind == ASK_ON || a.kind == ASK_OFF) {
        hotSwitch(&run, a.kind == ASK_ON, now());
        conf.on = run.want;
        save();
        say(a.kind == ASK_ON ? "switched on" : "switched off", "");
        run.state = a.kind == ASK_ON ? HOT_STARTING : HOT_STOPPING;   // the answer does not wait for it
    }
    if (a.kind != ASK_STATUS && a.kind != ASK_SHOW) dispatch_async(queue, ^{ turn(); });
    const bool show = a.kind == ASK_SHOW;
    memset_s(&a, sizeof(a), 0, sizeof(a));
    const HotSeen s = look();
    return hotAnswer(text, size, &run, &s, &conf, show);
}

static bool sendAll(int fd, const char *text, size_t len) {
    while (len > 0) {
        const ssize_t n = write(fd, text, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        text += n;
        len -= (size_t)n;
    }
    return true;
}

// Up to the end of the line; 0 = nothing useful came
static size_t readLine(int fd, char *line, size_t size) {
    size_t len = 0;
    while (len < size) {
        const ssize_t n = read(fd, line + len, size - len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return 0;
        len += (size_t)n;
        const char *const end = memchr(line, '\n', len);
        if (end) return (size_t)(end - line) + 1;
    }
    return 0;
}

static void patience(int fd, int seconds) {
    const struct timeval most = { seconds, 0 };
    const int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &most, sizeof(most));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &most, sizeof(most));
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
}

static void serve(int fd) {
    static dispatch_semaphore_t seats;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ seats = dispatch_semaphore_create(8); });
    if (dispatch_semaphore_wait(seats, DISPATCH_TIME_NOW) != 0) { close(fd); return; }
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{   // somebody who sends nothing holds up only himself
        char line[HOT_TEXT], text[HOT_TEXT];
        patience(fd, 2);
        const Peer who = peerOf(fd);
        const size_t len = readLine(fd, line, sizeof(line));
        if (len > 0) {
            __block size_t n = 0;
            char *const to = text;
            const char *const from = line;
            dispatch_sync(queue, ^{ n = answer(from, len, who, to, HOT_TEXT); });
            (void)sendAll(fd, text, n < sizeof(text) ? n : sizeof(text) - 1);
        }
        memset_s(line, sizeof(line), 0, sizeof(line));
        memset_s(text, sizeof(text), 0, sizeof(text));
        close(fd);
        dispatch_semaphore_signal(seats);
    });
}

static int service(void) {
    int *fds = NULL;
    size_t count = 0;
    const int rc = launch_activate_socket("Listener", &fds, &count);
    if (rc != 0 || count == 0) { fprintf(stderr, "opd-hotspot: started by launchd only, see install.sh (%s)\n", strerror(rc)); return 2; }
    size_t len = sizeof(bootId);
    if (sysctlbyname("kern.bootsessionuuid", bootId, &len, NULL, 0) != 0) bootId[0] = 0;
    queue = dispatch_queue_create("org.unixnu.opd-hotspot", DISPATCH_QUEUE_SERIAL);
    vmQueue = dispatch_queue_create("org.unixnu.opd-hotspot.vmnet", DISPATCH_QUEUE_SERIAL);
    timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
    dispatch_source_set_event_handler(timer, ^{ turn(); });
    dispatch_source_set_timer(timer, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
    dispatch_resume(timer);
    static const int ends[] = { SIGTERM, SIGINT };
    for (int i = 0; i < 2; ++i) {
        signal(ends[i], SIG_IGN);
        dispatch_source_t s = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, (uintptr_t)ends[i], 0, queue);
        dispatch_source_set_event_handler(s, ^{
            leaving = true;          // the switch keeps its position in the file, for the next start of the service
            run.want = false;
            turn();
        });
        dispatch_resume(s);
    }
    dispatch_async(queue, ^{
        lastAsked = now();
        load();
        if (hotResumes(&conf, bootId)) { say("goes on", ""); hotSwitch(&run, true, now()); }
        else if (conf.on) { conf.on = false; save(); }
        turn();
    });
    for (size_t i = 0; i < count; ++i) {
        const int listener = fds[i];
        (void)fcntl(listener, F_SETFL, O_NONBLOCK);
        dispatch_source_t s = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)listener, 0, queue);
        dispatch_source_set_event_handler(s, ^{
            for (int fd; (fd = accept(listener, NULL, NULL)) >= 0;) {
                (void)fcntl(fd, F_SETFL, 0);
                (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
                lastAsked = now();
                serve(fd);
            }
        });
        dispatch_resume(s);
    }
    free(fds);
    dispatch_main();
}

// ---- With an argument: ask the service ----

static int ask(const char *line) {
    struct sockaddr_un to;
    char text[HOT_TEXT] = "";
    memset(&to, 0, sizeof(to));
    to.sun_family = AF_UNIX;
    strlcpy(to.sun_path, SOCKET_PATH, sizeof(to.sun_path));
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0 || connect(fd, (const struct sockaddr *)(const void *)&to, sizeof(to)) != 0) { perror("opd-hotspot"); return 1; }
    patience(fd, 30);
    const size_t n = sendAll(fd, line, strlen(line)) ? readLine(fd, text, sizeof(text) - 1) : 0;
    close(fd);
    if (n == 0) { fprintf(stderr, "no answer\n"); return 1; }
    text[n] = 0;
    fputs(text, stdout);
    return strncmp(text, "ok=1", 4) == 0 ? 0 : 1;
}

static int askSet(void) {
    char name[128] = "", pass[128] = "", hex[256], line[HOT_TEXT] = "set";
    (void)setvbuf(stdin, NULL, _IONBF, 0);      // readpassphrase reads past stdio: nothing of the second line may be in its buffer
    if (isatty(STDIN_FILENO)) fprintf(stderr, "name: ");
    if (!fgets(name, sizeof(name), stdin)) return 2;
    if (!readpassphrase("passphrase: ", pass, sizeof(pass), RPP_STDIN)) return 2;
    name[strcspn(name, "\r\n")] = 0;
    pass[strcspn(pass, "\r\n")] = 0;
    if (name[0]) { hotHex(hex, sizeof(hex), name, strlen(name)); strlcat(line, " name=", sizeof(line)); strlcat(line, hex, sizeof(line)); }
    if (pass[0]) { hotHex(hex, sizeof(hex), pass, strlen(pass)); strlcat(line, " pass=", sizeof(line)); strlcat(line, hex, sizeof(line)); }
    strlcat(line, "\n", sizeof(line));
    const int rc = ask(line);
    memset_s(pass, sizeof(pass), 0, sizeof(pass));
    memset_s(hex, sizeof(hex), 0, sizeof(hex));
    memset_s(line, sizeof(line), 0, sizeof(line));
    return rc;
}

int main(int argc, char **argv) {
    if (argc == 1) return service();
    char line[32];
    if (argc == 2 && strcmp(argv[1], "set") == 0) return askSet();
    if (argc == 2 && (strcmp(argv[1], "status") == 0 || strcmp(argv[1], "on") == 0 || strcmp(argv[1], "off") == 0 || strcmp(argv[1], "show") == 0)) {
        snprintf(line, sizeof(line), "%s\n", argv[1]);
        return ask(line);
    }
    if (argc == 3 && (strcmp(argv[1], "keep") == 0 || strcmp(argv[1], "idle") == 0)) {
        snprintf(line, sizeof(line), "set %s=%.8s\n", argv[1], argv[2]);
        return ask(line);
    }
    fprintf(stderr, "opd-hotspot status | on | off | show | keep <0|1> | idle <minutes, 0 = never> | set (name and passphrase from the input)\n");
    return 2;
}
