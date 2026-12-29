// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C: the decoder device of the video core (qcom_iris/kernel/IrisMedia.cpp over src/IrisSession.c, both the driver's own sources)
// played by a small firmware, through a change of the picture size inside a stream. What the client must see is the "Dynamic
// Resolution Change" of V4L2's stateful decoder interface (kernel documentation, dev-decoder); what the firmware must be sent is
// the order of mainline's iris driver (iris_vb2.c, iris_vdec.c: iris_process_streamon_output).
#undef NDEBUG
#include <assert.h>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <stdio.h>
#include <string.h>
#include <thread>
#include <vector>
#include <IOKit/IOMemoryDescriptor.h>
#include "IrisMedia.h"
#include "QcomIrisDevice.h"
#include "VtWire.h"
extern "C" {
extern volatile uint32_t iris_media_stats[17];
extern volatile uint64_t iris_media_work[4];
#include "QcomIrisHfi.h"
#include "QcomIrisSession.h"
}

// --- The firmware ----------------------------------------------------------------------------------------------------------------
namespace {
constexpr uint32_t StreamonCapture = 9, StreamonOutput = 10;   // V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, _OUTPUT_MPLANE
struct Command { uint32_t type, port, value; };
IOLock gLock;
uint64_t gClock;                             // mach_absolute_time
qcom_iris_core gCore;
qcom_iris_session *gSession;
std::vector<Command> gCommands;              // commands, no buffers and no properties
std::vector<Command> gBitRates;              // the encoder's rate and peak, in the order they were sent
std::deque<qcom_iris_hfi_buffer> gPictures;  // the raw picture buffers the firmware holds
std::deque<qcom_iris_hfi_buffer> gCoded;     // the encoder's buffers for coded pictures
std::deque<qcom_iris_hfi_buffer> gInputs;    // the decoder's bitstream buffers it holds
bool gStopRaw;                               // a STOP of the picture side to answer
void (*gWhileClosing)();                     // runs during the wait for CLOSE's answer, with the lock dropped as the kernel's wait does
int gPowered;                                // gets of the core not yet put
int gMapped;                                 // the client's buffers mapped for the device
bool gSilent;                                // the firmware answers nothing
bool gCheckRelease, gUnpoweredRelease;       // a mapping released with no get held, while gCheckRelease
unsigned gGivenBack;

void deliver(uint32_t type, uint32_t port, uint32_t payloadInfo, const void *payload, uint32_t size) {
    alignas(8) uint8_t message[256];
    qcom_iris_hfi_writer w;
    qcom_iris_hfi_begin(&w, message, sizeof message, gSession->session_id, 1);
    qcom_iris_hfi_add(&w, type, HFI_FW_FLAGS_SUCCESS, payloadInfo, port, 1, payload, size);
    assert(w.ok);
    qcom_iris_session_handle(gSession, message);
}
void giveBack(uint32_t bytes, uint64_t timestamp, uint32_t flags, uint32_t offset = 0) {
    auto &q = gSession->encoder ? gCoded : gPictures;
    assert(!q.empty());
    qcom_iris_hfi_buffer b = q.front();
    q.pop_front();
    b.data_offset = offset; b.data_size = bytes; b.timestamp = timestamp; b.flags = flags;
    deliver(HFI_CMD_BUFFER, gSession->encoder ? HFI_PORT_BITSTREAM : HFI_PORT_RAW, HFI_PAYLOAD_STRUCTURE, &b, sizeof b);
}
void coded(uint32_t bytes, uint64_t timestamp, uint32_t flags) {
    IOLockLock(&gLock);
    assert(!gCoded.empty());
    qcom_iris_hfi_buffer b = gCoded.front();
    gCoded.pop_front();
    b.data_size = bytes; b.timestamp = timestamp; b.flags = flags;
    deliver(HFI_CMD_BUFFER, HFI_PORT_BITSTREAM, HFI_PAYLOAD_STRUCTURE, &b, sizeof b);
    IOLockUnlock(&gLock);
}
void picture(uint64_t timestamp) { IOLockLock(&gLock); giveBack(1000, timestamp, 0); IOLockUnlock(&gLock); }
void last(uint32_t flag) { IOLockLock(&gLock); giveBack(0, 0, flag); IOLockUnlock(&gLock); }
void info(uint32_t type) { IOLockLock(&gLock); deliver(type, HFI_PORT_RAW, HFI_PAYLOAD_NONE, nullptr, 0); IOLockUnlock(&gLock); }
// The stream's new size: `right`, `bottom` cut from the coded picture.
void settings(uint32_t width, uint32_t height, uint32_t right = 0, uint32_t bottom = 0, uint32_t bits = 8) {
    alignas(8) uint8_t message[512];
    qcom_iris_hfi_writer w;
    IOLockLock(&gLock);
    const uint32_t resolution = width << 16 | height, crop[2] = {0, right << 16 | bottom}, depth = bits << 16 | bits, count = 6;
    qcom_iris_hfi_begin(&w, message, sizeof message, gSession->session_id, 1);
    qcom_iris_hfi_add(&w, HFI_PROP_BITSTREAM_RESOLUTION, 0, HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, 1, &resolution, 4);
    qcom_iris_hfi_add(&w, HFI_PROP_CROP_OFFSETS, 0, HFI_PAYLOAD_64_PACKED, HFI_PORT_BITSTREAM, 2, crop, 8);
    qcom_iris_hfi_add(&w, HFI_PROP_LUMA_CHROMA_BIT_DEPTH, 0, HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, 3, &depth, 4);
    qcom_iris_hfi_add(&w, HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT, 0, HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, 4, &count, 4);
    qcom_iris_hfi_add(&w, HFI_CMD_SETTINGS_CHANGE, HFI_FW_FLAGS_SUCCESS, HFI_PAYLOAD_NONE, HFI_PORT_BITSTREAM, 5, nullptr, 0);
    assert(w.ok);
    qcom_iris_session_handle(gSession, message);
    IOLockUnlock(&gLock);
}
}  // namespace

// --- The board (QcomIrisDevice.h) and the core, as far as the decoder device calls them ---------------------------------------------
bool QcomIrisDeviceReady(void) { return true; }
IOLock *QcomIrisDeviceLock(void) { return &gLock; }
extern "C" uint64_t mach_absolute_time(void) { return gClock; }
qcom_iris_core *QcomIrisDeviceCore(void) { return &gCore; }
int QcomIrisDeviceMap(IOMemoryDescriptor *memory, uint64_t offset, uint64_t length, QcomIrisBuffer *b) {
    static uint32_t next = 0x10000000;
    assert(memory->getLength() >= offset + length);
    *b = {memory, next, offset, length, nullptr, nullptr};
    ++gMapped;
    next += uint32_t(length + 4095) & ~4095u;
    return 0;
}
void QcomIrisDeviceRelease(QcomIrisBuffer *b) { *b = {}; --gMapped; if (gCheckRelease && !gPowered) gUnpoweredRelease = true; }
int QcomIrisDeviceAllocateInternal(uint32_t, uint64_t *address, void **handle) {
    static uint32_t next = 0x80000000;
    *address = next; *handle = new char; next += 4096;
    return 0;
}
void QcomIrisDeviceReleaseInternal(void *handle) { delete static_cast<char *>(handle); }
int QcomIrisDeviceSend(const void *message, uint32_t) {
    for (const qcom_iris_hfi_packet *p = qcom_iris_hfi_next(message, nullptr); p; p = qcom_iris_hfi_next(message, p)) {
        if (p->type == HFI_PROP_TOTAL_BITRATE || p->type == HFI_PROP_TOTAL_PEAK_BITRATE) gBitRates.push_back({p->type, p->port, p->payload[0]});
        if (p->type <= HFI_CMD_BEGIN || p->type >= HFI_CMD_END) continue;
        if (p->type == HFI_CMD_BUFFER) {
            qcom_iris_hfi_buffer b;
            memcpy(&b, p->payload, sizeof b);
            if (b.type == HFI_BUFFER_RAW) gPictures.push_back(b);
            else if (b.type == HFI_BUFFER_BITSTREAM) (gSession->encoder ? gCoded : gInputs).push_back(b);
            continue;
        }
        gCommands.push_back({p->type, p->port, p->size > sizeof *p ? p->payload[0] : 0});
        if (p->type == HFI_CMD_STOP && p->port == HFI_PORT_RAW) gStopRaw = true;
    }
    return 0;
}
// The firmware answers while the driver waits: at a STOP every picture buffer comes back empty first.
bool QcomIrisDeviceWait(qcom_iris_session *s, unsigned) {
    if (gSilent) { gStopRaw = false; return false; }
    if (gWhileClosing && s->awaited == HFI_CMD_CLOSE) { IOLockUnlock(&gLock); gWhileClosing(); IOLockLock(&gLock); }
    if (gStopRaw) {
        gStopRaw = false;
        while (!gPictures.empty()) { giveBack(0, 0, 0); ++gGivenBack; }
        deliver(HFI_CMD_STOP, HFI_PORT_RAW, HFI_PAYLOAD_NONE, nullptr, 0);
    }
    s->responded = true;
    return true;
}
void QcomIrisDeviceSignal(qcom_iris_session *) {}
extern "C" {
int qcom_iris_core_get(qcom_iris_core *) { ++gPowered; return 0; }
void qcom_iris_core_put(qcom_iris_core *) { assert(gPowered-- > 0); }
int qcom_iris_core_init(qcom_iris_core *c) { c->state = QcomIrisCoreInit; return 0; }
uint32_t qcom_iris_core_session_id(qcom_iris_core *c) { return ++c->next_session_id; }
int qcom_iris_core_add_session(qcom_iris_core *, qcom_iris_session *s) { gSession = s; return 0; }
void qcom_iris_core_remove_session(qcom_iris_core *, qcom_iris_session *) { gSession = nullptr; }
int qcom_iris_core_close_session(qcom_iris_core *c, qcom_iris_session *s) {
    const int r = qcom_iris_session_close(s);
    qcom_iris_core_remove_session(c, s);
    if (r) qcom_iris_session_discard(s);
    return r;
}
}

// --- The client --------------------------------------------------------------------------------------------------------------------
namespace {
enum : uint32_t { GFmt = 4, SFmt = 5, Reqbufs = 8, Querybuf = 9, Streamon = 18, Streamoff = 19, EncoderCmd = 77, GSelection = 94, DecoderCmd = 96 };
enum : uint32_t { Error = 0x40, Last = 0x100000, Eos = 2, SourceChange = 5 };
struct Event { uint32_t kind, type, index, bytes, flags; int64_t timestamp; };   // kind 1 a dequeued buffer, 2 an event
struct Buffer { uint32_t index, type, words[20]; uint32_t bytesused, length, rest[14]; };   // v4l2_buffer and one v4l2_plane
static_assert(sizeof(Buffer) == 88 + 64);
std::mutex gEventLock;
std::condition_variable gEventCome;
std::deque<Event> gEvents;
uint32_t gOpen;   // the session whose events are wanted: a closed one's go nowhere, as in VtHost.cpp's mediaSink

void sink(void *, const uint8_t *bytes, uint32_t size) {
    Event e = {};
    memcpy(&e.kind, bytes, 4);
    if (e.kind == 1) {
        Buffer b;
        assert(size == 8 + sizeof b);
        memcpy(&b, bytes + 8, sizeof b);
        e.type = b.type; e.index = b.index; e.bytes = b.bytesused; e.flags = b.words[1];
        memcpy(&e.timestamp, bytes + 8 + 24, 8);
    } else if (e.kind == 2) {
        memcpy(&e.type, bytes + 8, 4);
    }
    uint32_t session;
    memcpy(&session, bytes + 4, 4);
    std::lock_guard<std::mutex> hold(gEventLock);
    if (session != gOpen) return;
    gEvents.push_back(e);
    gEventCome.notify_all();
}
Event next() {
    std::unique_lock<std::mutex> hold(gEventLock);
    assert(gEventCome.wait_for(hold, std::chrono::seconds(5), [] { return !gEvents.empty(); }));
    const Event e = gEvents.front();
    gEvents.pop_front();
    return e;
}
void expectEvent(uint32_t type) {
    const Event e = next();
    assert(e.kind == 2 && e.type == type);
}
uint32_t expectPicture(int64_t timestamp) {
    const Event e = next();
    assert(e.kind == 1 && e.type == StreamonCapture && e.bytes == 1000 && e.timestamp == timestamp && !(e.flags & (Error | Last)));
    return e.index;
}
void expectLast() {
    const Event e = next();
    assert(e.kind == 1 && e.type == StreamonCapture && !e.bytes && (e.flags & Last) && !(e.flags & Error));
}

struct Decoder {
    uint32_t id = 0;
    std::vector<IOMemoryDescriptor *> memory;
    uint32_t length = 0;

    int call(uint32_t code, void *payload, uint32_t size) { return iris_media_ioctl(IrisMediaDecoder, id, code, payload, size, size); }
    int call(uint32_t code, uint32_t type) { return call(code, &type, 4); }
    int request(uint32_t type, uint32_t &count) {
        uint32_t r[5] = {count, type, 2 /* USERPTR */, 0, 0};
        const int e = call(Reqbufs, r, sizeof r);
        count = r[0];
        return e;
    }
    void open(uint32_t fourcc, uint32_t width, uint32_t height) {
        gCommands.clear(); gPictures.clear(); gInputs.clear(); gGivenBack = 0;
        assert(!iris_media_open(IrisMediaDecoder, &id));
        { std::lock_guard<std::mutex> hold(gEventLock); gOpen = id; }
        uint32_t f[52] = {StreamonOutput, 0, width, height, fourcc};
        assert(!call(SFmt, f, sizeof f));
        uint32_t count = 4;
        assert(!request(StreamonOutput, count) && count == 4);
        assert(!call(Streamon, StreamonOutput));
    }
    // The capture setup of the interface: G_FMT, the visible rectangle, REQBUFS, QUERYBUF, QBUF, STREAMON.
    void capture(uint32_t stride, uint32_t rows, uint32_t width, uint32_t height) {
        uint32_t f[52] = {StreamonCapture};
        assert(!call(GFmt, f, sizeof f) && f[2] == stride && f[3] == rows);
        uint32_t s[16] = {1 /* V4L2_BUF_TYPE_VIDEO_CAPTURE */, 0x100 /* V4L2_SEL_TGT_COMPOSE */};
        assert(!call(GSelection, s, sizeof s) && !s[3] && !s[4] && s[5] == width && s[6] == height);
        uint32_t count = 6;
        assert(!request(StreamonCapture, count) && count >= 6);
        Buffer b = {};
        b.type = StreamonCapture;
        assert(!call(Querybuf, &b, sizeof b));
        length = b.length;
        assert(length >= stride * rows * 3 / 2);
        for (uint32_t i = 0; i < 6; ++i) { memory.push_back(new IOMemoryDescriptor(length)); assert(!queue(i)); }
        assert(!call(Streamon, StreamonCapture));
        assert(gPictures.size() == 6);
        for (const auto &p : gPictures) assert(p.buffer_size == length);
    }
    int queue(uint32_t index) {
        Buffer b = {};
        b.index = index; b.type = StreamonCapture; b.words[13] = 2; b.length = length;
        return iris_media_qbuf(IrisMediaDecoder, id, &b, memory[index]);
    }
    void release() {
        uint32_t none = 0;
        assert(!call(Streamoff, StreamonCapture) && !request(StreamonCapture, none));
        for (IOMemoryDescriptor *m : memory) delete m;
        memory.clear();
    }
    void close() {
        { std::lock_guard<std::mutex> hold(gEventLock); assert(gEvents.empty()); gOpen = 0; }
        assert(!iris_media_close(IrisMediaDecoder, id));
        for (IOMemoryDescriptor *m : memory) delete m;
        memory.clear();
    }
};

unsigned at(uint32_t type, uint32_t port, unsigned from) {
    for (unsigned i = from; i < gCommands.size(); ++i) if (gCommands[i].type == type && gCommands[i].port == port) return i;
    return ~0u;
}

// Pictures of one size, a change to another inside the stream, pictures of that one.
void change(uint32_t fourcc, uint32_t w, uint32_t h, uint32_t stride, uint32_t rows, uint32_t w2, uint32_t h2, uint32_t coded2, uint32_t stride2,
            uint32_t rows2) {
    Decoder d;
    d.open(fourcc, w, h);
    settings(w, h);
    expectEvent(SourceChange);
    d.capture(stride, rows, w, h);
    const uint32_t before = d.length;
    picture(1);
    assert(!d.queue(expectPicture(1)));

    settings(coded2, h2, coded2 - w2);
    expectEvent(SourceChange);
    // The pictures from before are still to come: their buffers go on in the size they were asked for with.
    for (int64_t t = 2; t < 12; ++t) {
        picture(t);
        assert(!d.queue(expectPicture(t)));
        assert(gPictures.back().buffer_size == before);
    }
    last(HFI_BUF_FW_FLAG_PSC_LAST);
    expectLast();                    // and no EOS: the stream goes on
    const unsigned from = unsigned(gCommands.size());
    d.release();
    assert(gGivenBack == 5 && gPictures.empty());
    d.capture(stride2, rows2, w2, h2);
    const unsigned stop = at(HFI_CMD_STOP, HFI_PORT_RAW, from), resume = at(HFI_CMD_RESUME, HFI_PORT_BITSTREAM, from),
                   start = at(HFI_CMD_START, HFI_PORT_RAW, from);
    assert(stop < resume && resume < start && start != ~0u);
    assert(gCommands[resume].value == HFI_CMD_SETTINGS_CHANGE);
    assert(gSession->src_width == coded2 && gSession->src_height == h2 && gSession->state == QcomIrisStreaming && !gSession->sub_state);
    // Nothing in between: what the stop gave back is no picture.
    picture(20);
    assert(!d.queue(expectPicture(20)));
    d.close();
}

// A drain asked for while the change is under way ends behind it.
void drainAcross() {
    Decoder d;
    d.open(0x30395056 /* VP90 */, 1920, 1080);
    settings(1920, 1080);
    expectEvent(SourceChange);
    d.capture(1920, 1088, 1920, 1080);
    uint32_t stop[18] = {1};
    assert(!d.call(DecoderCmd, stop, sizeof stop));
    settings(1280, 720);
    expectEvent(SourceChange);
    last(HFI_BUF_FW_FLAG_PSC_LAST);
    expectLast();
    d.release();
    d.capture(1280, 736, 1280, 720);
    picture(7);
    expectPicture(7);
    last(HFI_BUF_FW_FLAG_LAST);
    expectLast();
    expectEvent(Eos);
    d.close();
}

// A drain and the same stream again (a jump in a film): the firmware keeps the picture buffers it has, so it is given each one once.
// OPPO's driver sends a buffer at once while both ports stream, paused or not (msm_vidc_streaming_state), and nothing again at the
// restart (msm_vdec_start_cmd: only what was postponed, before the ports go on).
void drainAndGoOn() {
    Decoder d;
    d.open(0x43564548 /* HEVC */, 1920, 1080);
    settings(1920, 1080);
    expectEvent(SourceChange);
    d.capture(1920, 1088, 1920, 1080);
    int64_t t = 0;
    for (int jump = 0; jump < 3; ++jump) {
        picture(++t);
        const uint32_t late = expectPicture(t);
        uint32_t stop[18] = {1}, start[18] = {0};
        assert(!d.call(DecoderCmd, stop, sizeof stop));
        last(HFI_BUF_FW_FLAG_LAST);
        const Event end = next();
        assert(end.kind == 1 && end.type == StreamonCapture && !end.bytes && (end.flags & Last));
        expectEvent(Eos);
        assert(!d.queue(late));                       // the picture before the last one, handed over meanwhile
        if (jump & 1) assert(!d.queue(end.index));
        const unsigned from = unsigned(gCommands.size());
        assert(!d.call(DecoderCmd, start, sizeof start));
        assert(at(HFI_CMD_RESUME, HFI_PORT_RAW, from) != ~0u);
        if (!(jump & 1)) assert(!d.queue(end.index));
        assert(gPictures.size() == 6);
        unsigned seen = 0;
        for (const auto &p : gPictures) { assert(!(seen & 1u << p.index)); seen |= 1u << p.index; }
        for (int k = 0; k < 8; ++k) { picture(++t); assert(!d.queue(expectPicture(t))); }
        assert(gPictures.size() == 6);
    }
    d.close();
}

// An encoder's drain and restart: a buffer for a coded picture that is queued in between is the firmware's too, and none is lost.
void encoderDrainsAndGoesOn() {
    uint32_t id = 0, count = 4, stop[10] = {1}, start[10] = {0};
    gCoded.clear();
    assert(!iris_media_open(IrisMediaEncoder, &id));
    { std::lock_guard<std::mutex> hold(gEventLock); gOpen = id; }
    auto call = [&](uint32_t code, void *payload, uint32_t size) { return iris_media_ioctl(IrisMediaEncoder, id, code, payload, size, size); };
    uint32_t h264[52] = {StreamonCapture, 0, 1920, 1080, 0x34363248}, nv12[52] = {StreamonOutput, 0, 1920, 1080, 0x3231564e};
    assert(!call(SFmt, h264, sizeof h264) && !call(SFmt, nv12, sizeof nv12));
    uint32_t request[5] = {count, StreamonCapture, 2 /* USERPTR */, 0, 0};
    assert(!call(Reqbufs, request, sizeof request) && request[0] == count);
    Buffer b = {};
    b.type = StreamonCapture;
    assert(!call(Querybuf, &b, sizeof b) && b.length);
    const uint32_t length = b.length;
    std::vector<IOMemoryDescriptor *> memory;
    for (uint32_t i = 0; i < count; ++i) memory.push_back(new IOMemoryDescriptor(length));
    auto queue = [&](uint32_t index) {
        Buffer q = {};
        q.index = index; q.type = StreamonCapture; q.words[13] = 2; q.length = length;
        return iris_media_qbuf(IrisMediaEncoder, id, &q, memory[index]);
    };
    for (uint32_t i = 0; i < count; ++i) assert(!queue(i));
    for (uint32_t type : {StreamonOutput, StreamonCapture}) assert(!call(Streamon, &type, 4));
    assert(gCoded.size() == count);
    for (int64_t t = 1; t <= 3; ++t) {
        coded(1000, uint64_t(t), 0);
        const uint32_t late = expectPicture(t);
        assert(!call(EncoderCmd, stop, sizeof stop));
        coded(0, 0, HFI_BUF_FW_FLAG_LAST);
        const Event end = next();
        assert(end.kind == 1 && end.type == StreamonCapture && (end.flags & Last));
        expectEvent(Eos);
        assert(!queue(late) && !queue(end.index));
        assert(!call(EncoderCmd, start, sizeof start));
        assert(gCoded.size() == count);
        unsigned seen = 0;
        for (const auto &c : gCoded) { assert(!(seen & 1u << c.index)); seen |= 1u << c.index; }
    }
    { std::lock_guard<std::mutex> hold(gEventLock); assert(gEvents.empty()); gOpen = 0; }
    assert(!iris_media_close(IrisMediaEncoder, id));
    for (IOMemoryDescriptor *m : memory) delete m;
}

// No buffer there for the flag: the firmware's information packet says it.
void lastWithoutBuffer() {
    Decoder d;
    d.open(0x30395056, 1920, 1080);
    settings(1920, 1080);
    expectEvent(SourceChange);
    d.capture(1920, 1088, 1920, 1080);
    for (int64_t t = 1; t <= 6; ++t) { picture(t); expectPicture(t); }
    settings(1280, 720);
    expectEvent(SourceChange);
    info(HFI_INFO_HFI_FLAG_PSC_LAST);
    expectEvent(Eos);
    d.release();
    d.capture(1280, 736, 1280, 720);
    picture(9);
    assert(!d.queue(expectPicture(9)));
    uint32_t stop[18] = {1};
    assert(!d.call(DecoderCmd, stop, sizeof stop));
    info(HFI_INFO_HFI_FLAG_DRAIN_LAST);
    expectEvent(Eos);
    d.close();
}

// The size VideoToolbox's pixel buffers get (VtHost.cpp, followStream).
void streamSize() {
    using vtwire::takeStreamSize;
    uint32_t w = 854, h = 480;
    assert(!takeStreamSize(856, 480, false, w, h) && w == 854 && h == 480);     // the coded size rounded up: the same picture
    assert(!takeStreamSize(854, 480, false, w, h) && !takeStreamSize(0, 0, true, w, h) && w == 854);
    assert(takeStreamSize(1920, 1080, true, w, h) && w == 1920 && h == 1080);   // a change inside the stream
    assert(!takeStreamSize(1920, 1088, false, w, h) && h == 1080);
    assert(!takeStreamSize(1920, 1080, true, w, h));                            // a change of something else
    assert(takeStreamSize(1918, 1080, true, w, h) && w == 1918);                // there nothing else says the size
    w = 1920;
    assert(takeStreamSize(640, 360, false, w, h) && w == 640 && h == 360);      // started again after a change, from the old description
}

// The time the clock level is chosen from (IrisBusy.h): an input and a buffer for its picture both inside, and nothing else.
void busyTime() {
    auto busy = [] { IOLockLock(&gLock); const uint64_t t = iris_media_busy(gClock); IOLockUnlock(&gLock); return t; };
    auto pass = [&](uint64_t ticks) { const uint64_t before = busy(); gClock += ticks; return busy() - before; };
    gClock = 1000;
    const uint64_t work[4] = {iris_media_work[0], iris_media_work[1], iris_media_work[2], iris_media_work[3]};
    Decoder d;
    d.open(0x30395056, 1920, 1080);
    Buffer first = {};
    first.type = StreamonOutput;
    assert(!d.call(Querybuf, &first, sizeof first) && first.length);
    IOMemoryDescriptor bits(first.length);
    auto input = [&](uint32_t index) {
        Buffer b = {};
        b.index = index; b.type = StreamonOutput; b.words[13] = 2; b.bytesused = 5000; b.length = first.length;
        assert(!iris_media_qbuf(IrisMediaDecoder, d.id, &b, &bits));
    };
    auto inputBack = [&] {
        IOLockLock(&gLock);
        qcom_iris_hfi_buffer b = gInputs.front();
        gInputs.pop_front();
        b.data_size = 0; b.flags = 0;
        deliver(HFI_CMD_BUFFER, HFI_PORT_BITSTREAM, HFI_PAYLOAD_STRUCTURE, &b, sizeof b);
        IOLockUnlock(&gLock);
        assert(next().type == StreamonOutput);
    };
    assert(pass(50) == 0);            // nothing given yet
    input(0);
    assert(pass(30) == 30);           // the headers are read before CAPTURE runs
    settings(1920, 1080);
    expectEvent(SourceChange);
    d.capture(1920, 1088, 1920, 1080);
    input(1);
    assert(pass(40) == 40);
    inputBack();
    assert(pass(40) == 40);           // the other one is still inside
    uint32_t last = 0;
    for (int64_t t = 1; t <= 6; ++t) { assert(pass(1) == 1); picture(t); last = expectPicture(t); }
    assert(pass(500) == 0);           // no buffer for a picture left: a paused film
    assert(!d.queue(last));
    assert(pass(20) == 20);
    inputBack();
    assert(pass(500) == 0);           // pictures wanted, nothing to decode
    input(2);
    assert(pass(10) == 10);
    d.release();
    d.close();
    assert(pass(500) == 0);           // closed with an input inside
    // The work done, for the choice of the level: 1920x1088 is 120 x 68 blocks; six pictures, three inputs of 5000 bytes; nothing encoded
    assert(iris_media_work[0] - work[0] == 6u * 120u * 68u && iris_media_work[1] == work[1]);
    assert(iris_media_work[2] - work[2] == 6u && iris_media_work[3] - work[3] == 3u * 5000u);

    // An input inside when CAPTURE starts without a buffer, when the stream is of a kind that is not decoded here, and when nobody takes the events
    for (const int way : {0, 1, 2}) {
        Decoder e;
        e.open(0x30395056, 1920, 1080);
        assert(!e.call(Querybuf, &first, sizeof first));
        auto give = [&](uint32_t index) {
            Buffer b = {};
            b.index = index; b.type = StreamonOutput; b.words[13] = 2; b.bytesused = 5000; b.length = first.length;
            return iris_media_qbuf(IrisMediaDecoder, e.id, &b, &bits);
        };
        assert(!give(1));
        assert(pass(15) == 15);
        if (way == 0) {
            settings(1920, 1080);
            expectEvent(SourceChange);
            uint32_t f[52] = {StreamonCapture}, count = 6;
            assert(!e.call(GFmt, f, sizeof f) && !e.request(StreamonCapture, count));
            assert(!e.call(Streamon, StreamonCapture));
        } else if (way == 1) {
            settings(1920, 1080, 0, 0, 12);
            assert(next().kind == 0 && next().kind == 0);                // the session's error and the stream's
        } else {
            unsigned given = 0;
            {
                std::lock_guard<std::mutex> hold(gEventLock);           // the sink waits
                while (given < 1000 && !give(0)) {
                    ++given;
                    IOLockLock(&gLock);
                    qcom_iris_hfi_buffer b = gInputs.back();
                    gInputs.pop_back();
                    b.data_size = 0; b.flags = 0;
                    deliver(HFI_CMD_BUFFER, HFI_PORT_BITSTREAM, HFI_PAYLOAD_STRUCTURE, &b, sizeof b);
                    IOLockUnlock(&gLock);
                }
                assert(given > 256 && given < 260 && pass(500) == 0);
            }
            while (next().kind != 0) --given;
            assert(given == 1);                                          // the one that found no room; the error comes in its place
        }
        assert(pass(500) == 0);
        e.close();
    }

    // An input inside when its port is stopped, one given to a stopped port, and one inside when the session fails
    for (const bool fails : {false, true}) {
        Decoder e;
        e.open(0x30395056, 1920, 1080);
        assert(!e.call(Querybuf, &first, sizeof first));
        Buffer b = {};
        b.type = StreamonOutput; b.words[13] = 2; b.bytesused = 5000; b.length = first.length;
        assert(!iris_media_qbuf(IrisMediaDecoder, e.id, &b, &bits));
        settings(1920, 1080);
        expectEvent(SourceChange);
        e.capture(1920, 1088, 1920, 1080);
        assert(pass(15) == 15);
        if (fails) {
            IOLockLock(&gLock);
            gSession->ops->failed(gSession->ops->context, gSession, 7);
            IOLockUnlock(&gLock);
            assert(next().kind == 0);
        } else {
            assert(!e.call(Streamoff, StreamonOutput));
            assert(pass(500) == 0);
            (void)iris_media_qbuf(IrisMediaDecoder, e.id, &b, &bits);
        }
        assert(pass(500) == 0);
        if (!fails) e.release();
        e.close();
    }
}

// Calls for a session while it is being closed (the wait for the firmware's answer drops the lock), from another thread: an ioctl
// finds no session, and a second close waits for the first (iris_media_stats[15]) and then finds none either.
uint32_t gClosingId;
int gIoctlWhileClosing = -1, gCloseWhileClosing = -1;
std::thread gOther;
void callWhileClosing() {
    gWhileClosing = nullptr;
    const uint32_t waits = iris_media_stats[15];
    gOther = std::thread([] {
        uint32_t f[52] = {StreamonOutput};
        gIoctlWhileClosing = iris_media_ioctl(IrisMediaDecoder, gClosingId, GFmt, f, sizeof f, sizeof f);
        gCloseWhileClosing = iris_media_close(IrisMediaDecoder, gClosingId);
    });
    // The first close goes on once the second waits for it, or after 2 s.
    for (unsigned ms = 0; ms < 2000 && iris_media_stats[15] == waits; ++ms) std::this_thread::sleep_for(std::chrono::milliseconds(1));
}
void callsWhileClosing() {
    Decoder d;
    d.open(0x30395056, 1920, 1080);
    gClosingId = d.id;
    gWhileClosing = callWhileClosing;
    const uint32_t waits = iris_media_stats[15];
    d.close();
    gOther.join();
    assert(!gWhileClosing && gIoctlWhileClosing == 2 /* ENOENT */ && gCloseWhileClosing == 2 && iris_media_stats[15] > waits);
}

// The firmware does not answer the STOP of the picture side in a change of the stream: STREAMOFF still succeeds, the session fails, and
// REQBUFS is refused, so the client's buffers stay mapped until the session is closed. VtHost.cpp (changeCapture) goes by REQBUFS's
// answer: it keeps its own buffers and surfaces then and lets them go after the close.
void stopWithoutAnswer() {
    Decoder d;
    d.open(0x30395056, 1920, 1080);
    settings(1920, 1080);
    expectEvent(SourceChange);
    d.capture(1920, 1088, 1920, 1080);
    assert(gMapped == 6);
    settings(1280, 720);
    expectEvent(SourceChange);
    gSilent = true;
    uint32_t none = 0;
    assert(d.call(Streamoff, StreamonCapture) == 0);
    assert(d.request(StreamonCapture, none) && gMapped == 6);
    gSilent = false;
    d.close();
    assert(!gMapped);
}

// The client's buffers go with the VPU powered: the close holds a get of the core around them.
void closePowered() {
    Decoder d;
    d.open(0x30395056, 1920, 1080);
    settings(1920, 1080);
    expectEvent(SourceChange);
    d.capture(1920, 1088, 1920, 1080);
    gCheckRelease = true;
    gUnpoweredRelease = false;
    d.close();
    gCheckRelease = false;
    assert(!gUnpoweredRelease && !gPowered);
}

// A picture the firmware says has `bytes`, from `offset` on. What the client is told of it is V4L2's rule, whatever the firmware says (Linux,
// videobuf2-core.h, vb2_set_plane_payload): never more than the buffer's length. A decoded picture is handed over with just that much: with none
// VtHost.cpp would neither show nor drop it. A coded one, of which the client reads as much as it is told, is an error besides (our own choice). The
// device goes on with the next picture; what VtHost.cpp makes of the error is not looked at here.
Event says(uint32_t bytes, uint32_t offset, uint32_t flags = 0) {
    IOLockLock(&gLock);
    giveBack(bytes, 1, flags, offset);
    IOLockUnlock(&gLock);
    return next();
}
template <class Queue> void neverMoreThanTheBuffer(uint32_t length, bool coded, Queue queueAgain) {
    const struct { uint32_t bytes, offset; bool fits; } said[] = {
        {1, 0, true}, {length, 0, true}, {length - 4096, 4096, true}, {1, length - 1, true},
        {length + 1, 0, false}, {length - 4095, 4096, false}, {1, length, false}, {1, length + 1, false},
        {0xffffffff, 0, false}, {0xffffffff, 1, false}, {1, 0xffffffff, false}};
    for (const auto &c : said) {
        const uint32_t beyond = iris_media_stats[16], errors = iris_media_stats[12];
        const Event e = says(c.bytes, c.offset);
        assert(e.kind == 1 && e.type == StreamonCapture && e.timestamp == 1 && !(e.flags & Last));
        assert(e.bytes == (c.fits ? c.bytes : length));
        assert(bool(e.flags & Error) == (coded && !c.fits));
        assert(iris_media_stats[16] == beyond + !c.fits && iris_media_stats[12] == errors + (coded && !c.fits));
        queueAgain(e.index);
    }
    // Nothing in it, only the mark of the last one: no error, wherever that nothing begins.
    const Event e = says(0, length + 1, HFI_BUF_FW_FLAG_LAST);
    assert(!e.bytes && (e.flags & Last) && !(e.flags & Error));
}
void longerThanTheBuffer() {
    Decoder d;
    d.open(0x30395056, 1920, 1080);
    settings(1920, 1080);
    expectEvent(SourceChange);
    d.capture(1920, 1088, 1920, 1080);
    neverMoreThanTheBuffer(d.length, false, [&d](uint32_t index) { assert(!d.queue(index)); });
    d.close();

    // The encoder as VtHost.cpp's openEncoder sets it up.
    uint32_t id = 0;
    gCoded.clear();
    assert(!iris_media_open(IrisMediaEncoder, &id));
    { std::lock_guard<std::mutex> hold(gEventLock); gOpen = id; }
    const auto call = [&id](uint32_t code, void *payload, uint32_t size) { return iris_media_ioctl(IrisMediaEncoder, id, code, payload, size, size); };
    uint32_t coded[52] = {StreamonCapture, 0, 1920, 1080, 0x43564548 /* HEVC */}, raw[52] = {StreamonOutput, 0, 1920, 1080, 0x3231564e /* NV12 */};
    assert(!call(SFmt, coded, sizeof coded) && !call(SFmt, raw, sizeof raw));
    for (const uint32_t type : {StreamonOutput, StreamonCapture}) {
        uint32_t r[5] = {4, type, 2 /* USERPTR */, 0, 0}, t = type;
        assert(!call(Reqbufs, r, sizeof r) && r[0] == 4 && !call(Streamon, &t, 4));
    }
    Buffer b = {};
    b.type = StreamonCapture;
    assert(!call(Querybuf, &b, sizeof b) && b.length >= 65536);
    b.words[13] = 2;
    IOMemoryDescriptor memory(b.length);
    const auto queue = [&](uint32_t index) { b.index = index; assert(!iris_media_qbuf(IrisMediaEncoder, id, &b, &memory)); };
    for (uint32_t i = 0; i < 4; ++i) queue(i);
    assert(gCoded.size() == 4 && gCoded[0].buffer_size == b.length);
    neverMoreThanTheBuffer(b.length, true, queue);
    { std::lock_guard<std::mutex> hold(gEventLock); assert(gEvents.empty()); gOpen = 0; }
    assert(!iris_media_close(IrisMediaEncoder, id));
    gCoded.clear();
}

// A constant rate that moves while the encoder runs takes its peak with it, up and down; one the client has set is kept while it is above the rate.
void constantRatePeak() {
    enum : uint32_t { SCtrl = 28, BitrateMode = 0x9909ce, Bitrate = 0x9909cf, BitratePeak = 0x9909d0 };
    for (const uint32_t own : {0u, 6000000u}) {
        uint32_t id = 0;
        assert(!iris_media_open(IrisMediaEncoder, &id));
        const auto call = [&id](uint32_t code, void *payload, uint32_t size) { return iris_media_ioctl(IrisMediaEncoder, id, code, payload, size, size); };
        const auto set = [&call](uint32_t control, uint32_t value) { uint32_t c[2] = {control, value}; assert(!call(SCtrl, c, sizeof c)); };
        uint32_t coded[52] = {StreamonCapture, 0, 1280, 720, 0x34363248 /* H264 */}, raw[52] = {StreamonOutput, 0, 1280, 720, 0x3231564e /* NV12 */};
        assert(!call(SFmt, coded, sizeof coded) && !call(SFmt, raw, sizeof raw));
        set(BitrateMode, 1);
        set(Bitrate, 4000000);
        if (own) set(BitratePeak, own);
        for (const uint32_t type : {StreamonOutput, StreamonCapture}) {
            uint32_t r[5] = {4, type, 2, 0, 0}, t = type;
            assert(!call(Reqbufs, r, sizeof r) && !call(Streamon, &t, 4));
        }
        for (const uint32_t rate : {8000000u, 2000000u}) {
            gBitRates.clear();
            set(Bitrate, rate);
            assert(gBitRates.size() == 2 && gBitRates[0].type == HFI_PROP_TOTAL_BITRATE && gBitRates[0].value == rate);
            assert(gBitRates[1].type == HFI_PROP_TOTAL_PEAK_BITRATE && gBitRates[1].value == (own > rate ? own : rate));
        }
        assert(!iris_media_close(IrisMediaEncoder, id));
    }
}

// A full ring drops notes and fails the session; the client still hears of the failure once there is room.
void ringFull() {
    Decoder d;
    d.open(0x30395056, 1920, 1080);
    std::unique_lock<std::mutex> hold(gEventLock);   // the event thread stops in the sink with the first note
    for (unsigned i = 0; i < 300; ++i) settings(1920, 1080);
    hold.unlock();
    unsigned changes = 0;
    for (Event e = next(); e.kind != 0; e = next()) { assert(e.kind == 2 && e.type == SourceChange); ++changes; }
    assert(changes < 300);   // some were dropped (the ring holds 256, and notes of other sessions take room too), then the error
    d.close();
}
}  // namespace

int main() {
    streamSize();
    gCore.num_vpp_pipe = 1;
    for (const unsigned device : {unsigned(IrisMediaDecoder), unsigned(IrisMediaEncoder)}) iris_media_set_sink(device, sink, nullptr);
    change(0x30395056 /* VP90 */, 1920, 1080, 1920, 1088, 854, 480, 856, 896, 480);
    change(0x30395056, 854, 480, 896, 480, 1920, 1080, 1920, 1920, 1088);
    change(0x31305641 /* AV01 */, 1920, 1080, 1920, 1088, 854, 480, 856, 896, 480);
    drainAcross();
    drainAndGoOn();
    encoderDrainsAndGoesOn();
    lastWithoutBuffer();
    busyTime();
    callsWhileClosing();
    stopWithoutAnswer();
    closePowered();
    longerThanTheBuffer();
    constantRatePeak();
    ringFull();
    puts("iris_media_host_test: PASS");
}
