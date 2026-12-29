// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors.
// Gate C: a program that gives the hardware encoder frames faster than it codes them waits, instead of getting an error for the 65th
// (qcom_iris/kernel/VtHost.cpp, the driver's own source, over tests/host_shims/vt_host). The guest is VideoToolbox as macOS 27 behaves:
// VTCompressionSessionEncodeFrame returns when the frame's efrm is answered, and every coded frame (Eemt) is answered on another thread.
#undef NDEBUG
#include <assert.h>
#include <atomic>
#include <map>
#include <mutex>
#include <thread>
#include <vector>
#include "VtHostKernel.h"
#include "VtWire.h"
#include "IrisMedia.h"

struct QcomIrisBuffer;
using namespace vtwire;
typedef std::vector<uint8_t> Bytes;

extern "C" {
void *vt_host_client_open(void *transport, bool (*send)(void *, const uint8_t *, uint32_t), task_t task, int pid);
void vt_host_client_close(void *host);
int vt_host_message(void *host, const uint8_t *m, uint32_t n, const uint32_t *surfaces, unsigned surfaceCount);
extern volatile uint32_t vt_host_errors, vt_host_error_stage, vt_host_encoder_drains;
int proc_selfpid(void) { return 1; }
ipc_space_t get_task_ipcspace(task_t) { return nullptr; }
vm_map_t get_task_map(task_t) { return nullptr; }
kern_return_t vm_map_region_recurse_64(vm_map_t, uint64_t *, uint64_t *, natural_t *, vm_region_submap_info_64_t, mach_msg_type_number_t *) { return KERN_FAILURE; }
kern_return_t mach_port_deallocate(ipc_space_t, mach_port_name_t) { return KERN_SUCCESS; }
}

// --- The device (IrisMedia.h): an encoder that codes a picture when the test says so ----------------------------------------------------
namespace {
enum : uint32_t { SFmt = 5, Querybuf = 9, EncoderCmd = 77, Capture = 9, Output = 10 };
struct Buffer { uint32_t index, type, bytesused, flags, field, pad; int64_t sec; uint32_t more[14], used, length, rest[14]; };
static_assert(sizeof(Buffer) == 88 + 64);
struct Coder {
    uint32_t width = 0, height = 0;
    bool stopping = false, over = false;                                 // told to stop; the last picture from before that is out: nothing more until it may go on
    size_t before = 0;                                                   // given before the stop, and still inside
    std::vector<Buffer> raw;                                             // given, not yet coded
    std::vector<std::pair<uint32_t, IOMemoryDescriptor *>> room;         // for coded pictures
    unsigned coded = 0;
};
std::recursive_mutex gDevice;
std::map<uint32_t, Coder> gCoders;
bool gRefuses;             // it takes no frame
size_t gKeepsBack;         // so many pictures it codes only when it is told to stop
std::atomic<unsigned> gStops, gGoesOn;  // how often it was told to stop, and to go on
int64_t gSpoilt = -1;      // this frame comes out spoilt: what it does then
uint32_t gSpoiltFlags, gSpoiltBytes;
void (*gSink)(void *, const uint8_t *, uint32_t);
void *gSinkContext;

void tell(uint32_t kind, uint32_t session, const void *body, uint32_t size) {
    uint8_t e[8 + sizeof(Buffer)] = {};
    memcpy(e, &kind, 4);
    memcpy(e + 4, &session, 4);
    if (size) memcpy(e + 8, body, size);
    gSink(gSinkContext, e, 8 + size);
}
void endIfEmpty(uint32_t session, Coder &c) {
    if (!c.stopping || c.before) return;
    c.stopping = false;
    c.over = true;
    const uint32_t end = 2;
    tell(2, session, &end, 4);
}
// The oldest picture inside coded; whether there was one, and room for it.
bool codeOne() {
    std::lock_guard<std::recursive_mutex> l(gDevice);
    for (auto &open : gCoders) {
        Coder &c = open.second;
        if (c.raw.empty() || c.room.empty() || c.over || (c.raw.size() <= gKeepsBack && !c.stopping)) continue;
        const Buffer in = c.raw.front();
        c.raw.erase(c.raw.begin());
        if (c.stopping) --c.before;
        const auto [index, memory] = c.room.front();
        c.room.erase(c.room.begin());
        const uint8_t slice[8] = {0, 0, 0, 1, uint8_t(c.coded++ ? 0x41 : 0x65), 0x80, 0x11, 0x22};
        memcpy(static_cast<IOBufferMemoryDescriptor *>(memory)->getBytesNoCopy(), slice, sizeof slice);
        Buffer out = {};
        out.index = index; out.type = Capture; out.sec = in.sec; out.bytesused = out.used = sizeof slice;
        if (in.sec == gSpoilt) { out.flags = gSpoiltFlags; out.bytesused = out.used = gSpoiltBytes; }
        tell(1, open.first, &in, sizeof in);
        tell(1, open.first, &out, sizeof out);
        endIfEmpty(open.first, c);
        return true;
    }
    return false;
}
void deviceFails() {
    std::lock_guard<std::recursive_mutex> l(gDevice);
    assert(gCoders.size() == 1);
    tell(0, gCoders.begin()->first, nullptr, 0);
}
}
unsigned iris_media_devices(void) { return 2; }
bool iris_media_is_up(unsigned) { return true; }
const char *iris_media_card(unsigned d) { return d ? "iris encoder" : "iris decoder"; }
void iris_media_set_sink(unsigned d, void (*sink)(void *, const uint8_t *, uint32_t), void *context) { if (d) { gSink = sink; gSinkContext = context; } }
int iris_media_open(unsigned, uint32_t *session) {
    static uint32_t next;
    std::lock_guard<std::recursive_mutex> l(gDevice);
    gCoders[*session = ++next] = {};
    return 0;
}
int iris_media_close(unsigned, uint32_t session) {
    std::lock_guard<std::recursive_mutex> l(gDevice);
    return gCoders.erase(session) ? 0 : 22;
}
int iris_media_ioctl(unsigned, uint32_t session, uint32_t code, void *payload, uint32_t, uint32_t) {
    std::lock_guard<std::recursive_mutex> l(gDevice);
    Coder &c = gCoders.at(session);
    uint32_t *w = static_cast<uint32_t *>(payload);
    if (code == SFmt) { c.width = w[2]; c.height = w[3]; }
    else if (code == Querybuf) {
        Buffer *b = static_cast<Buffer *>(payload);
        b->length = b->type == Output ? (c.width + 127) / 128 * 128 * ((c.height + 31) / 32 * 32) * 3 / 2 + 65536 : 65536;
    } else if (code == EncoderCmd && w[0] == 1) { ++gStops; c.stopping = true; c.before = c.raw.size(); endIfEmpty(session, c); }
    else if (code == EncoderCmd) { ++gGoesOn; c.over = false; }
    return 0;
}
static int queued(uint32_t session, void *buffer, IOMemoryDescriptor *memory) {
    const Buffer b = *static_cast<Buffer *>(buffer);
    std::lock_guard<std::recursive_mutex> l(gDevice);
    Coder &c = gCoders.at(session);
    if (b.type == Capture) { c.room.push_back({b.index, memory}); return 0; }
    if (gRefuses) return 5;
    c.raw.push_back(b);
    return 0;
}
int iris_media_qbuf(unsigned, uint32_t session, void *buffer, IOMemoryDescriptor *memory) { return queued(session, buffer, memory); }
// The same for a VtHost.cpp that keeps the surfaces' mappings and lends them.
int iris_media_qbuf(unsigned, uint32_t session, void *buffer, IOMemoryDescriptor *memory, const QcomIrisBuffer *) { return queued(session, buffer, memory); }
int iris_media_map(unsigned, IOMemoryDescriptor *, uint64_t, QcomIrisBuffer **) { return 12; }
void iris_media_unmap(QcomIrisBuffer *) {}

// --- The app's pixel buffer: one IOSurface of two planes, 420v ----------------------------------------------------------------------------
namespace {
constexpr uint32_t Width = 320, Height = 192, SurfaceId = 7;
uint8_t gPixels[Width * Height * 3 / 2];
struct SurfaceClient : IOUserClient {   // IOSurfaceRootUserClient's methods 0x22 (look up) and 0x23, as VtHost.cpp calls them
    IOReturn callExternalMethod(uint32_t selector, IOExternalMethodArguments *a) override {
        if (selector == 0x23) { a->scalarOutput[0] = a->scalarInput[0]; return kIOReturnSuccess; }
        if (selector != 0x22) return kIOReturnSuccess;
        if (a->scalarInput[0] != SurfaceId) return kIOReturnUnsupported;
        uint8_t *r = static_cast<uint8_t *>(a->structureOutput);
        auto u64 = [r](uint32_t at, uint64_t v) { memcpy(r + at, &v, 8); };
        auto u32 = [r](uint32_t at, uint32_t v) { memcpy(r + at, &v, 4); };
        u64(0, uint64_t(uintptr_t(gPixels)));
        u32(0x18, SurfaceId);
        u64(0x20, sizeof gPixels);
        u32(0x48, cc("420v"));
        u32(0x58, 2);
        u64(0x88, Width); u64(0x90, Height); u64(0xa0, 0); u64(0xa8, Width);
        u64(0x120, Width / 2); u64(0x128, Height / 2); u64(0x138, uint64_t(Width) * Height); u64(0x140, Width);
        return kIOReturnSuccess;
    }
    OSObject *getProperty(const char *) override { static OSString creator("pid 1, test"); return &creator; }
};
struct SurfaceRoot : IOService {
    struct Clients : OSIterator {
        SurfaceClient *client = new SurfaceClient();
        bool given = false;
        ~Clients() override { client->release(); }
        OSObject *getNextObject() override { OSObject *next = given ? nullptr : client; given = true; return next; }
    };
    OSIterator *getClientIterator() override { return new Clients(); }
    IOReturn newUserClient(task_t, void *, uint32_t, OSDictionary *, IOUserClient **c) override { *c = new SurfaceClient(); return kIOReturnSuccess; }
};

// --- The guest ---------------------------------------------------------------------------------------------------------------------------
Bytes be(uint64_t v, unsigned n) { Bytes b(8); put64(b.data(), v); return Bytes(b.end() - n, b.end()); }
Bytes time(int64_t value, int32_t scale) {   // a CMTime
    Bytes b = be(uint64_t(value), 8);
    for (const Bytes &p : {be(uint32_t(scale), 4), be(1, 4), Bytes(8)}) b.insert(b.end(), p.begin(), p.end());
    return b;
}
struct Guest {
    void *host;
    std::mutex lock;
    std::map<uint64_t, int32_t> answers;
    std::map<uint64_t, size_t> order;                 // of the answers
    std::vector<std::pair<int64_t, int32_t>> coded;   // the frames handed over, with their errors, in the order they came
    uint64_t request = 0;
    std::mutex *own = nullptr;                        // a lock of the program's that its callback takes
    std::atomic<unsigned> callbackMs{0};              // what the callback needs for a frame
    std::atomic<unsigned> taken{0};                   // callbacks that are over
    std::vector<std::thread> callbacks;
    Guest() : host(vt_host_client_open(this, take, nullptr, 1)) { assert(host); }
    ~Guest() { vt_host_client_close(host); }

    static bool take(void *self, const uint8_t *m, uint32_t n) {
        Guest &g = *static_cast<Guest *>(self);
        Header h;
        int32_t error = 0;
        int64_t frame;
        assert(header(m, n, h));
        paramS32(m, n, cc(",err"), error);
        if (h.flags & FlagHostRequest) {
            if (h.type == cc("Eemt") && paramS64(m, n, cc(",frm"), frame)) { std::lock_guard<std::mutex> l(g.lock); g.coded.push_back({frame, error}); }
            uint8_t answer[HeaderBytes + 32];
            Writer w(answer, sizeof answer);
            w.header(h.type, FlagGuestReply, h.uuid, h.request);
            w.s32(cc(",err"), 0);
            if (g.own) g.callbacks.emplace_back([&g, said = Bytes(answer, answer + w.size())] {
                std::lock_guard<std::mutex> l(*g.own);
                usleep(g.callbackMs * 1000);
                vt_host_message(g.host, said.data(), uint32_t(said.size()), nullptr, 0);
                ++g.taken;
            });
            else vt_host_message(g.host, answer, w.size(), nullptr, 0);
        } else if (h.request) {
            std::lock_guard<std::mutex> l(g.lock);
            assert(!g.answers.count(h.request));   // each request once
            g.order[h.request] = g.answers.size();
            g.answers[h.request] = error;
        }
        return true;
    }
    struct Para { uint32_t key, type; Bytes value; };
    uint64_t send(uint32_t type, const std::vector<Para> &params = {}, bool surface = false) {
        const uint8_t uuid[16] = {1};
        uint8_t head[HeaderBytes];
        Writer w(head, sizeof head);
        w.header(type, FlagRequest, uuid, ++request);
        Bytes m(head, head + sizeof head);
        for (const Para &p : params) {
            for (const uint32_t v : {uint32_t(16 + p.value.size()), cc("para"), p.key, p.type}) { const Bytes b = be(v, 4); m.insert(m.end(), b.begin(), b.end()); }
            m.insert(m.end(), p.value.begin(), p.value.end());
        }
        const uint32_t id = SurfaceId;
        const uint64_t sent = request;
        vt_host_message(host, m.data(), uint32_t(m.size()), &id, surface);
        return sent;
    }
    bool answered(uint64_t r) { std::lock_guard<std::mutex> l(lock); return answers.count(r); }
    int32_t answer(uint64_t r, unsigned withinMs = 10000) {
        for (unsigned ms = 0; ms < withinMs; ++ms, usleep(1000)) { std::lock_guard<std::mutex> l(lock); if (answers.count(r)) return answers[r]; }
        assert(!"no answer");
        return 0;
    }
    size_t out() { std::lock_guard<std::mutex> l(lock); return coded.size(); }
    int32_t start() {
        send(cc("+enc"), {{cc(",cod"), cc("=s32"), be(cc("avc1"), 4)}});
        Bytes size = be(Width, 4), h = be(Height, 4);
        size.insert(size.end(), h.begin(), h.end());
        return answer(send(cc("esta"), {{cc(",vdi"), cc("=siz"), size}}));
    }
    uint64_t give(int64_t n) {
        return send(cc("efrm"), {{cc(",frm"), cc("=s64"), be(uint64_t(n), 8)}, {cc(",pts"), cc("=tim"), time(n, 30)}, {cc(",dur"), cc("=tim"), time(1, 30)},
                                 {cc(",uui"), cc("=uid"), Bytes(16, uint8_t(n))}}, true);
    }
    // Under the program's lock; then, if a callback waits for that lock, one has it before the next frame.
    void giveLocked(std::mutex &its, int64_t n) {
        const unsigned before = taken;
        { std::lock_guard<std::mutex> l(its); assert(!answer(give(n), 1500)); }
        for (const uint64_t from = mach_absolute_time(); taken == before && mach_absolute_time() - from < 20000000;) std::this_thread::yield();
    }
    int32_t finish() { return answer(send(cc("ecfr"))); }
    void end() { answer(send(cc("einv"))); send(cc("-enc")); }
    bool inOrder(int64_t from, int64_t to, int32_t error) {   // nothing but these, each once
        std::lock_guard<std::mutex> l(lock);
        if (coded.size() != size_t(to - from)) return false;
        for (int64_t n = from; n < to; ++n) if (coded[size_t(n - from)] != std::make_pair(n, error)) return false;
        return true;
    }
};
bool soon(bool (*what)(Guest &), Guest &g, unsigned ms = 2000) { for (; ms; --ms, usleep(1000)) if (what(g)) return true; return false; }
// The driver goes by the clock, so a computer that is busy with other things can make one run miss its time. Whatever is lost, doubled or out of
// order fails at once; the time and how many frames are inside have to be right in one run of five.
void inTime(const char *what, bool (*run)()) {
    for (unsigned n = 0; n < 5; ++n) if (run()) return;
    fprintf(stderr, "%s: not in time in any of five runs\n", what);
    assert(!"not in time");
}
unsigned milliseconds(uint64_t from) { uint64_t ns = 0; absolutetime_to_nanoseconds(mach_absolute_time() - from, &ns); return unsigned(ns / 1000000); }

// An export: 300 frames as fast as they are taken, by one thread that waits for each answer, to an encoder of 1 ms a picture.
bool exportsAFile() {
    Guest g;
    assert(!g.start());
    std::atomic<bool> over{false};
    std::thread device([&] { while (!over) { usleep(1000); codeOne(); } });
    size_t most = 0;
    for (int64_t n = 0; n < 300; ++n) {
        assert(!g.answer(g.give(n)));
        const size_t inside = size_t(n + 1) - g.out();
        if (inside > most) most = inside;
    }
    assert(!g.finish());
    assert(g.inOrder(0, 300, 0));
    assert(most <= 17);   // the program is not far ahead
    over = true;
    device.join();
    g.end();
    return most > 8;      // the encoder always has work
}

// A program that asks for its frames every few pictures, as one for calls or streams may: the encoder is waited for and never told to stop, however
// slow it is. After every stop the next picture is a key frame and its rate control begins anew.
bool asksOften() {
    Guest g;
    assert(!g.start());
    gStops = gGoesOn = 0;
    std::atomic<bool> over{false};
    std::atomic<unsigned> needs{1};
    std::thread device([&] { while (!over) { usleep(needs * 1000); codeOne(); } });
    for (int64_t n = 0; n < 60; ++n) {
        assert(!g.answer(g.give(n)));
        if (n % 4 == 3) assert(!g.finish() && g.out() == size_t(n + 1));
    }
    needs = 120;
    for (int64_t n = 60; n < 66; ++n) assert(!g.answer(g.give(n)));
    assert(!g.finish() && g.inOrder(0, 66, 0));
    const bool never = !gStops && !gGoesOn;      // a computer that stands still for 80 ms makes a gap long enough for a stop
    over = true;
    device.join();
    g.end();
    return never;
}

// An encoder that keeps two pictures back until it is told to stop: it is, soon and once, and goes on afterwards.
bool keepsSomeBack() {
    gKeepsBack = 2;
    opdHostSleepsThrough = true;
    const uint32_t drained = vt_host_encoder_drains;
    std::atomic<bool> waits{false};
    Guest g;
    assert(!g.start());
    gStops = gGoesOn = 0;
    std::atomic<bool> over{false};
    std::thread device([&] { while (!over) { usleep(1000); if (!waits || gStops < 3) codeOne(); } });
    for (int64_t n = 0; n < 8; ++n) assert(!g.answer(g.give(n)));
    const uint64_t from = mach_absolute_time();
    assert(!g.finish() && g.inOrder(0, 8, 0));
    const bool ok = milliseconds(from) < 1500;
    assert(gStops == 1);
    for (int64_t n = 8; n < 16; ++n) assert(!g.answer(g.give(n)));
    assert(!g.finish() && g.inOrder(0, 16, 0));
    assert(gStops == 2);
    for (unsigned ms = 0; ms < 2000 && gGoesOn < 2; ++ms) usleep(1000);
    assert(gGoesOn == 2);
    // Four more are given while it is stopped: two of them stay inside after it went on, and it is stopped once more for them.
    for (int64_t n = 16; n < 20; ++n) assert(!g.answer(g.give(n)));
    waits = true;
    std::thread asks([&] { assert(!g.finish()); });
    while (gStops < 3) usleep(1000);
    for (int64_t n = 20; n < 24; ++n) assert(!g.answer(g.give(n)));
    waits = false;
    asks.join();
    assert(g.inOrder(0, 24, 0) && gStops == 4 && vt_host_encoder_drains - drained == 4);
    over = true;
    device.join();
    g.end();
    gKeepsBack = 0;
    opdHostSleepsThrough = false;
    return ok;
}

// Four threads more than the 16 frames that may be inside: theirs are answered once four pictures are out, the oldest first, not before.
void answersWhenCaughtUp() {
    Guest g;
    assert(!g.start());
    std::vector<uint64_t> asked;
    for (int64_t n = 0; n < 20; ++n) asked.push_back(g.give(n));
    for (size_t n = 0; n < 16; ++n) assert(g.answered(asked[n]));
    for (size_t n = 16; n < 20; ++n) assert(!g.answered(asked[n]));
    for (unsigned out = 1; out <= 4; ++out) {
        for (size_t n = 16; n < 20; ++n) assert(!g.answered(asked[n]));
        for (unsigned ms = 0; ms < 2000 && !codeOne(); ++ms) usleep(1000);
        for (unsigned ms = 0; ms < 2000 && g.out() < out; ++ms) usleep(1000);
        assert(g.out() == out);
        usleep(20000);
    }
    for (size_t n = 16; n < 20; ++n) assert(!g.answer(asked[n], 1000));
    { std::lock_guard<std::mutex> l(g.lock); for (size_t n = 16; n < 19; ++n) assert(g.order[asked[n]] < g.order[asked[n + 1]]); }
    std::atomic<bool> over{false};
    std::thread device([&] { while (!over) { codeOne(); usleep(200); } });
    assert(!g.finish() && g.inOrder(0, 20, 0));
    over = true;
    device.join();
    g.end();
}

// A picture comes out spoilt (the error flag, with and without bytes, or empty): its frame is handed over with an error, the others are not held up.
bool losesAPicture() {
    bool ok = true;
    const uint32_t kinds[3][2] = {{0x40, 8}, {0x40, 0}, {0, 0}};   // V4L2_BUF_FLAG_ERROR
    for (const auto &kind : kinds) {
        gSpoilt = 5; gSpoiltFlags = kind[0]; gSpoiltBytes = kind[1];
        Guest g;
        assert(!g.start());
        std::atomic<bool> over{false};
        std::thread device([&] { while (!over) { usleep(1000); codeOne(); } });
        const uint64_t from = mach_absolute_time();
        for (int64_t n = 0; n < 120; ++n) assert(!g.answer(g.give(n)));
        assert(!g.finish());
        ok &= milliseconds(from) < 1900;
        assert(g.coded.size() == 120);
        for (int64_t n = 0; n < 120; ++n) assert(g.coded[size_t(n)] == std::make_pair(n, n == 5 ? -12911 : 0));
        over = true;
        device.join();
        g.end();
        gSpoilt = -1;
    }
    return ok;
}

// An encoder that stands still: the program waits two seconds, once and not for every frame, and gets the error of a full ring. When the encoder
// goes on, frames are held again.
void standsStill() {
    Guest g;
    assert(!g.start());
    const uint32_t before = vt_host_errors;
    uint64_t last = 0;
    for (int64_t n = 0; n < 17; ++n) last = g.give(n);
    const uint64_t from = mach_absolute_time();
    usleep(1000000);
    assert(!g.answered(last));
    assert(!g.answer(last, 3000) && milliseconds(from) >= 1900 && vt_host_errors == before + 1 && vt_host_error_stage == 99);
    for (int64_t n = 17; n < 40; ++n) assert(!g.answer(g.give(n), 500));
    assert(codeOne() && soon([](Guest &x) { return x.out() == 1; }, g));
    last = g.give(40);
    usleep(50000);
    assert(!g.answered(last));
    assert(!g.answer(last, 3000));
    for (int64_t n = 41; n < 65; ++n) assert(!g.answer(g.give(n), 500));
    assert(g.answer(g.give(65), 500) == -12911);
    g.end();
}

// The program holds a lock of its own while it gives a frame, and its callback takes the same one: neither waits for the other for long.
bool holdsALock() {
    Guest g;
    assert(!g.start());
    std::mutex own;
    g.own = &own;
    std::atomic<bool> over{false};
    std::thread device([&] { while (!over) { usleep(3000); codeOne(); } });
    const uint64_t from = mach_absolute_time();
    for (int64_t n = 0; n < 100; ++n) g.giveLocked(own, n);
    assert(!g.finish());
    const bool ok = milliseconds(from) < 5000;
    assert(g.inOrder(0, 100, 0));
    over = true;
    device.join();
    g.end();
    for (std::thread &t : g.callbacks) t.join();
    return ok;
}

// The same when many are inside already: 40 frames under one lock, then one at a time. As many come out as go in, so it stays at 40, and a wait of
// a tenth of a second for each would be ten frames a second for as long as that lasts. Then the program no longer holds its lock, and its
// callback needs 5 ms, once 104 ms: it is not let further ahead than others, neither for having held the lock nor for the slow one.
bool holdsALockWithManyInside() {
    Guest g;
    assert(!g.start());
    std::mutex own;
    g.own = &own;
    std::atomic<bool> over{false};
    std::thread device([&] { while (!over) { usleep(1000); codeOne(); } });
    { std::lock_guard<std::mutex> l(own); for (int64_t n = 0; n < 40; ++n) assert(!g.answer(g.give(n), 1500)); }
    const uint64_t from = mach_absolute_time();
    for (int64_t n = 40; n < 120; ++n) g.giveLocked(own, n);
    const unsigned took = milliseconds(from);
    bool ok = took < 4000;
    if (!ok) fprintf(stderr, "80 frames took %u ms, %zu are inside\n", took, 120 - g.out());
    for (int64_t n = 120; n < 260; ++n) {
        if ((n == 180 || n == 205) && size_t(n) - g.out() > 33) {   // no longer let further ahead; the slow one alone does not begin it again
            fprintf(stderr, "%zu are inside at frame %d\n", size_t(n) - g.out(), int(n));
            ok = false;
        }
        g.callbackMs = n == 180 ? 104 : 5;
        assert(!g.answer(g.give(n)));
        if (n == 180) usleep(20000);   // a callback has taken this one up
    }
    ok &= 260 - g.out() <= 33;
    assert(!g.finish());
    assert(g.inOrder(0, 260, 0));
    over = true;
    device.join();
    g.end();
    for (std::thread &t : g.callbacks) t.join();
    return ok;
}

// The same over a whole burst: 60 frames under one lock, no coded frame can be taken before the last is given.
bool holdsALockOverABurst() {
    Guest g;
    assert(!g.start());
    std::mutex own;
    g.own = &own;
    std::atomic<bool> over{false};
    std::thread device([&] { while (!over) { usleep(1000); codeOne(); } });
    const uint64_t from = mach_absolute_time();
    { std::lock_guard<std::mutex> l(own); for (int64_t n = 0; n < 60; ++n) assert(!g.answer(g.give(n), 1500)); }
    assert(!g.finish());
    const bool ok = milliseconds(from) < 1900;
    assert(g.inOrder(0, 60, 0));
    over = true;
    device.join();
    g.end();
    for (std::thread &t : g.callbacks) t.join();
    return ok;
}

// A callback that is slow, as one that writes to a disk. It needs 20 ms for a frame: the program is not let far ahead. It needs 100 ms: the end of
// the export waits for the frames that are still out, longer than two seconds, as long as they are taken.
bool takesFramesSlowly() {
    bool ok = true;
    for (const unsigned ms : {20u, 100u}) {
        Guest g;
        assert(!g.start());
        std::mutex own;
        g.own = &own;
        g.callbackMs = ms;
        std::atomic<bool> over{false};
        std::thread device([&] { while (!over) { usleep(1000); codeOne(); } });
        const int64_t frames = ms == 20 ? 60 : 30;
        size_t most = 0;
        for (int64_t n = 0; n < frames; ++n) {
            assert(!g.answer(g.give(n)));
            const size_t inside = size_t(n + 1) - g.out();
            if (inside > most) most = inside;
        }
        ok &= most > 16 && (ms == 100 || most <= 33);
        const uint64_t from = mach_absolute_time();
        assert(!g.finish());
        ok &= ms == 20 || milliseconds(from) > 2000;
        assert(g.inOrder(0, frames, 0));
        over = true;
        device.join();
        g.end();
        for (std::thread &t : g.callbacks) t.join();
    }
    return ok;
}

// A callback that does not come back: the next frame is handed over after two seconds, and the end of the session does not wait for it.
void neverTakesAFrame() {
    Guest g;
    assert(!g.start());
    std::mutex own;
    g.own = &own;
    {
        std::lock_guard<std::mutex> l(own);
        for (int64_t n = 0; n < 2; ++n) assert(!g.answer(g.give(n)));
        for (unsigned coded = 0, ms = 0; coded < 2 && ms < 2000; ++ms, usleep(1000)) if (codeOne()) ++coded;
        assert(soon([](Guest &x) { return x.out() == 1; }, g));
        const uint64_t from = mach_absolute_time();
        assert(soon([](Guest &x) { return x.out() == 2; }, g, 6000) && milliseconds(from) > 1500);
        const uint64_t end = mach_absolute_time();
        g.end();
        assert(milliseconds(end) < 1500);
    }
    for (std::thread &t : g.callbacks) t.join();
}

// The device session fails, it takes no frame, or the program ends the session while an answer is held: no answer stays out.
void endsWhileHeld() {
    for (const int how : {0, 1, 2}) {
        Guest g;
        assert(!g.start());
        std::vector<uint64_t> asked;
        const uint64_t from = mach_absolute_time();
        {
            std::unique_lock<std::recursive_mutex> busy(gDevice, std::defer_lock);
            if (how == 1) { busy.lock(); gRefuses = true; }   // the driver's thread waits with the first frame till all are given
            for (int64_t n = 0; n < 20; ++n) asked.push_back(g.give(n));
        }
        if (!how) deviceFails();
        if (how == 2) g.end();
        for (size_t n = 0; n < asked.size(); ++n) assert(g.answer(asked[n], 1000) == (how == 2 && n >= 16 ? -12903 : 0));
        assert(milliseconds(from) < 1500);
        if (how < 2) {
            assert(soon([](Guest &x) { return x.inOrder(0, 20, -12911); }, g));
            g.end();
        }
        gRefuses = false;
    }
}

// More threads than answers can be held: the rest is answered at once, and only a full ring is an error.
void fillsUp() {
    Guest g;
    assert(!g.start());
    std::vector<uint64_t> asked;
    for (int64_t n = 0; n < 65; ++n) asked.push_back(g.give(n));
    for (size_t n = 0; n < 65; ++n) assert(g.answered(asked[n]) == (n < 16 || n >= 32));
    assert(g.answer(asked[63]) == 0 && g.answer(asked[64]) == -12911);
    g.end();
}
}

int main() {
    SurfaceRoot root;
    opdHostSurfaceRoot = &root;
    inTime("exportsAFile", exportsAFile);
    inTime("asksOften", asksOften);
    inTime("keepsSomeBack", keepsSomeBack);
    answersWhenCaughtUp();
    inTime("losesAPicture", losesAPicture);
    standsStill();
    inTime("holdsALock", holdsALock);
    inTime("holdsALockWithManyInside", holdsALockWithManyInside);
    inTime("holdsALockOverABurst", holdsALockOverABurst);
    inTime("takesFramesSlowly", takesFramesSlowly);
    neverTakesAFrame();
    endsWhileHeld();
    fillsUp();
    printf("PASS: vt_host_export_host_test (300 frames as fast as they are taken, a finish every few frames without a stop, an encoder that keeps two back, more threads than frames may be inside, a spoilt picture, an encoder that stands still, a lock held over a frame and over a burst, a slow callback and one that never returns, a failure, a refusal and an end while an answer is held, a full ring)\n");
}
