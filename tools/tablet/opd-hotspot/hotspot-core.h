// SPDX-License-Identifier: BSD-2-Clause-Patent
// hotspot-core.h: everything opd-hotspot decides, without a call to macOS: settings file, requests of the control centre, which network and which
// bridge, and what to do next. opd-hotspot.c does it; tests/hotspot_host_test.cpp runs it against a small model of the tablet.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../../board/opd2515/package/Opd2515HotspotProto.h"

// ---- Small things ----

// Text ends with its last character here; a buffer that is too small gives an empty text.
static inline bool hotCopy(char *to, size_t size, const char *from, size_t len) {
    to[0] = 0;
    if (len >= size) return false;
    memcpy(to, from, len);
    to[len] = 0;
    return true;
}

static inline void hotHex(char *to, size_t size, const void *from, size_t len) {
    static const char digit[] = "0123456789abcdef";
    const uint8_t *p = (const uint8_t *)from;
    size_t at = 0;
    for (size_t i = 0; i < len && at + 2 < size; ++i) {
        to[at++] = digit[p[i] >> 4];
        to[at++] = digit[p[i] & 15];
    }
    to[at] = 0;
}

static inline int hotDigit(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

// Bytes written, or -1: not hexadecimal, half a byte, or more than fits.
static inline int hotUnhex(void *to, size_t size, const char *from, size_t len) {
    if (len % 2 != 0 || len / 2 > size) return -1;
    for (size_t i = 0; i < len; i += 2) {
        const int hi = hotDigit(from[i]), lo = hotDigit(from[i + 1]);
        if (hi < 0 || lo < 0) return -1;
        ((uint8_t *)to)[i / 2] = (uint8_t)(hi << 4 | lo);
    }
    return (int)(len / 2);
}

static inline bool hotNumber(const char *from, size_t len, long most, long *out) {
    long v = 0;
    if (len == 0 || len > 6) return false;
    for (size_t i = 0; i < len; ++i) {
        if (from[i] < '0' || from[i] > '9') return false;
        v = v * 10 + (from[i] - '0');
    }
    if (v > most) return false;
    *out = v;
    return true;
}

// ---- Name and passphrase ----

// 1 to 32 bytes of proper UTF-8 without control characters (RFC 3629: no surrogates, no longer form than needed), and not only spaces.
static inline bool hotNameOk(const uint8_t *s, size_t len) {
    if (!opdHotspotNameOk((uint32_t)len)) return false;
    bool seen = false;
    for (size_t i = 0; i < len;) {
        const uint8_t c = s[i];
        const size_t n = c < 0x80 ? 1 : c >= 0xc2 && c <= 0xdf ? 2 : (c & 0xf0) == 0xe0 ? 3 : c >= 0xf0 && c <= 0xf4 ? 4 : 0;
        if (n == 0 || n > len - i) return false;
        uint32_t v = n == 1 ? c : c & (0xffu >> (n + 1));
        for (size_t k = 1; k < n; ++k) {
            if ((s[i + k] & 0xc0) != 0x80) return false;
            v = v << 6 | (s[i + k] & 0x3f);
        }
        if ((n == 3 && v < 0x800) || (n == 4 && (v < 0x10000 || v > 0x10ffff)) || (v >= 0xd800 && v <= 0xdfff)) return false;
        if (v < 0x20 || (v >= 0x7f && v < 0xa0)) return false;
        if (v != ' ') seen = true;
        i += n;
    }
    return seen;
}

// A first passphrase from random numbers: twelve characters that nobody mixes up (no 0 o 1 l i), about 59 bits.
enum { HOT_FIRST_PASS = 12 };
static const char hotAlphabet[] = "abcdefghjkmnpqrstuvwxyz23456789";

// ---- Settings, readable by root only ----

typedef struct {
    uint8_t name[OPD_HOTSPOT_NAME_MAX];
    uint8_t nameLen;
    char    pass[OPD_HOTSPOT_PASS_MAX + 1];
    uint8_t passLen;
    bool    keep;        // on again after a restart of the tablet, if it was on
    int     idleMin;     // off after so many minutes without a client, 0 = never
    bool    on;          // the switch as it was left
    char    boot[40];    // in which run of the system: kern.bootsessionuuid
} HotConf;
enum { HOT_IDLE_STOCK = 10, HOT_IDLE_MOST = 240, HOT_TEXT = 512 };

static inline void hotConfStock(HotConf *c) {
    static const char name[] = "OPPO Pad mini";
    memset(c, 0, sizeof(*c));
    memcpy(c->name, name, sizeof(name) - 1);
    c->nameLen = sizeof(name) - 1;
    c->idleMin = HOT_IDLE_STOCK;
}

static inline bool hotConfOk(const HotConf *c) { return hotNameOk(c->name, c->nameLen) && opdHotspotPassOk(c->pass, c->passLen) != 0; }

// One "key value" per line; name and passphrase as hexadecimal numbers, so that nothing in them needs a quote.
static inline size_t hotConfWrite(const HotConf *c, char *text, size_t size) {
    char name[2 * OPD_HOTSPOT_NAME_MAX + 1], pass[2 * OPD_HOTSPOT_PASS_MAX + 1];
    hotHex(name, sizeof(name), c->name, c->nameLen);
    hotHex(pass, sizeof(pass), c->pass, c->passLen);
    const int n = snprintf(text, size, "name %s\npass %s\nkeep %d\nidle %d\non %d\nboot %s\n", name, pass, c->keep, c->idleMin, c->on, c->boot);
    memset(pass, 0, sizeof(pass));
    return n > 0 && (size_t)n < size ? (size_t)n : 0;
}

// What is missing or wrong keeps its stock value; a passphrase that is missing stays empty, and hotConfOk says so.
static inline void hotConfRead(const char *text, HotConf *c) {
    hotConfStock(c);
    for (const char *p = text; *p;) {
        const char *end = strchr(p, '\n');
        const size_t line = end ? (size_t)(end - p) : strlen(p);
        const char *space = (const char *)memchr(p, ' ', line);
        if (space) {
            const char *v = space + 1;
            const size_t key = (size_t)(space - p), len = line - key - 1;
            uint8_t raw[OPD_HOTSPOT_PASS_MAX];
            long n = 0;
            if (key == 4 && memcmp(p, "name", 4) == 0) {
                const int got = hotUnhex(raw, OPD_HOTSPOT_NAME_MAX, v, len);
                if (got > 0 && hotNameOk(raw, (size_t)got)) { memset(c->name, 0, sizeof(c->name)); memcpy(c->name, raw, (size_t)got); c->nameLen = (uint8_t)got; }
            } else if (key == 4 && memcmp(p, "pass", 4) == 0) {
                const int got = hotUnhex(raw, sizeof(raw), v, len);
                if (got > 0 && opdHotspotPassOk((const char *)raw, (uint32_t)got)) { memset(c->pass, 0, sizeof(c->pass)); memcpy(c->pass, raw, (size_t)got); c->passLen = (uint8_t)got; }
                memset(raw, 0, sizeof(raw));
            } else if (key == 4 && memcmp(p, "keep", 4) == 0 && hotNumber(v, len, 1, &n)) {
                c->keep = n != 0;
            } else if (key == 4 && memcmp(p, "idle", 4) == 0 && hotNumber(v, len, HOT_IDLE_MOST, &n)) {
                c->idleMin = (int)n;
            } else if (key == 2 && memcmp(p, "on", 2) == 0 && hotNumber(v, len, 1, &n)) {
                c->on = n != 0;
            } else if (key == 4 && memcmp(p, "boot", 4) == 0) {
                (void)hotCopy(c->boot, sizeof(c->boot), v, len);
            }
        }
        if (!end) break;
        p = end + 1;
    }
}

// The service begins. In the run of the system where it was switched on it goes on: it was replaced, or it fell over. After a restart only if the
// user wants that.
static inline bool hotResumes(const HotConf *c, const char *boot) { return c->on && hotConfOk(c) && (c->keep || (boot[0] && strcmp(c->boot, boot) == 0)); }

// ---- Requests ----
// One line for one connection: status | on | off | show | set name=<hex> pass=<hex> keep=<0|1> idle=<minutes>, of set at least one.

typedef enum { ASK_BAD, ASK_STATUS, ASK_ON, ASK_OFF, ASK_SHOW, ASK_SET } HotAskKind;
typedef struct {
    HotAskKind kind;
    bool    hasName, hasPass, hasKeep, hasIdle;
    HotConf set;              // only what the four say
    const char *wrong;        // the word for the answer: request, name, pass, keep, idle
} HotAsk;

static inline HotAsk hotAsk(const char *line, size_t len) {
    HotAsk a;
    memset(&a, 0, sizeof(a));
    a.wrong = "request";
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) --len;
    static const struct { const char *word; HotAskKind kind; } plain[] = { { "status", ASK_STATUS }, { "on", ASK_ON }, { "off", ASK_OFF }, { "show", ASK_SHOW } };
    for (size_t i = 0; i < sizeof(plain) / sizeof(plain[0]); ++i) {
        if (len == strlen(plain[i].word) && memcmp(line, plain[i].word, len) == 0) { a.kind = plain[i].kind; a.wrong = NULL; return a; }
    }
    if (len < 4 || memcmp(line, "set ", 4) != 0) return a;
    for (size_t at = 4; at < len;) {
        size_t end = at;
        while (end < len && line[end] != ' ') ++end;
        const char *const w = line + at, *const v = w + 5;
        const size_t n = end - at;
        long number = 0;
        if (n < 5 || w[4] != '=') return a;
        if (memcmp(w, "name", 4) == 0 && !a.hasName) {
            const int got = hotUnhex(a.set.name, sizeof(a.set.name), v, n - 5);
            if (got < 0 || !hotNameOk(a.set.name, (size_t)got)) { a.wrong = "name"; return a; }
            a.set.nameLen = (uint8_t)got;
            a.hasName = true;
        } else if (memcmp(w, "pass", 4) == 0 && !a.hasPass) {
            const int got = hotUnhex(a.set.pass, OPD_HOTSPOT_PASS_MAX, v, n - 5);
            if (got < 0 || !opdHotspotPassOk(a.set.pass, (uint32_t)got)) { a.wrong = "pass"; return a; }
            a.set.passLen = (uint8_t)got;
            a.hasPass = true;
        } else if (memcmp(w, "keep", 4) == 0 && !a.hasKeep) {
            if (!hotNumber(v, n - 5, 1, &number)) { a.wrong = "keep"; return a; }
            a.set.keep = number != 0;
            a.hasKeep = true;
        } else if (memcmp(w, "idle", 4) == 0 && !a.hasIdle) {
            if (!hotNumber(v, n - 5, HOT_IDLE_MOST, &number)) { a.wrong = "idle"; return a; }
            a.set.idleMin = (int)number;
            a.hasIdle = true;
        } else {
            return a;
        }
        at = end < len ? end + 1 : end;
    }
    if (!a.hasName && !a.hasPass && !a.hasKeep && !a.hasIdle) return a;
    a.kind = ASK_SET;
    a.wrong = NULL;
    return a;
}

// True: name or passphrase are others now, and a hotspot that is up must begin again.
static inline bool hotTake(HotConf *c, const HotAsk *a) {
    bool other = false;
    if (a->hasName && (a->set.nameLen != c->nameLen || memcmp(a->set.name, c->name, sizeof(c->name)) != 0)) {
        memcpy(c->name, a->set.name, sizeof(c->name));
        c->nameLen = a->set.nameLen;
        other = true;
    }
    if (a->hasPass && (a->set.passLen != c->passLen || memcmp(a->set.pass, c->pass, sizeof(c->pass)) != 0)) {
        memcpy(c->pass, a->set.pass, sizeof(c->pass));
        c->passLen = a->set.passLen;
        other = true;
    }
    if (a->hasKeep) c->keep = a->set.keep;
    if (a->hasIdle) c->idleMin = a->set.idleMin;
    return other;
}

// Who may ask: root and administrators (group 80), as for the other settings of the tablet. The passphrase is shown to root and the control centre only.
// That keeps it out of the way of other programs, and it is no secret from an administrator: /Applications belongs to that group, so a program of an
// administrator can put itself at this path. The code signature would not help. The app is signed ad hoc where no identity is there, which anybody can do, and it runs without the
// hardened runtime, so a library can be loaded into the real one.
enum { HOT_ADMIN_GROUP = 80 };
#define HOT_CONTROL_CENTRE "/Applications/OPDTouchControl.app/Contents/MacOS/OPDTouchControl"
static inline bool hotMayAsk(uint32_t uid, const uint32_t *groups, int n) {
    if (uid == 0) return true;
    for (int i = 0; i < n; ++i) if (groups[i] == HOT_ADMIN_GROUP) return true;
    return false;
}
static inline bool hotMaySee(uint32_t uid, const char *program) { return uid == 0 || strcmp(program, HOT_CONTROL_CENTRE) == 0; }

// Why a request is not done, as the word for the answer; NULL = do it. `leaving`: launchd has told the service to end, and it is taking everything down.
// Switched on now, the hotspot would come up again under a service that never ends; the next one, some seconds later, can do it.
static inline const char *hotRefuse(const HotAsk *a, bool maySee, bool leaving) {
    if (a->kind == ASK_BAD) return a->wrong;
    if (a->kind == ASK_SHOW && !maySee) return "rights";
    if (a->kind == ASK_ON && leaving) return "leaving";
    return NULL;
}

// ---- Which network, which bridge ----

typedef struct { uint32_t addr, mask; } HotNet;   // in the machine's byte order

// The /24 network for the clients: the first one that no other interface has a part of. 0 = all are taken.
static inline uint32_t hotPickNet(const HotNet *used, int n) {
    static const uint8_t third[] = { 77, 78, 79, 137, 173, 211, 249 };
    for (size_t i = 0; i < sizeof(third); ++i) {
        const uint32_t net = 192u << 24 | 168u << 16 | (uint32_t)third[i] << 8;
        bool free = true;
        for (int k = 0; k < n && free; ++k) {
            const uint32_t both = (used[k].mask ? used[k].mask : 0xffffffffu) & 0xffffff00u;
            if (used[k].addr != 0 && ((used[k].addr ^ net) & both) == 0) free = false;
        }
        if (free) return net;
    }
    return 0;
}

enum { HOT_BRIDGES = 16, HOT_MEMBERS = 16 };
typedef struct {
    char     name[16];
    uint32_t addr;                       // 0 = none
    int      members;
    char     member[HOT_MEMBERS][16];
} HotBridge;

static inline bool hotHas(const HotBridge *b, const char *member) {
    for (int i = 0; i < b->members; ++i) if (strcmp(b->member[i], member) == 0) return true;
    return false;
}

// vmnet does not say which bridge it has made, and its number may be any: a virtual machine has bridges too. Ours has the address that we asked for
// and a vmenetN that was in no bridge before. -1 = not there (yet).
static inline int hotPickBridge(const HotBridge *before, int nBefore, const HotBridge *now, int nNow, uint32_t gateway) {
    for (int i = 0; i < nNow; ++i) {
        if (gateway == 0 || now[i].addr != gateway) continue;
        for (int m = 0; m < now[i].members; ++m) {
            if (strncmp(now[i].member[m], "vmenet", 6) != 0) continue;
            bool old = false;
            for (int k = 0; k < nBefore; ++k) old |= hotHas(&before[k], now[i].member[m]);
            if (!old) return i;
        }
    }
    return -1;
}

// ---- What to do next ----

typedef enum { HOT_OFF, HOT_STARTING, HOT_UP, HOT_NO_WIFI, HOT_NOT_READY, HOT_BAD_CHANNEL, HOT_STOPPING } HotState;
typedef enum { END_NONE, END_IDLE, END_KERNEL, END_SHARE, END_BRIDGE, END_REFUSED, END_RESTARTS, END_STUCK, END_INTERFACE, END_OUTSIDE } HotEnd;
typedef enum { DO_NOTHING, DO_SHARE, DO_UNSHARE, DO_AP_ON, DO_AP_OFF, DO_JOIN, DO_LEAVE } HotDo;

static inline const char *hotStateWord(HotState s) {
    static const char *const w[] = { "off", "starting", "up", "no-wifi", "not-ready", "bad-channel", "stopping" };
    return w[s];
}
static inline const char *hotEndWord(HotEnd e) {
    static const char *const w[] = { "none", "idle", "kernel", "share", "bridge", "refused", "restarts", "stuck", "interface", "outside" };
    return w[e];
}

// Seconds. Time stands still while the tablet sleeps, so a client that was there before has its full time after it.
static const double HOT_GRACE = 600, HOT_SHARE_AGAIN = 5, HOT_JOIN_AGAIN = 2, HOT_AP_AGAIN = 2, HOT_RESTART_WAIT = 15, HOT_RESTART_AGAIN = 600, HOT_GOODBYE = 3, HOT_INTERFACE = 15;
enum { HOT_TRIES = 3 };

typedef struct {
    double   now;
    bool     kernel;          // kern.opd2515.hotspot answers
    OpdHotspotState ap;
    bool     shared;          // vmnet runs and its bridge is there with the address
    bool     joined;          // the access point's interface is in that bridge
} HotSeen;

typedef struct {
    bool     want;            // the switch
    bool     ours;            // it was switched by us: only then it may be taken down. Somebody may test with the console.
    bool     asked;           // the driver has been told to start
    bool     renew;           // with another name or passphrase
    HotState state;
    HotEnd   ended;           // why it is off, if not by the user
    int      shareFails, joinFails, apFails, restarts;
    double   lastUse, nextShare, nextJoin, nextAp, restartAt, offAt;
    double   interfaceBy;     // 0 = it is there, or not waited for
} HotRun;

static inline void hotSwitch(HotRun *h, bool on, double now) {
    h->ours = true;
    h->ended = END_NONE;
    if (on && !h->want) {
        h->shareFails = h->joinFails = h->apFails = h->restarts = 0;
        h->nextShare = h->nextJoin = h->nextAp = 0;
        h->asked = h->renew = false;
        h->lastUse = now;
    }
    h->want = on;
}

static inline void hotEnd(HotRun *h, HotEnd why) { h->want = false; h->ended = why; }

static inline HotDo hotDown(HotRun *h, const HotSeen *s) {
    h->asked = h->renew = false;
    h->state = HOT_STOPPING;
    if (h->ours && s->ap.want) { h->offAt = s->now; return DO_AP_OFF; }
    if (h->ours && s->ap.up && s->now - h->offAt < HOT_GOODBYE) return DO_NOTHING;   // the driver tells the clients
    if (s->joined) return DO_LEAVE;
    if (s->shared) return DO_UNSHARE;
    h->state = HOT_OFF;
    return DO_NOTHING;
}

// Sharing first, the access point second, its interface into the bridge third: a client that gets in finds an address. Down in the other order.
static inline HotDo hotStep(HotRun *h, const HotSeen *s, int idleMin) {
    const double interfaceBy = h->interfaceBy > 0 ? h->interfaceBy : s->now + HOT_INTERFACE;
    h->interfaceBy = 0;
    if (h->want && !s->kernel) hotEnd(h, END_KERNEL);
    if (s->ap.up && s->ap.clients) h->lastUse = s->now;
    if (h->want && idleMin > 0 && s->now - h->lastUse >= idleMin * 60.0) hotEnd(h, END_IDLE);
    if (!h->want) return hotDown(h, s);
    if (!s->ap.radio) {
        h->state = HOT_NO_WIFI;
        h->asked = false;
        return s->ap.want ? DO_AP_OFF : DO_NOTHING;
    }
    if (!s->ap.ready) { h->state = HOT_NOT_READY; return DO_NOTHING; }   // it comes back by itself; the driver keeps what it was told
    if (s->ap.stuck && !s->ap.up) { hotEnd(h, END_STUCK); return hotDown(h, s); }
    if (!s->shared) {
        h->state = HOT_STARTING;
        return s->now < h->nextShare ? DO_NOTHING : DO_SHARE;
    }
    if (h->asked && !s->ap.want) {   // the driver has given up, or somebody else has switched it off
        h->asked = false;
        if (s->ap.why == OPD_HOTSPOT_RESTART && (h->restarts == 0 || s->now - h->restartAt >= HOT_RESTART_AGAIN)) {
            h->restarts++;           // once is bad luck, and the driver leaves it to us; twice in ten minutes, and the hotspot may be the reason
            h->restartAt = s->now;
            h->nextAp = s->now + HOT_RESTART_WAIT;
        } else {
            hotEnd(h, s->ap.why == OPD_HOTSPOT_RESTART ? END_RESTARTS : s->ap.why == OPD_HOTSPOT_FIRMWARE ? END_REFUSED : END_OUTSIDE);
            return hotDown(h, s);
        }
    }
    if (!h->asked || h->renew) {
        h->state = HOT_STARTING;
        return s->now < h->nextAp ? DO_NOTHING : DO_AP_ON;
    }
    if (!s->ap.ifname[0]) {          // macOS has not made the interface yet, and without it the clients reach nothing; the driver goes on trying
        h->state = HOT_STARTING;
        h->interfaceBy = interfaceBy;
        if (s->now < interfaceBy) return DO_NOTHING;
        hotEnd(h, END_INTERFACE);
        return hotDown(h, s);
    }
    if (!s->joined) {
        h->state = HOT_STARTING;
        return s->now < h->nextJoin ? DO_NOTHING : DO_JOIN;
    }
    h->state = s->ap.up ? HOT_UP : s->ap.why == OPD_HOTSPOT_RADAR || s->ap.why == OPD_HOTSPOT_CHANNEL ? HOT_BAD_CHANNEL : HOT_STARTING;
    return DO_NOTHING;
}

// How it went. again: it was only too early.
static inline void hotDone(HotRun *h, HotDo what, bool ok, bool again, double now) {
    switch (what) {
    case DO_SHARE:
        h->nextShare = now + HOT_SHARE_AGAIN * (ok ? 1 : h->shareFails + 1);
        if (ok) h->shareFails = 0; else if (++h->shareFails >= HOT_TRIES) hotEnd(h, END_SHARE);
        break;
    case DO_AP_ON:
        h->renew = !ok && h->renew;
        h->asked = ok;
        h->nextAp = ok ? 0 : now + HOT_AP_AGAIN;
        if (ok) h->apFails = 0; else if (!again && ++h->apFails >= HOT_TRIES) hotEnd(h, END_REFUSED);
        break;
    case DO_JOIN:
        h->nextJoin = ok ? 0 : now + HOT_JOIN_AGAIN;
        if (ok) h->joinFails = 0; else if (++h->joinFails >= HOT_TRIES) hotEnd(h, END_BRIDGE);
        break;
    default:
        break;
    }
}

// Shall the tablet stay awake? A sleep switches the Wi-Fi processor off, and every client would be thrown out. Stock Android can sleep, because there
// the processor goes on by itself, and it ends the hotspot after ten minutes without a client. So here: awake while it is on the air, and the same ten
// minutes bound it. If the user has switched that limit off, the tablet may sleep ten minutes after the last client; the hotspot is back after it.
static inline bool hotAwake(const HotRun *h, const HotSeen *s, int idleMin) {
    if (!h->want || (h->state != HOT_UP && h->state != HOT_STARTING)) return false;
    return idleMin > 0 || (s->ap.up && s->ap.clients) || s->now - h->lastUse < HOT_GRACE;
}

// Seconds until it switches itself off, -1 = it does not, or somebody is there
static inline long hotLeft(const HotRun *h, const HotSeen *s, int idleMin) {
    if (!h->want || idleMin <= 0 || (s->ap.up && s->ap.clients)) return -1;
    const double left = idleMin * 60.0 - (s->now - h->lastUse);
    return left > 0 ? (long)left : 0;
}

// The answer to status and show; the passphrase only if `withPass`.
static inline size_t hotAnswer(char *text, size_t size, const HotRun *h, const HotSeen *s, const HotConf *c, bool withPass) {
    char name[2 * OPD_HOTSPOT_NAME_MAX + 1], pass[2 * OPD_HOTSPOT_PASS_MAX + 1] = "";
    hotHex(name, sizeof(name), c->name, c->nameLen);
    if (withPass) hotHex(pass, sizeof(pass), c->pass, c->passLen);
    const bool up = h->state == HOT_UP;
    const int n = snprintf(text, size, "ok=1 on=%d state=%s ended=%s name=%s keep=%d idle=%d left=%ld clients=%d most=%d joined=%d mhz=%u awake=%d%s%s\n", h->want,
                           hotStateWord(h->state), hotEndWord(h->ended), name, c->keep, c->idleMin, hotLeft(h, s, c->idleMin), up ? s->ap.clients : 0,
                           s->ap.maxClients, s->ap.joined, up ? s->ap.mhz : 0u, hotAwake(h, s, c->idleMin), withPass ? " pass=" : "", pass);
    memset(pass, 0, sizeof(pass));
    return n > 0 && (size_t)n < size ? (size_t)n : 0;
}
