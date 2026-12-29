// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C host test (ASan+UBSan) of tools/tablet/opd-hotspot/hotspot-core.h: settings, requests, choice of network and bridge, and the service's
// decisions against a small model of the driver and of vmnet.
// Sources of the expected values: name and passphrase lengths IEEE 802.11-2020 9.4.2.2 and J.4.1, UTF-8 examples RFC 3629, ten minutes without a
// client Android's SoftApManager.
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>

#include "../tools/tablet/opd-hotspot/hotspot-core.h"

namespace {

HotAsk ask(const std::string &line) { return hotAsk(line.data(), line.size()); }
std::string hex(const std::string &s) { char t[300]; hotHex(t, sizeof(t), s.data(), s.size()); return t; }
bool nameOk(const std::string &s) { return hotNameOk(reinterpret_cast<const uint8_t *>(s.data()), s.size()); }

void testNames() {
    assert(nameOk("a") && nameOk(std::string(32, 'x')) && !nameOk(std::string(33, 'x')) && !nameOk(""));
    assert(nameOk("My \"Pad\" 'x' = 1") && !nameOk("   ") && !nameOk("a\nb") && !nameOk(std::string("a\0b", 3)) && !nameOk("a\x7f"));
    assert(nameOk("\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e"));            // RFC 3629 section 7
    assert(nameOk("\xef\xbb\xbf\xf0\xa3\x8e\xb4"));
    assert(!nameOk("\xe6\x97") && !nameOk("a\xe6\x97") && !nameOk("\x80") && !nameOk("\xe6\x97x"));
    assert(!nameOk("\xc0\x80") && !nameOk("\xe0\x80\xaf") && !nameOk("\xf0\x80\x80\xaf"));   // longer than needed
    assert(!nameOk("\xed\xa1\x8c\xed\xbe\xb4") && !nameOk("\xf4\x90\x80\x80") && !nameOk("\xf5\x80\x80\x80") && !nameOk("\xff"));
    assert(!nameOk("a\xc2\x85"));                                      // a control character of two bytes
}

void testKernelSet() {
    OpdHotspotSet s = {};
    assert(!opdHotspotSetOk(&s));
    s.version = OPD_HOTSPOT_VERSION;
    assert(opdHotspotSetOk(&s));                                       // off needs nothing else
    s.on = 1u;
    assert(!opdHotspotSetOk(&s));
    s.nameLen = 32u;
    s.passLen = 63u;
    memset(s.pass, '~', 63u);
    assert(opdHotspotSetOk(&s));
    s.passLen = 64u; assert(!opdHotspotSetOk(&s));
    s.passLen = 7u;  assert(!opdHotspotSetOk(&s));
    s.passLen = 8u;  assert(opdHotspotSetOk(&s));
    s.pass[7] = 31;  assert(!opdHotspotSetOk(&s));
    s.pass[7] = 127; assert(!opdHotspotSetOk(&s));
    s.pass[7] = ' '; assert(opdHotspotSetOk(&s));
    s.nameLen = 33u; assert(!opdHotspotSetOk(&s));
    s.nameLen = 0u;  assert(!opdHotspotSetOk(&s));
    s.nameLen = 1u; s.on = 2u; assert(!opdHotspotSetOk(&s));
}

void testRequests() {
    char two[2];
    assert(hotUnhex(two, 2u, "6A6b", 4u) == 2 && two[0] == 'j' && two[1] == 'k' && hotUnhex(two, 2u, "6162", 3u) == -1 && hotUnhex(two, 1u, "6162", 4u) == -1);
    assert(ask("status\n").kind == ASK_STATUS && ask("on").kind == ASK_ON && ask("off\r\n").kind == ASK_OFF && ask("show\n").kind == ASK_SHOW);
    for (const char *bad : { "", "\n", "onn", "ON", "status x", "set", "set ", "set name", "set name=", "set foo1=1", "set keep=2", "set keep=", "set idle=241", "set idle=-1",
                             "set idle=1x", "set name=6", "set name=6g", "set pass=61626364656667", "set keep=1 keep=0", "set  keep=1", "set idle=99999999999999999999" }) {
        assert(ask(bad).kind == ASK_BAD && ask(bad).wrong);
    }
    assert(strcmp(ask("set name=" + hex(std::string(33, 'x'))).wrong, "name") == 0);
    assert(strcmp(ask("set pass=" + hex("1234567")).wrong, "pass") == 0);
    assert(strcmp(ask("set pass=" + hex(std::string(64, 'a'))).wrong, "pass") == 0);
    assert(strcmp(ask("set pass=" + hex("12345678\xc3\xa9")).wrong, "pass") == 0);
    // The longest one still fits into the line of the service.
    const std::string name = "a \"b\" ' \\ = \xe7\x83\xad\xe7\x82\xb9", pass = " p=\"a\\ss'  ~";
    assert(("set name=" + hex(std::string(32, 'x')) + " pass=" + hex(std::string(63, 'y')) + " keep=1 idle=240\n").size() < HOT_TEXT);
    const HotAsk a = ask("set pass=" + hex(pass) + " name=" + hex(name) + " idle=30 keep=1\n");
    assert(a.kind == ASK_SET && a.hasName && a.hasPass && a.hasKeep && a.hasIdle && a.set.idleMin == 30 && a.set.keep);
    assert(std::string(reinterpret_cast<const char *>(a.set.name), a.set.nameLen) == name && std::string(a.set.pass) == pass);

    HotConf c;
    hotConfStock(&c);
    assert(!hotConfOk(&c) && c.idleMin == 10 && !c.keep && !c.on);
    assert(hotTake(&c, &a) && hotConfOk(&c) && c.idleMin == 30);
    assert(!hotTake(&c, &a));                                          // the same again: nothing has to begin anew
    const HotAsk only = ask("set idle=0");
    assert(!hotTake(&c, &only) && c.idleMin == 0 && c.keep && std::string(c.pass) == pass);
    const HotAsk shorter = ask("set name=" + hex("a"));
    assert(hotTake(&c, &shorter) && c.nameLen == 1 && c.name[1] == 0);

    const uint32_t staff[] = { 20u, 12u }, admin[] = { 20u, 80u };
    assert(hotMayAsk(0u, nullptr, 0) && !hotMayAsk(501u, staff, 2) && hotMayAsk(501u, admin, 2));
    assert(hotMaySee(0u, "") && !hotMaySee(501u, "") && !hotMaySee(501u, "/tmp/OPDTouchControl.app/Contents/MacOS/OPDTouchControl") && hotMaySee(501u, HOT_CONTROL_CENTRE));
}

void testFile() {
    HotConf c, d;
    hotConfStock(&c);
    const HotAsk a = ask("set name=" + hex(std::string(32, '\n' + 60)) + " pass=" + hex(std::string(63, '~')) + " keep=1 idle=240");
    assert(hotTake(&c, &a));
    c.on = true;
    strcpy(c.boot, "01234567-89AB-CDEF-0123-456789ABCDEF");
    char text[HOT_TEXT];
    const size_t n = hotConfWrite(&c, text, sizeof(text));
    assert(n > 0 && n == strlen(text) && n < sizeof(text) - 1);
    hotConfRead(text, &d);
    assert(memcmp(&c.name, &d.name, sizeof(c.name)) == 0 && strcmp(c.pass, d.pass) == 0 && c.nameLen == d.nameLen && c.passLen == d.passLen);
    assert(d.keep && d.idleMin == 240 && d.on && strcmp(c.boot, d.boot) == 0);
    assert(hotConfWrite(&c, text, 100) == 0);
    hotConfRead("name zz\npass 6162\nidle 999\nkeep yes\non 1\nnonsense\n\nname", &d);   // broken lines leave the stock values
    assert(d.nameLen == 13 && d.passLen == 0 && !hotConfOk(&d) && d.idleMin == 10 && !d.keep && d.on);
    hotConfRead("", &d);
    assert(!d.on && !hotConfOk(&d));

    // The service begins again: in the same run of the system it goes on, after a restart only if the user wants that.
    assert(hotResumes(&c, c.boot) && hotResumes(&c, "other"));
    c.keep = false;
    assert(hotResumes(&c, c.boot) && !hotResumes(&c, "other"));
    c.boot[0] = 0;
    assert(!hotResumes(&c, ""));
    c.keep = true;
    c.on = false;
    assert(!hotResumes(&c, "other"));
    c.on = true;
    c.passLen = 0;
    assert(!hotResumes(&c, "other"));
}

uint32_t ip(unsigned a, unsigned b, unsigned c, unsigned d) { return a << 24 | b << 16 | c << 8 | d; }

HotBridge bridge(const char *name, uint32_t addr, std::initializer_list<const char *> members) {
    HotBridge b = {};
    strcpy(b.name, name);
    b.addr = addr;
    for (const char *m : members) strcpy(b.member[b.members++], m);
    return b;
}

void testChoices() {
    assert(hotPickNet(nullptr, 0) == ip(192, 168, 77, 0));
    const HotNet home[] = { { ip(127, 0, 0, 1), ip(255, 0, 0, 0) }, { ip(192, 168, 1, 7), ip(255, 255, 255, 0) } };
    assert(hotPickNet(home, 2) == ip(192, 168, 77, 0));
    const HotNet same[] = { { ip(192, 168, 77, 20), ip(255, 255, 255, 0) } }, part[] = { { ip(192, 168, 77, 130), ip(255, 255, 255, 192) } };
    assert(hotPickNet(same, 1) == ip(192, 168, 78, 0) && hotPickNet(part, 1) == ip(192, 168, 78, 0));
    const HotNet wide[] = { { ip(192, 168, 64, 1), ip(255, 255, 240, 0) } };   // 64 to 79
    assert(hotPickNet(wide, 1) == ip(192, 168, 137, 0));
    const HotNet all[] = { { ip(192, 168, 0, 1), ip(255, 255, 0, 0) } };
    assert(hotPickNet(all, 1) == 0u);
    const HotNet odd[] = { { ip(10, 1, 1, 1), 0u }, { 0u, 0u } };              // no mask: one address; no address: nothing
    assert(hotPickNet(odd, 2) == ip(192, 168, 77, 0));

    const uint32_t gateway = ip(192, 168, 77, 1);
    const HotBridge before[] = { bridge("bridge0", 0u, { "en1" }), bridge("bridge100", ip(192, 168, 64, 1), { "vmenet0" }) };
    const HotBridge now[] = { before[0], before[1], bridge("bridge101", gateway, { "vmenet1" }) };
    assert(hotPickBridge(before, 2, now, 3, gateway) == 2);
    assert(hotPickBridge(before, 2, now, 2, gateway) == -1);                   // not there yet
    const HotBridge early[] = { before[0], bridge("bridge100", 0u, { "vmenet1" }) };
    assert(hotPickBridge(before, 1, early, 2, gateway) == -1);                 // no address yet
    const HotBridge foreign[] = { bridge("bridge0", gateway, { "en1", "en9" }), bridge("bridge7", gateway, { "vmenet0" }) };
    assert(hotPickBridge(before, 2, foreign, 2, gateway) == -1);               // a new member, but no vmenet; one that was there before
    const HotBridge joined[] = { bridge("bridge100", gateway, { "en5", "vmenet3" }) };
    assert(hotPickBridge(before, 2, joined, 1, gateway) == 0);
    assert(hotPickBridge(before, 2, early, 2, 0u) == -1);
}

// The tablet: the driver as in Opd2515Wifi.cpp, vmnet, and the service that asks hotStep every half second.
struct Tablet {
    HotSeen s = {};
    HotRun h = {};
    int idle = HOT_IDLE_STOCK, shareWorks = 1, joinWorks = 1, apWorks = 1;     // 0: refuses
    double interfaceAt = 0;                                                    // when macOS has made it
    int did[8] = {};
    std::string order;

    Tablet() {
        s.kernel = true;
        s.now = 1000;
        s.ap.version = OPD_HOTSPOT_VERSION;
        s.ap.radio = s.ap.ready = s.ap.joined = 1u;
        s.ap.maxClients = 10u;
    }
    void name() { if (s.ap.starts && s.now >= interfaceAt) strcpy(s.ap.ifname, "en2"); }
    bool perform(HotDo what) {
        did[what]++;
        order += "-SsAaJj"[what];
        switch (what) {
        case DO_SHARE:   s.shared = shareWorks; return s.shared;
        case DO_UNSHARE: s.shared = false; return true;
        case DO_AP_ON:
            if (!apWorks) return false;
            s.ap.want = 1u; s.ap.why = OPD_HOTSPOT_UP; s.ap.up = 1u; s.ap.starts++;
            name();
            return true;
        case DO_AP_OFF:  s.ap.want = 0u; s.ap.why = OPD_HOTSPOT_OFF; s.ap.up = 0u; s.ap.clients = 0u; return true;
        case DO_JOIN:    assert(s.shared && s.ap.ifname[0]); s.joined = joinWorks; return s.joined;
        case DO_LEAVE:   s.joined = false; return true;
        default:         return true;
        }
    }
    void turn() {
        if (!s.shared) s.joined = false;
        name();
        for (int i = 0; i < 10; ++i) {
            const HotDo what = hotStep(&h, &s, idle);
            if (what == DO_NOTHING) return;
            hotDone(&h, what, perform(what), false, s.now);
        }
        assert(!"it does not come to rest");
    }
    void run(double seconds) { for (double end = s.now + seconds; s.now < end; s.now += 0.5) turn(); turn(); }
    void on() { hotSwitch(&h, true, s.now); turn(); }
    void off() { hotSwitch(&h, false, s.now); turn(); }
    void lost(uint8_t why) { s.ap.up = 0u; s.ap.want = 0u; s.ap.clients = 0u; s.ap.why = why; }
    bool clean() const { return h.state == HOT_OFF && !h.want && !s.shared && !s.joined && !s.ap.want && !hotAwake(&h, &s, idle); }
};

void testOnOff() {
    Tablet t;
    t.run(5);
    assert(t.order.empty() && t.h.state == HOT_OFF && !hotAwake(&t.h, &t.s, 10));
    t.on();
    assert(t.order == "SAJ" && t.h.state == HOT_UP && hotAwake(&t.h, &t.s, 10));
    t.run(60);
    assert(t.order == "SAJ");
    t.off();
    assert(t.order == "SAJajs" && t.clean() && t.h.ended == END_NONE);   // clients first, their address server last
    t.on();
    assert(t.h.state == HOT_UP);
    t.h.renew = true;                                                    // another passphrase
    t.turn();
    assert(t.order == "SAJajsSAJA" && t.h.state == HOT_UP);
}

// The access point is on the air, and macOS has no interface for it: whoever joins reaches nothing, so that is not "up".
void testNoInterface() {
    Tablet t;
    t.interfaceAt = t.s.now + 5;
    t.on();
    t.run(4);
    assert(t.order == "SA" && t.s.ap.up && !t.s.ap.ifname[0] && t.h.state == HOT_STARTING && t.h.want);
    t.run(1);
    assert(t.order == "SAJ" && t.h.state == HOT_UP);
    t.run(60);
    assert(t.order == "SAJ" && t.h.state == HOT_UP);

    Tablet never;
    never.interfaceAt = 1e9;
    for (int again = 0; again < 2; ++again) {                            // the full time each time
        never.on();
        never.run(HOT_INTERFACE - 1);
        assert(never.h.state == HOT_STARTING && never.h.want);
        never.run(2);
        assert(never.clean() && never.h.ended == END_INTERFACE && strcmp(hotEndWord(never.h.ended), "interface") == 0 && never.did[DO_JOIN] == 0);
    }
}

void testForeignAccessPoint() {
    Tablet t;                                                            // started at the console: not the service's business
    t.s.ap.want = t.s.ap.up = 1u;
    t.run(5);
    assert(t.order.empty() && t.h.state == HOT_OFF);
    t.off();                                                             // but the user's "off" means off
    assert(t.order == "a" && t.clean());
}

void testGoodbye() {
    Tablet t;
    t.on();
    hotSwitch(&t.h, false, t.s.now);
    assert(hotStep(&t.h, &t.s, 10) == DO_AP_OFF);
    t.s.ap.want = 0u;                                                    // told, and still on the air
    assert(hotStep(&t.h, &t.s, 10) == DO_NOTHING && t.h.state == HOT_STOPPING);
    t.s.now += HOT_GOODBYE;                                              // not for ever
    assert(hotStep(&t.h, &t.s, 10) == DO_LEAVE);
}

void testIdle() {
    Tablet t;
    t.on();
    t.s.ap.clients = 1u;
    t.run(3600);
    assert(t.h.state == HOT_UP && hotLeft(&t.h, &t.s, t.idle) == -1);
    t.s.ap.clients = 0u;
    t.run(599);
    assert(t.h.state == HOT_UP && hotAwake(&t.h, &t.s, t.idle) && hotLeft(&t.h, &t.s, t.idle) <= 2);
    t.run(3);
    assert(t.clean() && t.h.ended == END_IDLE);
    t.on();                                                              // the full time again
    assert(t.h.ended == END_NONE && t.h.state == HOT_UP && hotLeft(&t.h, &t.s, t.idle) == 600);

    t.idle = 30;                                                         // a longer limit keeps it awake for as long
    t.run(1700);
    assert(t.h.state == HOT_UP && hotAwake(&t.h, &t.s, t.idle));
    t.off();
    t.on();
    t.idle = 0;                                                          // never off: then the tablet may sleep when nobody is there
    t.run(599);
    assert(hotAwake(&t.h, &t.s, t.idle));
    t.run(3);
    assert(t.h.state == HOT_UP && !hotAwake(&t.h, &t.s, t.idle));
    t.s.ap.clients = 2u;
    t.turn();
    assert(hotAwake(&t.h, &t.s, t.idle));
}

void testSleepAndWifi() {
    Tablet t;
    t.on();
    // Sleep and wake: the driver takes it down and up itself, vmnet's bridge has lost the member.
    t.s.ap.up = 0u; t.s.ap.why = OPD_HOTSPOT_WAITING; t.s.joined = false;
    t.turn();
    assert(t.did[DO_AP_ON] == 1 && t.did[DO_JOIN] == 2 && t.h.state == HOT_STARTING);
    t.s.ap.up = 1u; t.s.ap.why = OPD_HOTSPOT_UP;
    t.turn();
    assert(t.h.state == HOT_UP);
    // The whole bridge has gone: again from the beginning, the access point stays.
    t.s.now += 60;
    t.s.shared = false;
    t.turn();
    assert(t.did[DO_SHARE] == 2 && t.did[DO_JOIN] == 3 && t.did[DO_AP_ON] == 1 && t.h.state == HOT_UP);
    // Wi-Fi switched off and on in macOS.
    t.s.ap.radio = 0u;
    t.run(5);
    assert(t.h.state == HOT_NO_WIFI && t.did[DO_AP_OFF] == 1 && t.h.want && !t.s.ap.want && !hotAwake(&t.h, &t.s, t.idle));
    t.s.ap.radio = 1u;
    t.turn();
    assert(t.h.state == HOT_UP && t.did[DO_AP_ON] == 2);
    // The tablet's own network is on a radar channel: the driver waits for another one.
    t.s.ap.up = 0u; t.s.ap.why = OPD_HOTSPOT_RADAR;
    t.run(30);
    assert(t.h.state == HOT_BAD_CHANNEL && t.h.want && !hotAwake(&t.h, &t.s, t.idle));
    t.s.ap.up = 1u; t.s.ap.why = OPD_HOTSPOT_UP;
    t.turn();
    assert(t.h.state == HOT_UP && t.did[DO_AP_ON] == 2);
    // Not ready, for example while the Wi-Fi processor starts.
    t.s.ap.ready = 0u;
    t.turn();
    assert(t.h.state == HOT_NOT_READY);
}

void testTroubles() {
    { Tablet t; t.on(); t.lost(OPD_HOTSPOT_RESTART); t.turn();           // the Wi-Fi processor started anew: once it is tried again, 15 s later
      assert(t.h.want && t.did[DO_AP_ON] == 1);
      t.run(14); assert(t.did[DO_AP_ON] == 1);
      t.run(2); assert(t.did[DO_AP_ON] == 2 && t.h.state == HOT_UP);
      t.lost(OPD_HOTSPOT_RESTART); t.turn(); assert(t.clean() && t.h.ended == END_RESTARTS); }
    { Tablet t; t.idle = 0; t.on(); t.lost(OPD_HOTSPOT_RESTART); t.run(700); t.lost(OPD_HOTSPOT_RESTART); t.run(20);   // long after the first
      assert(t.h.state == HOT_UP); }
    { Tablet t; t.on(); t.lost(OPD_HOTSPOT_FIRMWARE); t.turn(); assert(t.clean() && t.h.ended == END_REFUSED); }
    { Tablet t; t.on(); t.lost(OPD_HOTSPOT_OFF); t.turn(); assert(t.clean() && t.h.ended == END_OUTSIDE && t.did[DO_AP_ON] == 1); }
    { Tablet t; t.shareWorks = 0; t.on(); assert(t.h.want && t.did[DO_SHARE] == 1);
      t.run(60); assert(t.clean() && t.h.ended == END_SHARE && t.did[DO_SHARE] == HOT_TRIES && t.did[DO_AP_ON] == 0);
      t.shareWorks = 1; t.on(); assert(t.h.state == HOT_UP && t.h.ended == END_NONE); }
    { Tablet t; t.joinWorks = 0; t.on(); t.run(60); assert(t.clean() && t.h.ended == END_BRIDGE && t.did[DO_JOIN] == HOT_TRIES); }
    { Tablet t; t.apWorks = 0; t.on(); t.run(60); assert(t.clean() && t.h.ended == END_REFUSED && t.did[DO_AP_ON] == HOT_TRIES); }
    { Tablet t; t.s.ap.stuck = 1u; t.on(); assert(t.clean() && t.h.ended == END_STUCK && t.did[DO_AP_ON] == 0); }
    { Tablet t; t.s.kernel = false; t.on(); assert(t.clean() && t.h.ended == END_KERNEL && t.order.empty()); }
    // The driver has no address of its own yet: it is asked again without end, that is no refusal.
    HotRun h = {};
    hotSwitch(&h, true, 0);
    for (int i = 0; i < 20; ++i) hotDone(&h, DO_AP_ON, false, true, i);
    assert(h.want && !h.asked);
}

// launchd ends the service while the hotspot is on. Whoever presses the switch in the seconds that it takes must not bring the hotspot back.
void testLeaving() {
    for (const char *line : { "on", "off", "status", "set idle=5", "set name=41" }) {
        const HotAsk a = ask(line);
        assert(!hotRefuse(&a, false, false) && !hotRefuse(&a, true, false));
        Tablet t;
        t.on();
        t.s.ap.clients = 2u;
        t.turn();
        t.h.want = false;                                              // SIGTERM
        const char *const word = hotRefuse(&a, true, true);
        assert((word != nullptr) == (a.kind == ASK_ON) && (!word || strcmp(word, "leaving") == 0));
        if (!word && (a.kind == ASK_ON || a.kind == ASK_OFF)) hotSwitch(&t.h, a.kind == ASK_ON, t.s.now);
        t.run(5);
        assert(t.clean() && t.did[DO_AP_ON] == 1);
    }
    const HotAsk show = ask("show"), bad = ask("set idle=1x");
    assert(!hotRefuse(&show, true, true) && strcmp(hotRefuse(&show, false, false), "rights") == 0 && strcmp(hotRefuse(&bad, true, true), "idle") == 0);
}

void testAnswer() {
    Tablet t;
    t.on();
    t.s.ap.clients = 3u;
    t.s.ap.mhz = 5180u;
    t.turn();
    HotConf c;
    hotConfStock(&c);
    const std::string pass(63, '~'), name(32, 'n');
    const HotAsk a = ask("set pass=" + hex(pass) + " name=" + hex(name) + " idle=240");
    hotTake(&c, &a);
    char text[HOT_TEXT];
    assert(hotAnswer(text, sizeof(text), &t.h, &t.s, &c, false) > 0);
    std::string got = text;
    assert(got.find("ok=1 on=1 state=up ended=none name=" + hex(name)) == 0 && got.find(" clients=3 most=10 joined=1 mhz=5180 ") != std::string::npos);
    assert(got.find("pass") == std::string::npos && got.find(hex(pass)) == std::string::npos && got.back() == '\n');
    const size_t n = hotAnswer(text, sizeof(text), &t.h, &t.s, &c, true);
    got = text;
    assert(n == got.size() && got.find(" pass=" + hex(pass) + "\n") != std::string::npos);
}

// The control centre has a sentence for every word the service can say.
void testWords() {
    const std::string here = __FILE__;
    const size_t slash = here.find_last_of('/');
    std::ifstream f((slash == std::string::npos ? std::string(".") : here.substr(0, slash)) + "/../tools/tablet/OPDTouchControl/OPDHotspotView.swift", std::ios::binary);
    const std::string page((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    assert(!page.empty());
    for (int s = HOT_STARTING; s <= HOT_STOPPING; ++s) assert(page.find(std::string("case \"") + hotStateWord(static_cast<HotState>(s)) + "\": ") != std::string::npos ||
                                                             page.find(std::string("case \"") + hotStateWord(static_cast<HotState>(s)) + "\":\n") != std::string::npos);
    for (const char *refused : { "rights", "name", "pass", "leaving" }) assert(page.find(std::string("case \"") + refused + "\": return") != std::string::npos);
    for (int e = END_IDLE; e <= END_OUTSIDE; ++e) assert(page.find(std::string("case \"") + hotEndWord(static_cast<HotEnd>(e)) + "\": return") != std::string::npos);
}

}  // namespace

int main() {
    testNames();
    testKernelSet();
    testRequests();
    testFile();
    testChoices();
    testOnOff();
    testNoInterface();
    testForeignAccessPoint();
    testGoodbye();
    testIdle();
    testSleepAndWifi();
    testTroubles();
    testLeaving();
    testAnswer();
    testWords();
    printf("hotspot_host_test: ALL PASSED\n");
    return 0;
}
