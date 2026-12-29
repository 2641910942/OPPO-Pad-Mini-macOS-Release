// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors.
// Gate C: the profile, level, entropy coding and kind of bit rate an app asks of the hardware encoder are what the device has when the first
// frame comes (qcom_iris/kernel/VtHost.cpp, the driver's own source, over tests/host_shims/vt_host). The guest is VideoToolbox as macOS 27
// behaves: the encoder is started while the session is made, every setting comes after that, epfr before the first frame. The numbers are
// V4L2's (videodev2.h, v4l2-controls.h), the levels and their limits Table A-1 of H.264 and Table A.8 of H.265.
#undef NDEBUG
#include <assert.h>
#include <map>
#include <mutex>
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
int proc_selfpid(void) { return 1; }
ipc_space_t get_task_ipcspace(task_t) { return nullptr; }
vm_map_t get_task_map(task_t) { return nullptr; }
kern_return_t vm_map_region_recurse_64(vm_map_t, uint64_t *, uint64_t *, natural_t *, vm_region_submap_info_64_t, mach_msg_type_number_t *) { return KERN_FAILURE; }
kern_return_t mach_port_deallocate(ipc_space_t, mach_port_name_t) { return KERN_SUCCESS; }
}

// --- The device (IrisMedia.h): it takes these settings only before its first queue is started, as the firmware does -------------------
namespace {
enum : uint32_t { SFmt = 5, Querybuf = 9, Streamon = 18, SParm = 22, SCtrl = 28, Capture = 9, Output = 10 };
enum : uint32_t { BitrateMode = 0x9909ce, Bitrate = 0x9909cf, BitratePeak = 0x9909d0, Level264 = 0x990a67, Profile264 = 0x990a6b, ProfileHevc = 0x990b67,
                  LevelHevc = 0x990b68, Gop = 0x9909cb, Colours = 0x99f001, Entropy = 1 };   // Entropy: not by number, see iris_media_ioctl
struct Buffer { uint32_t index, type, bytesused, flags, field, pad; int64_t sec; uint32_t more[14], used, length, rest[14]; };
static_assert(sizeof(Buffer) == 88 + 64);
struct Coder { uint32_t width = 0, height = 0, raw = 0, rate = 0, colours = 0, frames = 0; bool started = false; std::map<uint32_t, uint32_t> has; };
std::recursive_mutex gDevice;
std::map<uint32_t, Coder> gCoders;
unsigned gStarts;
uint32_t gRefused;   // the queue that does not start: no memory
}
unsigned iris_media_devices(void) { return 2; }
bool iris_media_is_up(unsigned) { return true; }
const char *iris_media_card(unsigned d) { return d ? "iris encoder" : "iris decoder"; }
void iris_media_set_sink(unsigned, void (*)(void *, const uint8_t *, uint32_t), void *) {}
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
    if (code == SFmt) {
        c.width = w[2];
        c.height = w[3];
        if (w[0] == Output) c.raw = w[4];
    } else if (code == Querybuf) {
        Buffer *b = static_cast<Buffer *>(payload);
        b->length = b->type == Output ? (c.width + 127) / 128 * 256 * ((c.height + 31) / 32 * 32) * 3 / 2 + 65536 : 65536;
    } else if (code == Streamon && w[0] == gRefused) {
        return 12;
    } else if (code == SParm) {
        c.rate = w[4];
    } else if (code == Streamon) {
        if (!c.started) ++gStarts;
        c.started = true;
    } else if (code == SCtrl) {
        // The entropy mode's number is the driver's own business (IrisMedia.cpp takes the same): the one that is none of the others' and of H.264.
        const bool entropy = (w[0] & ~0xffu) == 0x990a00 && w[0] != Level264 && w[0] != Profile264;
        if (!c.started || w[0] == Bitrate || w[0] == BitratePeak) c.has[entropy ? uint32_t(Entropy) : w[0]] = w[1];
    }
    return 0;
}
static int queued(uint32_t session, const void *buffer) {
    std::lock_guard<std::recursive_mutex> l(gDevice);
    if (static_cast<const Buffer *>(buffer)->type == Output) ++gCoders.at(session).frames;
    return 0;
}
int iris_media_qbuf(unsigned, uint32_t session, void *buffer, IOMemoryDescriptor *) { return queued(session, buffer); }
int iris_media_qbuf(unsigned, uint32_t session, void *buffer, IOMemoryDescriptor *, const QcomIrisBuffer *) { return queued(session, buffer); }
int iris_media_map(unsigned, IOMemoryDescriptor *, uint64_t, QcomIrisBuffer **) { return 12; }
void iris_media_unmap(QcomIrisBuffer *) {}

// --- The app's pixel buffer: one IOSurface of two planes, 420v ----------------------------------------------------------------------------
namespace {
constexpr uint32_t SurfaceWidth = 320, SurfaceHeight = 192, SurfaceId = 7;
uint8_t gPixels[SurfaceWidth * SurfaceHeight * 3 / 2];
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
        u64(0x88, SurfaceWidth); u64(0x90, SurfaceHeight); u64(0xa0, 0); u64(0xa8, SurfaceWidth);
        u64(0x120, SurfaceWidth / 2); u64(0x128, SurfaceHeight / 2); u64(0x138, uint64_t(SurfaceWidth) * SurfaceHeight); u64(0x140, SurfaceWidth);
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
}

// --- The guest ---------------------------------------------------------------------------------------------------------------------------
namespace {
// A property list of one object, as CFPropertyListCreateData writes it.
struct Value {
    Bytes object;
    static Value string(const char *s) { Value v; const size_t n = strlen(s); if (n < 15) v.object = {uint8_t(0x50 | n)}; else v.object = {0x5f, 0x10, uint8_t(n)}; v.object.insert(v.object.end(), s, s + n); return v; }
    static Value number(int64_t n) { Value v; v.object = {0x13}; for (int i = 7; i >= 0; --i) v.object.push_back(uint8_t(uint64_t(n) >> 8 * i)); return v; }
    static Value real(double d) { Value v; uint64_t n; memcpy(&n, &d, 8); v.object = {0x23}; for (int i = 7; i >= 0; --i) v.object.push_back(uint8_t(n >> 8 * i)); return v; }
    static Value boolean(bool b) { Value v; v.object = {uint8_t(b ? 9 : 8)}; return v; }
    Bytes list() const {
        Bytes p = {'b', 'p', 'l', 'i', 's', 't', '0', '0'};
        p.insert(p.end(), object.begin(), object.end());
        const uint64_t table = p.size();
        p.push_back(8);
        Bytes trailer(32);
        trailer[6] = trailer[7] = trailer[15] = 1;
        put64(trailer.data() + 24, table);
        p.insert(p.end(), trailer.begin(), trailer.end());
        return p;
    }
};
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
    unsigned pixelBuffers = 0;      // Epba
    uint64_t request = 0;
    Guest() : host(vt_host_client_open(this, take, nullptr, 1)) { assert(host); }
    ~Guest() { vt_host_client_close(host); }
    static bool take(void *self, const uint8_t *m, uint32_t n) {
        Guest &g = *static_cast<Guest *>(self);
        Header h;
        int32_t error = 0;
        assert(header(m, n, h));
        paramS32(m, n, cc(",err"), error);
        std::lock_guard<std::mutex> l(g.lock);
        if (h.type == cc("Epba")) ++g.pixelBuffers;
        if (h.request && !(h.flags & FlagHostRequest)) g.answers[h.request] = error;
        return true;
    }
    struct Para { uint32_t key, type; Bytes value; };
    bool answered(uint64_t r) { for (unsigned ms = 0; ms < 3000; ++ms, usleep(1000)) { std::lock_guard<std::mutex> l(lock); if (answers.count(r)) return true; } return false; }
    int32_t send(uint32_t type, const std::vector<Para> &params = {}, bool surface = false) {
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
        vt_host_message(host, m.data(), uint32_t(m.size()), &id, surface);
        std::lock_guard<std::mutex> l(lock);                      // every answer looked at here comes before vt_host_message returns, except ecfr's
        return answers.count(request) ? answers[request] : 0;
    }
    int32_t start(bool hevc, uint32_t width, uint32_t height) {
        send(cc("+enc"), {{cc(",cod"), cc("=s32"), be(hevc ? cc("hvc1") : cc("avc1"), 4)}});
        Bytes size = be(width, 4), h = be(height, 4);
        size.insert(size.end(), h.begin(), h.end());
        return send(cc("esta"), {{cc(",vdi"), cc("=siz"), size}});
    }
    int32_t set(const char *key, const Value &v) {
        return send(cc("eset"), {{cc(",key"), cc("=cfs"), Value::string(key).list()}, {cc(",val"), cc("=plt"), v.list()}});
    }
    int32_t prepare() { return send(cc("epfr")); }
    int32_t give(int64_t n) {
        return send(cc("efrm"), {{cc(",frm"), cc("=s64"), be(uint64_t(n), 8)}, {cc(",pts"), cc("=tim"), time(n, 30)}, {cc(",dur"), cc("=tim"), time(1, 30)},
                                 {cc(",uui"), cc("=uid"), Bytes(16, uint8_t(n))}}, true);
    }
    void end() { send(cc("einv")); send(cc("-enc")); }
};
Coder now() {
    std::lock_guard<std::recursive_mutex> l(gDevice);
    assert(gCoders.size() == 1);
    return gCoders.begin()->second;
}

int64_t value(const Coder &c, uint32_t control) {   // without a word the driver below has High or Main, CABAC, a variable rate (IrisSession.c, enc_caps)
    const auto is = c.has.find(control);
    return is != c.has.end() ? int64_t(is->second) : control == Profile264 ? 4 : control == ProfileHevc || control == BitrateMode ? 0 : control == Entropy ? 1 : -1;
}

struct Case { const char *name; bool hevc; uint32_t width, height; std::vector<std::pair<const char *, Value>> set; std::map<uint32_t, uint32_t> with; unsigned starts; };
void settingsReachTheDevice() {
    const auto name = [](const char *s) { return Value::string(s); };
    const auto number = [](int64_t n) { return Value::number(n); };
    const std::vector<Case> cases = {
        {"nothing said", false, 1280, 720, {}, {{Profile264, 4}, {Level264, 14}, {Entropy, 1}, {BitrateMode, 0}}, 1},   // High, 5.0: the driver's own
        {"Baseline 3.1", false, 1280, 720, {{"ProfileLevel", name("H264_Baseline_3_1")}}, {{Profile264, 0}, {Level264, 9}, {Entropy, 0}, {Bitrate, 14000000}}, 2},
        {"Main, CAVLC", false, 1280, 720, {{"ProfileLevel", name("H264_Main_AutoLevel")}, {"H264EntropyMode", name("CAVLC")}}, {{Profile264, 2}, {Level264, 14}, {Entropy, 0}}, 2},
        // 720p at 60: 216000 blocks a second, 3.2. A level that has no room for it is not written into the stream.
        {"too low a level", false, 1280, 720, {{"ProfileLevel", name("H264_High_3_1")}, {"ExpectedFrameRate", number(60)}}, {{Profile264, 4}, {Level264, 10}}, 2},
        {"High 4.1 at 80 Mbit/s", false, 1920, 1080, {{"ProfileLevel", name("H264_High_4_1")}, {"AverageBitRate", number(80000000)}}, {{Level264, 12}, {Bitrate, 62500000}}, 2},
        {"the peak has the limit, too", false, 1280, 720, {{"VBVMaxBitRate", number(50000000)}, {"ProfileLevel", name("H264_Main_3_1")}, {"AverageBitRate", number(5000000)}},
         {{Bitrate, 5000000}, {BitratePeak, 14000000}}, 2},
        {"only the entropy coding", false, 1280, 720, {{"H264EntropyMode", name("CAVLC")}}, {{Profile264, 4}, {Level264, 14}, {Entropy, 0}}, 2},
        {"only the profile", false, 1280, 720, {{"ProfileLevel", name("H264_Main_AutoLevel")}}, {{Profile264, 2}, {Level264, 14}, {Entropy, 1}}, 2},
        {"a limit above the driver's own", false, 1280, 720, {{"ProfileLevel", name("H264_High_5_0")}, {"AverageBitRate", number(200000000)}}, {{Level264, 14}, {Bitrate, 160000000}}, 1},
        {"no rate given: by the size", false, 720, 576, {{"ProfileLevel", name("H264_Main_3_0")}}, {{Level264, 8}}, 2},          // 25 a second fit
        {"no rate given, too large", false, 1920, 1080, {{"ProfileLevel", name("H264_Main_3_1")}}, {{Level264, 11}}, 2},
        {"no level named, no limit", false, 1280, 720, {{"ProfileLevel", name("H264_High_AutoLevel")}, {"AverageBitRate", number(80000000)}}, {{Bitrate, 80000000}}, 1},
        {"constant rate", false, 1280, 720, {{"ConstantBitRate", number(4000000)}}, {{BitrateMode, 1}, {Bitrate, 4000000}}, 2},
        {"constant, then average", false, 1280, 720, {{"ConstantBitRate", number(4000000)}, {"AverageBitRate", number(3000000)}}, {{BitrateMode, 0}, {Bitrate, 3000000}}, 1},
        {"HEVC 4K at 30", true, 3840, 2160, {}, {{ProfileHevc, 0}, {LevelHevc, 7}}, 1},                                                // 5.0
        {"HEVC 4K at 60", true, 3840, 2160, {{"ExpectedFrameRate", number(60)}}, {{ProfileHevc, 0}, {LevelHevc, 8}}, 2},               // 5.1
        {"HEVC, constant rate", true, 1280, 720, {{"ConstantBitRate", number(4000000)}}, {{BitrateMode, 1}, {Bitrate, 4000000}}, 2},
        {"Main 10", true, 1280, 720, {{"ProfileLevel", name("HEVC_Main10_AutoLevel")}}, {{ProfileHevc, 2}, {LevelHevc, 7}}, 2},
    };
    for (const Case &c : cases) {
        Guest g;
        const unsigned before = gStarts;
        assert(!g.start(c.hevc, c.width, c.height));
        for (const auto &s : c.set) assert(!g.set(s.first, s.second));
        assert(!g.prepare() && !g.prepare());
        const Coder with = now();
        for (const auto &want : c.with) {
            const int64_t is = value(with, want.first);
            if (is != want.second) { fprintf(stderr, "%s: control %#x is %d, not %u\n", c.name, want.first, int(is), want.second); abort(); }
        }
        if (gStarts - before != c.starts) { fprintf(stderr, "%s: started %u times, not %u\n", c.name, gStarts - before, c.starts); abort(); }
        assert(with.raw == (with.has.count(ProfileHevc) && with.has.at(ProfileHevc) == 2 ? cc("010P") : cc("21VN")));
        g.end();
    }
}

// Examples of Table A-6 (the most pictures a second at a size) and one picture more; MaxBR of Table A-1.
void levels() {
    const struct { uint32_t width, height, fps, level, next; } most[] = {
        {176, 144, 15, 0, 2}, {352, 288, 7, 2, 3}, {352, 288, 15, 3, 4}, {352, 288, 30, 4, 6}, {352, 576, 25, 6, 8}, {720, 480, 15, 7, 8}, {720, 480, 30, 8, 9},
        {720, 576, 25, 8, 9}, {1280, 720, 30, 9, 10}, {1280, 720, 60, 10, 11}, {1920, 1080, 30, 11, 13}, {1920, 1080, 64, 13, 14}, {1920, 1080, 72, 14, 15},
        {3840, 2160, 30, 15, 16}, {4096, 2160, 60, 16, 17}, {8192, 4320, 30, 17, 17},
    };
    for (const auto &m : most) assert(h264LevelFor(m.width, m.height, m.fps) == m.level && h264LevelFor(m.width, m.height, m.fps + 1) == m.next);
    assert(h264LevelFor(4096, 64, 1) == 11 && h264LevelFor(64, 4096, 1) == 11);     // 256 blocks long: 8 times 8192 is the first that has room
    const uint32_t kilobits[18] = {64, 0, 192, 384, 768, 2000, 4000, 4000, 10000, 14000, 20000, 20000, 50000, 50000, 135000, 240000, 240000, 240000};
    for (uint32_t level = 0; level < 19; ++level) {
        const uint32_t k = level < 18 ? kilobits[level] : 0;
        for (const uint32_t profile : {0u, 1u, 2u}) assert(h264LevelBitRate(profile, level) == k * 1000);
        for (const uint32_t profile : {4u, 17u}) assert(h264LevelBitRate(profile, level) == k * 1250);
    }
}

bool framesCome(unsigned n) { for (unsigned ms = 0; ms < 3000; ++ms, usleep(1000)) if (now().frames == n) return true; return false; }

// Everything else the app has said is the new start's, too, and a frame that comes without epfr finds the settings as well. After the first
// frame the encoder is not started again: frames would be lost.
void beforeAndAfterAFrame() {
    Guest g;
    const unsigned before = gStarts;
    assert(!g.start(false, SurfaceWidth, SurfaceHeight));
    assert(g.pixelBuffers == 1);
    assert(!g.set("ColorPrimaries", Value::string("ITU_R_2020")) && !g.set("MaxKeyFrameInterval", Value::number(48)) && !g.set("ExpectedFrameRate", Value::number(60)));
    assert(!g.set("ProfileLevel", Value::string("H264_Main_3_1")));
    assert(!g.give(0) && framesCome(1) && gStarts - before == 2);
    const Coder with = now();
    assert(value(with, Profile264) == 2 && value(with, Level264) == 9 && with.rate == 60u << 16 && with.has.at(Gop) == 47 && (with.has.at(Colours) >> 16 & 0xff) == 9);
    assert(g.pixelBuffers == 1);                          // the frames are the same: no new pool for them
    assert(!g.set("ProfileLevel", Value::string("H264_High_4_1")) && !g.give(1) && framesCome(2) && !g.prepare() && gStarts - before == 2);
    g.end();

    Guest named;                                          // the same profile and level, but now it is the app's, and its limit counts
    const unsigned first = gStarts;
    assert(!named.start(false, 1280, 720) && !named.set("AverageBitRate", Value::number(150000000)) && !named.set("ProfileLevel", Value::string("H264_Main_AutoLevel")));
    assert(!named.set("ExpectedFrameRate", Value::number(24)) && !named.prepare() && now().rate == 24u << 16);
    assert(value(now(), Level264) == 14 && value(now(), Bitrate) == 150000000);
    assert(!named.set("ProfileLevel", Value::string("H264_Main_5_0")) && !named.prepare() && gStarts - first == 3);
    assert(value(now(), Level264) == 14 && value(now(), Bitrate) == 135000000);
    named.end();

    Guest ten;
    assert(!ten.start(true, SurfaceWidth, SurfaceHeight) && !ten.set("ProfileLevel", Value::string("HEVC_Main10_AutoLevel")) && !ten.prepare() && ten.pixelBuffers == 2);
    ten.end();
}

// No memory for the second start: every answer says so, no frame is swallowed, and with memory again it goes on.
void startsAgainAfterAFailure() {
    for (const uint32_t queue : {uint32_t(Capture), uint32_t(Output)}) {
        Guest g;
        assert(!g.start(false, SurfaceWidth, SurfaceHeight) && !g.set("ProfileLevel", Value::string("H264_Main_3_1")));
        gRefused = queue;
        assert(g.prepare() && g.prepare() && g.give(0) && g.give(1));
        { std::lock_guard<std::recursive_mutex> l(gDevice); assert(gCoders.empty()); }
        gRefused = 0;
        assert(!g.give(2) && framesCome(1) && value(now(), Level264) == 9);
        g.end();
    }
}

// An ecfr without a frame out, and the first frame of a new start at its heels: it is answered.
void finishBeforeAStart() {
    for (unsigned i = 0; i < 60; ++i) {
        Guest g;
        assert(!g.start(false, SurfaceWidth, SurfaceHeight) && !g.set("ProfileLevel", Value::string("H264_Main_3_1")));
        g.send(cc("ecfr"));
        const uint64_t finish = g.request;
        assert(!g.give(0) && g.answered(finish));
        g.end();
    }
}
}

int main() {
    SurfaceRoot root;
    opdHostSurfaceRoot = &root;
    levels();
    settingsReachTheDevice();
    beforeAndAfterAFrame();
    startsAgainAfterAFailure();
    finishBeforeAStart();
    printf("PASS: vt_encode_settings_host_test (profile, level, entropy coding, constant rate and the level's bit rate are the device's when the first frame comes; a start that fails is told)\n");
}
