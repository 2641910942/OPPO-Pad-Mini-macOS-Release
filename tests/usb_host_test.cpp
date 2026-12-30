// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real-source Gate C host unit test for Opd2515UsbProto.h (A1.1–A1.3 USB-C / UCSI 2.1 /
// AltMode / SMMU CB2 / HostGate / Own-Bus / Repeater contract).
// Compiled on macOS with: -std=c++17 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined
#include "Opd2515UsbProto.h"

#include <initializer_list>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace opd2515_usb;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
            std::exit(1);                                                                \
        }                                                                                \
    } while (0)

static void testRepeaterTables() {
    static_assert(sizeof(kRptrDeviceTune) / sizeof(RegPair8) == kRptrTuneCount, "dev count");
    static_assert(sizeof(kRptrHostTune) / sizeof(RegPair8) == kRptrTuneCount, "host count");
    // Verify <reg, val> conversion from live.dts `<val reg>` (confirmed by dmesg `write 0x0f to 0x51`).
    CHECK(kRptrDeviceTune[0].reg == 0x51u && kRptrDeviceTune[0].val == 0x0fu);
    CHECK(kRptrDeviceTune[5].reg == 0x57u && kRptrDeviceTune[5].val == 0x06u);
    CHECK(kRptrHostTune[0].reg == 0x51u && kRptrHostTune[0].val == 0x05u);
    CHECK(kRptrHostTune[1].reg == 0x52u && kRptrHostTune[1].val == 0x01u);
    CHECK(kRptrHostTune[5].reg == 0x57u && kRptrHostTune[5].val == 0x02u);
}

static void testUcsiWireAndStockVectors() {
    uint8_t buf[kPmicGlinkMaxMsg];
    CHECK(kUcsiV2MsgBytes <= kPmicGlinkMaxMsg);

    // 1. Read request: exact 12 B header.
    const uint32_t rlen = buildUcsiReadReq(buf);
    CHECK(rlen == 12u);
    CHECK(getLe32(buf + 0) == 0x800bu);
    CHECK(getLe32(buf + 4) == 1u);
    CHECK(getLe32(buf + 8) == 0x11u);

    // 2. Write request: v1 = 64 B, v2 = 544 B, CONTROL at wire +0x14.
    const uint32_t w1 = buildUcsiWriteReq(buf, kUcsiV1BufBytes, kUcsiCmdGetConnStat);
    CHECK(w1 == 64u);
    CHECK(getLe32(buf + 0) == 0x800bu && getLe32(buf + 4) == 1u && getLe32(buf + 8) == 0x12u);
    CHECK(getLe32(buf + 0x14) == 0x00010012u && getLe32(buf + 0x18) == 0u);

    const uint32_t w2 = buildUcsiWriteReq(buf, kUcsiV2BufBytes, kUcsiCmdNotifAll);
    CHECK(w2 == 544u);
    CHECK(getLe32(buf + 0x14) == 0xdbe70005u);
    CHECK(buf[543] == 0u);

    // 3. Stock IPC:ucsi GET_CAPABILITY reply (capture/groundtruth/ipc/ipc_logs_all.txt).
    std::memset(buf, 0, sizeof(buf));
    putLe32(buf + 0, kOwnerUcsi);
    putLe32(buf + 4, kPmicGlinkTypeReq);
    putLe32(buf + 8, kUcsiOpRead);
    buf[12 + 0] = 0x10u; buf[12 + 1] = 0x02u; // UCSI 2.1.0
    putLe32(buf + 12 + kUcsiOffCci, kCciCmdComp | (16u << 8));
    const uint8_t capMsg[16] = {
        0x46, 0x40, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
        0x02, 0x00, 0x20, 0x01, 0x00, 0x03, 0x30, 0x01,
    };
    std::memcpy(buf + 12 + kUcsiOffMsgIn, capMsg, sizeof(capMsg));
    putLe32(buf + kUcsiWireRetCodeV2, 0u);

    UcsiReadReply rep = {};
    CHECK(parseUcsiReadReply(buf, kUcsiV2MsgBytes, &rep));
    CHECK(rep.valid && rep.version == 0x0210u && rep.bufBytes == 528u);
    CHECK(cciDataLength(rep.cci) == 16u);
    CHECK((rep.msgIn[1] & 0x7fu) == 1u);
    CHECK((rep.msgIn[3] & 0xffffu) == 0x0300u);        // bcdUSBPD 3.0
    CHECK(((rep.msgIn[3] >> 16) & 0xffffu) == 0x0130u); // bcdTypeC 1.3

    // Non-zero ret_code at +0x21c marks reply invalid.
    putLe32(buf + kUcsiWireRetCodeV2, 5u);
    CHECK(parseUcsiReadReply(buf, kUcsiV2MsgBytes, &rep));
    CHECK(!rep.valid && rep.retCode == 5u);

    // 4. Stock IPC:ucsi GET_CONNECTOR_STATUS (settled USB Device/Sink 1.5A: `00 00 2c 20`).
    const uint8_t stBytes[8] = { 0x00, 0x00, 0x2c, 0x20, 0x00, 0x00, 0x00, 0x00 };
    const UcsiConnectorStatus cs = decodeConnectorStatus(getLe32(stBytes), getLe32(stBytes + 4));
    CHECK(cs.connected);
    CHECK(!cs.powerSource);
    CHECK(cs.opMode == kOpModeTypeC15A);
    CHECK(cs.partnerUsb);
    CHECK(!cs.partnerAltMode);
    CHECK(cs.partnerType == kPartnerDfp);
    CHECK(!cs.connectChange);
}

static uint32_t makeReadResp(uint8_t out[kPmicGlinkMaxMsg], uint32_t cci,
                             uint32_t w0 = 0u, uint32_t w1 = 0u, uint32_t w3 = 0u) {
    std::memset(out, 0, kUcsiV2MsgBytes);
    putLe32(out + 0, kOwnerUcsi);
    putLe32(out + 4, kPmicGlinkTypeReq);
    putLe32(out + 8, kUcsiOpRead);
    out[12 + 0] = 0x10u; out[12 + 1] = 0x02u;
    putLe32(out + 12 + kUcsiOffCci, cci);
    putLe32(out + 12 + kUcsiOffMsgIn + 0, w0);
    putLe32(out + 12 + kUcsiOffMsgIn + 4, w1);
    putLe32(out + 12 + kUcsiOffMsgIn + 12, w3);
    return kUcsiV2MsgBytes;
}

static void testTruncatedUnplug(const UcsiSm &connected, const uint8_t *unplug) {
    uint8_t tx[kPmicGlinkMaxMsg];
    auto open = [](const UcsiSm &s) {
        return hostGateOpen(s.statusValid, s.conn.connected, s.conn.partnerType, s.conn.powerSource, true);
    };
    CHECK(connected.state == kUcsiAskStatus && !connected.polling && open(connected));
    // Even the first write/read can go unanswered. Do not depend on a
    // malformed response to start the deadline, or let one restart it.
    CHECK(ucsiNeedsTick(connected));
    UcsiSm silent = connected;
    uint32_t elapsed = 0, reads = 0;
    for (const uint32_t delay : {20u, 40u, 80u, 160u, 250u, 250u, 250u, 250u}) {
        CHECK(ucsiPollDelayMs(silent) == delay);
        elapsed += delay;
        CHECK(ucsiTick(&silent, tx) == 12u && ucsiNeedsTick(silent));
        if (elapsed <= 1200u) ++reads;
    }
    CHECK(reads == 7u && reads < 24u && elapsed == 1300u);
    while (ucsiNeedsTick(silent)) {
        elapsed += ucsiPollDelayMs(silent);
        CHECK(elapsed <= 5250u);
        ucsiTick(&silent, tx);
    }
    CHECK(elapsed == 5050u && silent.polls == 23u && silent.state == kUcsiFailed && !open(silent));
    CHECK(!silent.statusValid && silent.generation == connected.generation + 1);
    // A full queue can reject the GET_CONNECTOR_STATUS command itself.
    // An old complete sample cannot stand in for an unsent command.
    UcsiSm refused = connected;
    const uint32_t n = ucsiIssue(&refused, kUcsiAskStatus, tx, kUcsiCmdGetConnStat);
    CHECK(n == 544u);
    ucsiSendRejected(refused, n);
    CHECK(ucsiPollDelayMs(refused) == 250u && refused.retryWrite);
    CHECK(ucsiReceive(&refused, unplug, 544u, tx) == 0u && open(refused));
    CHECK(ucsiTick(&refused, tx) == n && getLe32(tx + 8) == kUcsiOpWrite);
    CHECK(getLe32(tx + 0x14) == kUcsiCmdGetConnStat && refused.polls == 1u);
    CHECK(ucsiTick(&refused, tx) == 12u && getLe32(tx + 8) == kUcsiOpRead);
    ucsiSendRejected(refused, 12u);
    CHECK(ucsiPollDelayMs(refused) == 250u && !refused.retryWrite);
    CHECK(ucsiTick(&refused, tx) == 12u && refused.polls == 3u);
    CHECK(ucsiReceive(&refused, unplug, 544u, tx) == 544u && !open(refused));
    UcsiSm pending = connected;
    CHECK(ucsiReceive(&pending, unplug, 543u, tx) == 0u); // final byte of V2 ret_code missing
    CHECK(pending.state == kUcsiAskStatus && pending.polling);
    CHECK(pending.errors == connected.errors + 1);

    UcsiSm recovered = pending;
    CHECK(ucsiTick(&recovered, tx) == 12u && getLe32(tx + 8) == kUcsiOpRead);
    CHECK(ucsiReceive(&recovered, unplug, 544u, tx) == 544u);
    CHECK(recovered.state == kUcsiAckStatus && !recovered.polling);
    CHECK(recovered.statusValid && !recovered.conn.connected && !open(recovered));
    CHECK(ucsiTick(&recovered, tx) == 0u); // previously armed timer is harmless

    uint8_t bad[kPmicGlinkMaxMsg];
    for (uint32_t length = 0; length < 18u; ++length) {
        UcsiSm s = connected;
        makeReadResp(bad, kCciCmdComp | (length << 8));
        UcsiReadReply r{};
        CHECK(parseUcsiReadReply(bad, kUcsiV2MsgBytes, &r));
        CHECK(!completeConnectorSample(s.version, r));
        CHECK(ucsiReceive(&s, bad, 544u, tx) == 0u && s.polling);
        CHECK(s.state == kUcsiAskStatus && s.generation == connected.generation);
    }
    for (const uint32_t failure : {kCciError, kCciNotSupported, kCciCancelComp}) {
        // A failed read is acknowledged and repeated with the partner kept.
        UcsiSm failed = connected;
        uint8_t ack[kPmicGlinkMaxMsg];
        makeReadResp(ack, kCciAckComp);
        makeReadResp(bad, failure);
        for (uint32_t i = 0; i < 2u; ++i) {
            CHECK(ucsiReceive(&failed, bad, 544u, tx) == 544u && failed.state == kUcsiAckStatus);
            CHECK(getLe32(tx + 0x14) == static_cast<uint32_t>(kUcsiCmdAckCommand));
            CHECK(open(failed) && failed.generation == connected.generation);
            // The kept partner still expires if the acknowledgement goes unanswered.
            UcsiSm mute = failed;
            uint32_t ms = 0;
            while (ucsiNeedsTick(mute)) {
                ms += ucsiPollDelayMs(mute);
                CHECK(ms <= 5250u);
                ucsiTick(&mute, tx);
            }
            CHECK(ms == 5050u && mute.state == kUcsiFailed && !open(mute));
            CHECK(ucsiReceive(&failed, ack, 544u, tx) == 544u && failed.state == kUcsiAskStatus);
            CHECK(getLe32(tx + 0x14) == static_cast<uint32_t>(kUcsiCmdGetConnStat));
        }
        // A good reread carries on and gives the next read a full budget.
        UcsiSm good = failed;
        CHECK(ucsiReceive(&good, unplug, 544u, tx) == 544u && good.statusValid && !good.conn.connected);
        CHECK(good.statusRetries == 0u && !good.statusRetry);
        CHECK(ucsiReceive(&good, ack, 544u, tx) == 544u && good.state == kUcsiAckChange);
        // The third failure in a row drops the partner and ends the sequence.
        CHECK(ucsiReceive(&failed, bad, 544u, tx) == 544u && failed.state == kUcsiAckStatus);
        CHECK(!open(failed) && !failed.statusValid && !failed.conn.connected);
        CHECK(failed.generation == connected.generation + 1u && failed.errors == connected.errors + 3u);
        CHECK(ucsiReceive(&failed, ack, 544u, tx) == 544u && failed.state == kUcsiAckChange);
        CHECK(ucsiReceive(&failed, ack, 544u, tx) == 0u && failed.state == kUcsiReady);
        CHECK(!ucsiNeedsTick(failed));
    }
    {
        // The rereads share one deadline from the first failure, however the silence is split.
        UcsiSm s = connected;
        uint8_t ack[kPmicGlinkMaxMsg];
        makeReadResp(ack, kCciAckComp);
        makeReadResp(bad, kCciError);
        uint32_t ms = 0;
        auto quiet = [&](uint32_t ticks) {
            for (uint32_t i = 0; i < ticks; ++i) {
                CHECK(ucsiNeedsTick(s));
                ms += ucsiPollDelayMs(s);
                CHECK(ucsiTick(&s, tx) == 12u);
            }
        };
        CHECK(ucsiReceive(&s, bad, 544u, tx) == 544u && s.state == kUcsiAckStatus);
        quiet(6);
        CHECK(ucsiReceive(&s, ack, 544u, tx) == 544u && s.state == kUcsiAskStatus);
        quiet(6);
        CHECK(ucsiReceive(&s, bad, 544u, tx) == 544u && s.state == kUcsiAckStatus && open(s));
        quiet(6);
        CHECK(ucsiReceive(&s, ack, 544u, tx) == 544u && s.state == kUcsiAskStatus && open(s));
        while (s.state != kUcsiFailed) {
            ms += ucsiPollDelayMs(s);
            CHECK(ms <= 5250u);
            ucsiTick(&s, tx);
        }
        CHECK(ms == 5050u && !open(s) && s.generation == connected.generation + 1u);
    }

    for (bool silence : {false, true}) {
        UcsiSm s = pending;
        for (uint32_t i = 0; i < kUcsiStatusMaxPolls; ++i) {
            CHECK(ucsiTick(&s, tx) == 12u && getLe32(tx + 8) == kUcsiOpRead);
            if (!silence) CHECK(ucsiReceive(&s, unplug, 543u, tx) == 0u);
            CHECK(s.polling && s.state == kUcsiAskStatus);
        }
        CHECK(ucsiTick(&s, tx) == 0u && s.state == kUcsiFailed && !s.polling);
        CHECK(!s.statusValid && !s.conn.connected && !s.conn.powerSource);
        CHECK(s.conn.partnerType == kPartnerNone && !s.conn.rawStatus && !s.conn.rdo);
        CHECK(s.generation == connected.generation + 1 && !open(s));
        CHECK(!autoPoweredDockHostOpen(true, s.statusValid, s.conn.connected, s.conn.partnerType,
                                        s.conn.powerSource, false, true));
        HostGate gate{};
        CHECK(hostGateStep(&gate, open(s), s.conn.connected, s.generation, true, 1000, 1000) == -1);
        CHECK(ucsiTick(&s, tx) == 0u);
    }
}

constexpr uint32_t kSm8845pStatusCci = 0x80001200u; // SOCCP GET_CONNECTOR_STATUS, 18 B
constexpr uint32_t kFullStatusCci = kCciCmdComp | (19u << 8);

static void testFailedRestart(const UcsiSm &connected, const uint8_t *notif) {
    uint8_t tx[kPmicGlinkMaxMsg], rx[kPmicGlinkMaxMsg];
    // Runs the timer with the firmware silent and returns the time until the session fails.
    auto silentUntilFailed = [&tx](UcsiSm *s) {
        uint32_t ms = 0;
        while (s->state != kUcsiFailed) {
            CHECK(ucsiNeedsTick(*s));
            ms += ucsiPollDelayMs(*s);
            CHECK(ms <= 6000u);
            ucsiTick(s, tx);
        }
        return ms;
    };
    auto reply = [&](UcsiSm *s, uint32_t cci) {
        makeReadResp(rx, cci);
        return ucsiReceive(s, rx, 544u, tx);
    };
    const uint32_t initCci[] = {kCciResetComp, kCciCmdComp, kCciResetComp, kCciCmdComp, kCciAckComp, kCciCmdComp,
                                kCciAckComp};
    auto readStatus = [&](UcsiSm *s) {
        makeReadResp(rx, kFullStatusCci, (static_cast<uint32_t>(kPartnerUfp) << 29) | (1u << 19));
        CHECK(ucsiReceive(s, rx, 544u, tx) == 544u && s->statusValid && s->conn.connected);
        for (uint32_t i = 0; i < 3u && s->state != kUcsiReady; ++i) reply(s, kCciAckComp);
        CHECK(s->state == kUcsiReady && !ucsiNeedsTick(*s));
    };
    // A notification and a connector change answer start a status read in Ready.
    auto askStatus = [&](UcsiSm *s) {
        CHECK(ucsiReceive(s, notif, 24u, tx) == 12u);
        CHECK(reply(s, 1u << 1) == 544u && s->state == kUcsiAskStatus);
    };

    // Expire with a rejected write outstanding.
    UcsiSm s = connected;
    for (uint32_t i = 0; i < kUcsiStatusMaxPolls; ++i) CHECK(ucsiTick(&s, tx) == 12u);
    ucsiSendRejected(s, 544u);
    CHECK(ucsiTick(&s, tx) == 0u && s.state == kUcsiFailed && !s.retryWrite && !ucsiNeedsTick(s));
    const uint32_t gen = s.generation;

    // Only a well-formed notification restarts; a late reply does not.
    makeReadResp(rx, kFullStatusCci);
    CHECK(ucsiReceive(&s, rx, 544u, tx) == 0u && !ucsiNeedsTick(s));
    CHECK(ucsiReceive(&s, notif, 12u, tx) == 0u && !ucsiNeedsTick(s));
    for (uint32_t i = 0; i < 3u; ++i) {
        // Repeated notifications share one delayed restart.
        CHECK(ucsiReceive(&s, notif, 24u, tx) == 0u && s.state == kUcsiFailed);
        CHECK(ucsiNeedsTick(s) && ucsiPollDelayMs(s) == 1000u);
    }

    // A restart against silent firmware fails again after 20 quiet ticks and backs off up to 32 s with
    // no further notification. Every wait is spent in kUcsiFailed, where pmic-glink UP and OTG/VBUS
    // operations still start a new session.
    for (const uint32_t next : {2000u, 4000u, 8000u, 16000u, 32000u}) {
        CHECK(ucsiTick(&s, tx) == 12u && getLe32(tx + 8) == kUcsiOpRead);
        CHECK(s.state == kUcsiFirstRead && s.generation == gen && s.restarts != 0u);
        CHECK(ucsiNeedsTick(s) && ucsiPollDelayMs(s) == 250u);
        CHECK(silentUntilFailed(&s) == 5000u);
        CHECK(s.state == kUcsiFailed && s.restartPending && ucsiPollDelayMs(s) == next);
        CHECK(ucsiReceive(&s, notif, 24u, tx) == 0u && ucsiPollDelayMs(s) == next);
    }
    // The restart after the 32 s step fails too; from here only a notification starts one.
    CHECK(ucsiTick(&s, tx) == 12u && silentUntilFailed(&s) == 5000u);
    CHECK(s.state == kUcsiFailed && !s.restartPending && !ucsiNeedsTick(s));
    CHECK(ucsiReceive(&s, notif, 24u, tx) == 0u && ucsiPollDelayMs(s) == 32000u);
    CHECK(ucsiTick(&s, tx) == 12u && silentUntilFailed(&s) == 5000u && !ucsiNeedsTick(s));

    // Progress through the init does not renew the 20 quiet ticks.
    CHECK(ucsiReceive(&s, notif, 24u, tx) == 0u && ucsiTick(&s, tx) == 12u);
    uint32_t ms = 0;
    for (uint32_t i = 0; i < 3u; ++i) {
        ms += ucsiPollDelayMs(s);
        CHECK(ucsiTick(&s, tx) == 12u);
        CHECK(reply(&s, initCci[i]) == 544u);
    }
    CHECK(s.state == kUcsiEnabling);
    CHECK(ms + silentUntilFailed(&s) == 5000u);

    // A restart that reaches a valid status keeps the backoff until the status has held for 5 s.
    CHECK(ucsiReceive(&s, notif, 24u, tx) == 0u && ucsiTick(&s, tx) == 12u);
    for (const uint32_t cci : initCci) CHECK(reply(&s, cci) == 544u);
    CHECK(s.state == kUcsiAskStatus);
    readStatus(&s);
    const uint8_t top = kUcsiRestartMaxShift + 1u;
    CHECK(s.generation == gen + 1u && s.restarts == top && !s.restartPending);
    ucsiTrackStable(&s, 1000u);
    {
        // Losing it within 5 s keeps the backoff where it was.
        UcsiSm flap = s;
        ucsiTrackStable(&flap, 5999u);
        askStatus(&flap);
        ucsiTrackStable(&flap, 7000u);
        CHECK(flap.restarts == top);
        CHECK(silentUntilFailed(&flap) == 5050u && !flap.restartPending);
        CHECK(ucsiReceive(&flap, notif, 24u, tx) == 0u && ucsiPollDelayMs(flap) == 32000u);
    }
    // A time read before an earlier one is ignored instead of wrapping around.
    ucsiTrackStable(&s, 995u);
    CHECK(s.restarts == top && s.validSinceMs == 1000u);
    ucsiTrackStable(&s, 5999u);
    CHECK(s.restarts == top);
    ucsiTrackStable(&s, 6000u);
    CHECK(s.restarts == 0u);

    // A later timeout of a settled session waits for a notification and restarts after 1 s.
    askStatus(&s);
    CHECK(silentUntilFailed(&s) == 5050u && !s.restartPending && !ucsiNeedsTick(s));
    ucsiTrackStable(&s, 7000u);
    CHECK(s.validSinceMs == 0u);
    CHECK(ucsiReceive(&s, notif, 24u, tx) == 0u && ucsiPollDelayMs(s) == 1000u);
}

static void testInitDeadline() {
    uint8_t tx[kPmicGlinkMaxMsg], rx[kPmicGlinkMaxMsg];
    auto silentUntilFailed = [&tx](UcsiSm *s) {
        uint32_t ms = 0;
        while (s->state != kUcsiFailed) {
            CHECK(ucsiNeedsTick(*s));
            ms += ucsiPollDelayMs(*s);
            CHECK(ms <= 6000u);
            CHECK(ucsiTick(s, tx) == (s->state == kUcsiFailed ? 0u : 12u));
        }
        return ms;
    };
    // A session started from onWork (boot, pmic-glink UP, OTG/VBUS) is bounded the same way. The
    // firmware notifies only after an init has enabled notifications, so a failed init restarts by
    // itself after 1/2/4/8/16/32 s, and the one after the 32 s step waits for a notification.
    UcsiSm s = {};
    CHECK(ucsiStart(&s, tx) == 12u && s.restarts == 0u);
    CHECK(ucsiNeedsTick(s) && ucsiPollDelayMs(s) == 250u);
    CHECK(silentUntilFailed(&s) == 5000u);
    for (const uint32_t delay : {1000u, 2000u, 4000u, 8000u, 16000u, 32000u}) {
        CHECK(s.state == kUcsiFailed && s.restartPending && ucsiPollDelayMs(s) == delay);
        CHECK(ucsiTick(&s, tx) == 12u && s.state == kUcsiFirstRead);
        CHECK(silentUntilFailed(&s) == 5000u);
    }
    CHECK(!s.restartPending && !ucsiNeedsTick(s));

    // Rejected sends share the same bound with silence.
    UcsiSm r = {};
    uint32_t n = ucsiStart(&r, tx);
    uint32_t ms = 0;
    while (r.state != kUcsiFailed) {
        if (n) ucsiSendRejected(r, n);
        CHECK(ucsiNeedsTick(r));
        ms += ucsiPollDelayMs(r);
        CHECK(ms <= 6000u);
        n = ucsiTick(&r, tx);
    }
    CHECK(ms == 5000u && r.restartPending && !r.retryWrite);
    {
        // Mixed with answers that move the init on, rejected writes still count against it.
        UcsiSm m = {};
        CHECK(ucsiStart(&m, tx) == 12u);
        ms = 0;
        for (uint32_t i = 0; i < 2u; ++i) {
            makeReadResp(rx, i == 0u ? kCciResetComp : kCciCmdComp);
            const uint32_t w = ucsiReceive(&m, rx, 544u, tx);
            CHECK(w == 544u);
            ucsiSendRejected(m, w);
            CHECK(ucsiPollDelayMs(m) == 250u);
            ms += ucsiPollDelayMs(m);
            CHECK(ucsiTick(&m, tx) == 544u && getLe32(tx + 8) == kUcsiOpWrite);
        }
        CHECK(m.state == kUcsiResetting && m.budgetPolls == 2u);
        while (m.state != kUcsiFailed) {
            ms += ucsiPollDelayMs(m);
            ucsiTick(&m, tx);
        }
        CHECK(ms == 5000u);
    }

    // An incomplete answer is reread every 20 ms within the step's own kUcsiMaxPolls, as before.
    UcsiSm b = {};
    CHECK(ucsiStart(&b, tx) == 12u);
    makeReadResp(rx, kCciResetComp);
    CHECK(ucsiReceive(&b, rx, 544u, tx) == 544u && b.state == kUcsiClearing);
    makeReadResp(rx, kCciCmdComp);
    CHECK(ucsiReceive(&b, rx, 544u, tx) == 544u && b.state == kUcsiResetting);
    makeReadResp(rx, kCciCmdComp); // reset not complete yet
    for (uint32_t i = 0; i < kUcsiMaxPolls; ++i) {
        CHECK(ucsiReceive(&b, rx, 544u, tx) == 0u && b.polling && b.state == kUcsiResetting);
        CHECK(ucsiPollDelayMs(b) == 20u && ucsiTick(&b, tx) == 12u);
    }
    CHECK(ucsiReceive(&b, rx, 544u, tx) == 0u && ucsiTick(&b, tx) == 0u && b.state == kUcsiFailed);
    CHECK(b.budgetPolls == 0u);
}

static void testUcsiStateMachine(uint32_t statusCci) {
    UcsiSm sm = {};
    uint8_t rx[kPmicGlinkMaxMsg];
    uint8_t tx[kPmicGlinkMaxMsg];

    CHECK(ucsiStart(&sm, tx) == 12u);
    CHECK(sm.state == kUcsiFirstRead);

    // First read: latched RESET_COMPLETE -> must send CLEAR_RESET first, upgraded to 544 B.
    makeReadResp(rx, kCciResetComp);
    CHECK(ucsiReceive(&sm, rx, kUcsiV2MsgBytes, tx) == 544u);
    CHECK(sm.state == kUcsiClearing && sm.version == 0x0210u && sm.bufBytes == 528u);
    CHECK(getLe32(tx + 0x14) == static_cast<uint32_t>(kUcsiCmdNotifClear));

    // Write ACK (16 B, rc=0) -> triggers READ_REQ.
    uint8_t wack[16] = {};
    putLe32(wack + 0, kOwnerUcsi); putLe32(wack + 4, 1u); putLe32(wack + 8, kUcsiOpWrite);
    CHECK(ucsiReceive(&sm, wack, 16u, tx) == 12u);

    // Clear done -> PPM_RESET.
    makeReadResp(rx, kCciCmdComp);
    CHECK(ucsiReceive(&sm, rx, kUcsiV2MsgBytes, tx) == 544u);
    CHECK(sm.state == kUcsiResetting && getLe32(tx + 0x14) == static_cast<uint32_t>(kUcsiCmdPpmReset));

    // Reset done -> SET_NOTIFICATION_ENABLE (all).
    makeReadResp(rx, kCciResetComp);
    CHECK(ucsiReceive(&sm, rx, kUcsiV2MsgBytes, tx) == 544u);
    CHECK(sm.state == kUcsiEnabling);

    // Enable done -> ACK_COMMAND -> GET_CAP -> ACK_COMMAND -> GET_STATUS -> ACK_COMMAND -> READY.
    makeReadResp(rx, kCciCmdComp);
    CHECK(ucsiReceive(&sm, rx, kUcsiV2MsgBytes, tx) == 544u && sm.state == kUcsiAckEnable);
    makeReadResp(rx, kCciAckComp);
    CHECK(ucsiReceive(&sm, rx, kUcsiV2MsgBytes, tx) == 544u && sm.state == kUcsiAskCap);
    makeReadResp(rx, kCciCmdComp, 0x4046u, 1u, 0x01300300u);
    CHECK(ucsiReceive(&sm, rx, kUcsiV2MsgBytes, tx) == 544u && sm.state == kUcsiAckCap);
    CHECK(sm.capNumConnectors == 1u && sm.bcdUsbPd == 0x0300u && sm.bcdTypeC == 0x0130u);
    makeReadResp(rx, kCciAckComp);
    CHECK(ucsiReceive(&sm, rx, kUcsiV2MsgBytes, tx) == 544u && sm.state == kUcsiAskStatus);

    // Report UFP + connected + PD sink (PD passthrough dock!).
    const uint32_t dockStatus = (static_cast<uint32_t>(kPartnerUfp) << 29) | (1u << 21) | (1u << 19) |
                                (static_cast<uint32_t>(kOpModePd) << 16);
    makeReadResp(rx, statusCci, dockStatus, 0x1304b12cu);
    CHECK(ucsiReceive(&sm, rx, kUcsiV2MsgBytes, tx) == 544u && sm.state == kUcsiAckStatus);
    CHECK(sm.statusValid && sm.conn.connected && sm.conn.partnerType == kPartnerUfp && !sm.conn.powerSource);
    CHECK(sm.conn.opMode == kOpModePd && sm.generation == 1u);

    makeReadResp(rx, kCciAckComp);
    CHECK(ucsiReceive(&sm, rx, kUcsiV2MsgBytes, tx) == 0u && sm.state == kUcsiReady);

    // Async NOTIFY (24 B) triggers READ_REQ, connector change 1 re-reads status and ACKs change.
    uint8_t notif[24] = {};
    putLe32(notif + 0, kOwnerUcsi); putLe32(notif + 4, 2u); putLe32(notif + 8, kUcsiOpNotify);
    putLe32(notif + 12, (1u << 1));
    CHECK(ucsiReceive(&sm, notif, 24u, tx) == 12u);
    makeReadResp(rx, (1u << 1));
    CHECK(ucsiReceive(&sm, rx, kUcsiV2MsgBytes, tx) == 544u && sm.state == kUcsiAskStatus);
    makeReadResp(rx, statusCci, 0u, 0u); // unplugged
    testTruncatedUnplug(sm, rx);
    testFailedRestart(sm, notif);
    UcsiReadReply r{};
    CHECK(parseUcsiReadReply(rx, kUcsiV2MsgBytes, &r));
    CHECK(completeConnectorSample(sm.version, r));
    CHECK(ucsiReceive(&sm, rx, kUcsiV2MsgBytes, tx) == 544u && sm.state == kUcsiAckStatus);
    CHECK(!sm.conn.connected && sm.generation == 2u);
    makeReadResp(rx, kCciAckComp);
    CHECK(ucsiReceive(&sm, rx, kUcsiV2MsgBytes, tx) == 544u && sm.state == kUcsiAckChange);
    makeReadResp(rx, kCciAckComp);
    CHECK(ucsiReceive(&sm, rx, kUcsiV2MsgBytes, tx) == 0u && sm.state == kUcsiReady && sm.changes == 1u);
    CHECK(sm.errors == 0u);

    // Timeout guard.
    CHECK(ucsiStart(&sm, tx) == 12u);
    sm.polling = true;
    for (uint32_t i = 0; i < kUcsiMaxPolls; ++i) {
        CHECK(ucsiPollDelayMs(sm) == 20u);
        CHECK(ucsiTick(&sm, tx) == 12u);
        sm.polling = true;
    }
    CHECK(ucsiTick(&sm, tx) == 0u && sm.state == kUcsiFailed);
}

static void testAltmode() {
    uint8_t tx[kAltmodeTxBytes];
    CHECK(buildAltmodePanEn(tx) == 24u);
    CHECK(getLe32(tx + 0) == 0x800cu && getLe32(tx + 4) == 1u && getLe32(tx + 8) == 0x15u);
    CHECK(getLe32(tx + 12) == 0x10u);

    CHECK(buildAltmodePanAck(tx, 0u) == 24u);
    CHECK(getLe32(tx + 12) == 0x11u && tx[16] == 0u);

    // Stock IPC:altmode packet (SVID 0xff00, port 0, payload `00 00 01 00 00 00 00 ff ...`).
    uint8_t rx[32] = {};
    putLe32(rx + 0, kOwnerAltmode);
    putLe32(rx + 4, kPmicGlinkTypeNotif);
    putLe32(rx + 8, 0xff000016u);
    rx[12 + 0] = 0x00u; rx[12 + 1] = 0x00u; rx[12 + 2] = 0x01u; rx[12 + 7] = 0xffu;
    AltmodeEvent ev = {};
    CHECK(parseAltmodeNotify(rx, 32u, &ev));
    CHECK(ev.svid == 0xff00u && ev.portIndex == 0u && ev.orientation == kOrientNormal);
    CHECK(ev.pin == 0u && ev.mode == kModeUsbOnly && !ev.hpdHigh);

    // DP AltMode: reversed plug, pin D (4) + HPD high -> 2-lane USB+DP.
    putLe32(rx + 8, 0xff010016u);
    rx[12 + 1] = 1u;              // REVERSE
    rx[12 + 8] = 0x40u | 4u;      // HPD high + pin D
    CHECK(parseAltmodeNotify(rx, 32u, &ev));
    CHECK(ev.svid == kSvidDisplayPort && ev.orientation == kOrientReverse);
    CHECK(ev.pin == 4u && ev.mode == kModeUsbDp && ev.hpdHigh && !ev.hpdIrq);
    CHECK(qmpTypecCtrlForOrient(ev.orientation) == kQmpTypecReverse);

    // Pin C (3) and E (5) -> 4-lane DP-only.
    rx[12 + 8] = 3u;
    CHECK(parseAltmodeNotify(rx, 32u, &ev) && ev.mode == kModeDpOnly);
    rx[12 + 8] = 5u;
    CHECK(parseAltmodeNotify(rx, 32u, &ev) && ev.mode == kModeDpOnly);

    // Invalid length or port rejected.
    CHECK(!parseAltmodeNotify(rx, 28u, &ev));
    rx[12 + 0] = 4u;
    CHECK(!parseAltmodeNotify(rx, 32u, &ev));
}

static void testHostGateAndInterlocks() {
    // DFP (PC) never opens host gate.
    CHECK(!hostGateOpen(true, true, kPartnerDfp, false, true));
    // UFP + PD sink (dock): blocked unless allowSinkHost=true.
    CHECK(!hostGateOpen(true, true, kPartnerUfp, false, false));
    CHECK(hostGateOpen(true, true, kPartnerUfp, false, true));
    // UFP + source (OTG): opens immediately.
    CHECK(hostGateOpen(true, true, kPartnerCableUfp, true, false));

    // Passive self-powered PD-IN / DP UFP dock auto-host (when manual 5V-boost OTG is OFF):
    // Mac DFP cable & wall chargers must NEVER open host.
    CHECK(!autoPoweredDockHostOpen(true, true, true, kPartnerDfp, false, true, false));
    CHECK(!autoPoweredDockHostOpen(true, true, true, kPartnerDfp, false, false, true));
    CHECK(!autoPoweredDockHostOpen(true, true, true, kPartnerNone, false, false, false));
    // Unpowered OTG (powerSource=true) without DP stays off until user enables OTG 5V boost.
    CHECK(!autoPoweredDockHostOpen(true, true, true, kPartnerUfp, true, false, false));
    // Self-powered PD-IN UFP dock (powerSource=false) opens automatically!
    CHECK(autoPoweredDockHostOpen(true, true, true, kPartnerUfp, false, false, false));
    CHECK(autoPoweredDockHostOpen(true, true, true, kPartnerCableUfp, false, false, true));
    // Blocked when live Mac cable, disconnected, or disabled.
    CHECK(!autoPoweredDockHostOpen(true, true, true, kPartnerUfp, false, true, true));
    CHECK(!autoPoweredDockHostOpen(true, true, false, kPartnerUfp, false, false, true));
    CHECK(!autoPoweredDockHostOpen(false, true, true, kPartnerUfp, false, false, true));

    HostGate g = {};
    CHECK(hostGateStep(&g, true, true, 1u, false, 1000u, 1000u) == 0);
    // Out-of-order / rolled-back timestamp (`nowMs < g.sinceMs`) MUST wait (0), never underflow into 1!
    CHECK(hostGateStep(&g, true, true, 1u, false, 997u, 1000u) == 0);
    CHECK(hostGateStep(&g, true, true, 1u, false, 1999u, 1000u) == 0);
    CHECK(hostGateStep(&g, true, true, 1u, false, 2000u, 1000u) == 1);

    // Failure latches for this generation until disconnect/new generation.
    hostGateMarkFailed(&g, 1u);
    CHECK(hostGateStep(&g, true, true, 1u, false, 5000u, 1000u) == 0);
    CHECK(hostGateStep(&g, false, false, 2u, false, 5100u, 1000u) == 0);
    CHECK(g.failedGenPlus1 == 0u);

    // Own-bus & FastChg interlock.
    CHECK(isOwnBus(true, true, true));
    CHECK(!isOwnBus(true, true, false));
    CHECK(fastChgBlockedByUsb(true, false));
    CHECK(fastChgBlockedByUsb(false, true));
    CHECK(!fastChgBlockedByUsb(false, false));
}

static void testSmmuPlanAndTable() {
    uint32_t smrs[8] = {};
    uint32_t s2crs[8] = {};
    // Exact UEFI handoff from out/boot60-adsp.log: SMR[2]=0x80000040 -> S2CR[2]=2 (CB2), SCTLR=0, CBAR=0x1f000.
    smrs[0] = 0x80000060u; s2crs[0] = 0u; // UFS CB0
    smrs[1] = 0x80000140u; s2crs[1] = 1u; // UEFI CB1
    smrs[2] = 0x80000040u; s2crs[2] = 2u; // USB CB2
    smrs[3] = 0x80020800u; s2crs[3] = 3u; // DPU CB3
    smrs[4] = 0x800000c0u; s2crs[4] = 4u; // UEFI CB4

    SmmuUsbPlan p = planUsbSmmuFromSnapshot(smrs, s2crs, 8u, 0u, 0x1f000u);
    CHECK(p.err == 0 && p.smrIdx == 2u && p.bank == 2u && p.how == 1u);

    // Duplicate SMR -> refused (-3).
    smrs[5] = 0x80000040u; s2crs[5] = 10u;
    CHECK(planUsbSmmuFromSnapshot(smrs, s2crs, 8u, 0u, 0x1f000u).err == -3);
    smrs[5] = 0u;

    // Reserved bank (CB0/CB3/CB78) -> refused (-5).
    s2crs[2] = 3u;
    CHECK(planUsbSmmuFromSnapshot(smrs, s2crs, 8u, 0u, 0x1f000u).err == -5);
    s2crs[2] = 2u;

    // Already translating (SCTLR.M=1) -> refused (-6).
    CHECK(planUsbSmmuFromSnapshot(smrs, s2crs, 8u, 1u, 0x1f000u).err == -6);

    // Shared bank -> refused (-8).
    smrs[6] = 0x80000099u; s2crs[6] = 2u;
    CHECK(planUsbSmmuFromSnapshot(smrs, s2crs, 8u, 0u, 0x1f000u).err == -8);

    // Bypass S2CR -> refused (-4).
    smrs[6] = 0u;
    s2crs[2] = (1u << 16);
    CHECK(planUsbSmmuFromSnapshot(smrs, s2crs, 8u, 0u, 0x1f000u).err == -4);

    // Identity L1 table covers 2..63 GiB (including OPD2515 high RAM 38..44 GiB).
    uint64_t l1[512];
    buildSmmuIdentityL1(l1);
    CHECK(l1[0] == 0u && l1[1] == 0u && l1[64] == 0u && l1[511] == 0u);
    CHECK((l1[2] >> 30) == 2ULL && (l1[2] & 0x7c3ULL) == 0x741ULL);
    CHECK((l1[40] >> 30) == 40ULL); // 0xA_0000_0000
}

static void testBatterySleepPoll() {
    // OPD2515 sends BAT_STATUS roughly every 12 s, even when unplugged.
    for (uint32_t code : {0x30u, 0x80u, 0x81u}) CHECK(routineBatteryNotification(code));
    for (uint32_t code : {0x00u, 0x32u, 0x50u, 0x51u, 0x53u, 0x82u, 0xffffffffu})
        CHECK(!routineBatteryNotification(code));

    CHECK(clampSleepPollMs(0u) == 0u);
    CHECK(clampSleepPollMs(1u) == 5000u);
    CHECK(clampSleepPollMs(4999u) == 5000u);
    CHECK(clampSleepPollMs(5000u) == 5000u);
    CHECK(clampSleepPollMs(5001u) == 5001u);
    CHECK(clampSleepPollMs(120000u) == 120000u);
    CHECK(clampSleepPollMs(120001u) == 120000u);
    CHECK(clampSleepPollMs(0xffffffffu) == 120000u);
    CHECK(effectiveBatteryRefreshMs(4999u, false, true, false) == 5000u);
    CHECK(effectiveBatteryRefreshMs(120001u, false, true, false) == 120000u);

    for (uint32_t ms : {0u, 5000u, 5001u, 30000u, 120000u}) {
        CHECK(effectiveBatteryRefreshMs(ms, false, true, false) == (ms ? ms : 5000u));
        CHECK(effectiveBatteryRefreshMs(ms, false, false, false) == 5000u);
        CHECK(effectiveBatteryRefreshMs(ms, true, true, false) == 5000u);
        CHECK(effectiveBatteryRefreshMs(ms, true, false, false) == 5000u);
        CHECK(effectiveBatteryRefreshMs(ms, false, true, true) == 2000u);
        CHECK(effectiveBatteryRefreshMs(ms, false, false, true) == 2000u);
        CHECK(effectiveBatteryRefreshMs(ms, true, true, true) == 2000u);
        CHECK(effectiveBatteryRefreshMs(ms, true, false, true) == 2000u);
    }

    // Neither a suppressed notification nor an unset timestamp moves the window.
    constexpr uint64_t start = 0x100000000ULL;
    CHECK(!batteryNotificationInWindow(5000u, start + 1u, start, start));
    CHECK(!batteryNotificationInWindow(2000u, start + 1u, start, start));
    CHECK(batteryNotificationInWindow(5001u, start + 5000u, start, 0u));
    CHECK(!batteryNotificationInWindow(5001u, start + 5001u, start, 0u));
    CHECK(!batteryNotificationInWindow(30000u, 1000u, 0u, 0u));
    CHECK(batteryNotificationInWindow(30000u, start + 12000u, start, 0u));
    CHECK(batteryNotificationInWindow(30000u, start + 24000u, start, 0u));
    CHECK(batteryNotificationInWindow(30000u, start + 29999u, 0u, start));
    CHECK(!batteryNotificationInWindow(30000u, start + 30000u, start, 0u));
    CHECK(batteryNotificationInWindow(30000u, start + 30001u, start, start + 30000u));
    CHECK(batteryNotificationInWindow(30000u, start + 30001u, start + 30000u, start));
    CHECK(!batteryNotificationInWindow(30000u, start + 60000u, start, start + 30000u));
    CHECK(batteryNotificationInWindow(120000u, start + 119999u, start, 0u));
    CHECK(!batteryNotificationInWindow(120000u, start + 120000u, start, 0u));
}

static void testOtgVbusPolicyAndPackets() {
    uint8_t pkt[kBattmgrSoccpPktBytes];
    CHECK(buildBattmgrSoccpGet(pkt, kSoccpPropCidStatus) == 24u);
    CHECK(getLe32(pkt + 0) == 0x800au && getLe32(pkt + 4) == 1u && getLe32(pkt + 8) == 0x301u);
    CHECK(getLe32(pkt + 12) == 0u && getLe32(pkt + 16) == 16u && getLe32(pkt + 20) == 0u);

    CHECK(buildBattmgrSoccpSet(pkt, kSoccpPropOtgVbusEnable, 1) == 24u);
    CHECK(getLe32(pkt + 8) == 0x300u && getLe32(pkt + 16) == 19u && getLe32(pkt + 20) == 1u);

    CHECK(clampOtgBoostMa(10u, 25) == 100u);
    CHECK(clampOtgBoostMa(500u, 25) == 500u);
    CHECK(clampOtgBoostMa(3000u, 25) == 1500u);
    CHECK(clampOtgBoostMa(1000u, 5) == 500u); // silicon-anode cold clamp (< 10 C)
    CHECK(clampOtgLimitSec(0u) == 0u);        // 0 = unlimited active usage (stock behavior)
    CHECK(clampOtgLimitSec(1u) == 15u);
    CHECK(clampOtgLimitSec(99999u) == 3600u);
    CHECK(clampOtgIdleTimeoutSec(0u) == 0u);
    CHECK(clampOtgIdleTimeoutSec(5u) == 30u);
    CHECK(clampOtgIdleTimeoutSec(600u) == 600u);
    CHECK(clampOtgIdleTimeoutSec(9999u) == 3600u);

    OtgVbusInput ok = {};
    ok.enabled = true; ok.glinkUp = true; ok.haveTel = true; ok.haveTemp = true;
    ok.haveCid = true; ok.cidPresent = true; ok.usbOnline = false; ok.sourcing = true;
    ok.partnerDfp = false; ok.usbconConfigured = false; ok.refused = false;
    ok.overCurrentTripped = false;
    ok.vbatMv = 4200; ok.socPct = 80; ok.degC = 30; ok.batDischgMa = 450;
    ok.onSec = 7200; ok.limitSec = 0; // stock: active peripheral stays powered indefinitely
    CHECK(evaluateOtgVbus(ok) == kDenyNone);

    // Every single safety gate must fail closed.
    OtgVbusInput bad;
    bad = ok; bad.enabled = false;          CHECK((evaluateOtgVbus(bad) & kDenyDisabled) != 0u);
    bad = ok; bad.glinkUp = false;          CHECK((evaluateOtgVbus(bad) & kDenyNoGlink) != 0u);
    bad = ok; bad.haveCid = false;          CHECK((evaluateOtgVbus(bad) & kDenyNoCid) != 0u);
    bad = ok; bad.cidPresent = false;       CHECK((evaluateOtgVbus(bad) & kDenyNoCid) != 0u);
    bad = ok; bad.usbOnline = true;         CHECK((evaluateOtgVbus(bad) & kDenyUsbOnline) != 0u);
    bad = ok; bad.sourcing = false;         CHECK((evaluateOtgVbus(bad) & kDenyNotSourcing) != 0u);
    bad = ok; bad.partnerDfp = true;        CHECK((evaluateOtgVbus(bad) & kDenyPartnerDfp) != 0u);
    bad = ok; bad.usbconConfigured = true;  CHECK((evaluateOtgVbus(bad) & kDenyUsbconActive) != 0u);
    bad = ok; bad.refused = true;           CHECK((evaluateOtgVbus(bad) & kDenyRefused) != 0u);
    bad = ok; bad.vbatMv = 3599;            CHECK((evaluateOtgVbus(bad) & kDenyLowVbat) != 0u);
    bad = ok; bad.socPct = 14;              CHECK((evaluateOtgVbus(bad) & kDenyLowSoc) != 0u);
    bad = ok; bad.haveTemp = false;         CHECK((evaluateOtgVbus(bad) & kDenyTempOutOfRange) != 0u);
    bad = ok; bad.degC = -1;                CHECK((evaluateOtgVbus(bad) & kDenyTempOutOfRange) != 0u);
    bad = ok; bad.degC = 46;                CHECK((evaluateOtgVbus(bad) & kDenyTempOutOfRange) != 0u);
    bad = ok; bad.limitSec = 1200; bad.onSec = 1200; CHECK((evaluateOtgVbus(bad) & kDenyTimeLimit) != 0u);
    bad = ok; bad.overCurrentTripped = true; CHECK((evaluateOtgVbus(bad) & kDenyOverCurrent) != 0u);

    // Over-current protection: normal 15W macOS CPU burst (3.8 A) must NOT trip while USB draw is healthy.
    CHECK(!isOtgOutputOrBatteryUnsafe(194, 500u, 3789, 32, 71));
    CHECK(!isOtgOutputOrBatteryUnsafe(366, 500u, 5500, 32, 71));
    CHECK(isOtgOutputOrBatteryUnsafe(900, 500u, 1000, 30, 80));  // USB draw > effMa + 350 mA
    CHECK(isOtgOutputOrBatteryUnsafe(1800, 1500u, 2000, 30, 80)); // >= 1.8 A absolute USB cap
    CHECK(isOtgOutputOrBatteryUnsafe(200, 500u, 6000, 30, 80));  // >= 6.0 A sustained battery cap
    CHECK(!isOtgOutputOrBatteryUnsafe(200, 500u, 3999, 5, 80));  // cold < 10 C derated cap
    CHECK(isOtgOutputOrBatteryUnsafe(200, 500u, 4000, 5, 80));
    CHECK(isOtgOutputOrBatteryUnsafe(200, 500u, 4000, 30, 14));  // low SOC derated cap
    uint8_t ocCnt = 0u;
    bool ocTripped = false;
    CHECK(!updateOtgOverCurrentLatch(&ocCnt, &ocTripped, true) && ocCnt == 1u);
    CHECK(!updateOtgOverCurrentLatch(&ocCnt, &ocTripped, false) && ocCnt == 0u);
    CHECK(!updateOtgOverCurrentLatch(&ocCnt, &ocTripped, true) && ocCnt == 1u);
    CHECK(!updateOtgOverCurrentLatch(&ocCnt, &ocTripped, true) && ocCnt == 2u);
    CHECK(updateOtgOverCurrentLatch(&ocCnt, &ocTripped, true) && ocTripped);
    CHECK(updateOtgOverCurrentLatch(&ocCnt, &ocTripped, false) && ocTripped); // stays latched until unplug

    // Stock ColorOS idle auto-off: active peripheral never times out; idle trips at timeoutSec.
    uint32_t rem = 0u;
    CHECK(!shouldOtgIdleAutoOff(true, true, 1000ULL, 9999999ULL, 600u, &rem) && rem == 600u);
    CHECK(!shouldOtgIdleAutoOff(true, false, 1000ULL, 301000ULL, 600u, &rem) && rem == 300u);
    CHECK(shouldOtgIdleAutoOff(true, false, 1000ULL, 601000ULL, 600u, &rem) && rem == 0u);
    CHECK(!shouldOtgIdleAutoOff(true, false, 1000ULL, 9999999ULL, 0u, &rem) && rem == 0u); // 0 = disabled
    CHECK(!shouldOtgIdleAutoOff(false, false, 1000ULL, 9999999ULL, 600u, &rem) && rem == 0u);

    CHECK(isOwnBusOrVbus(false, false, false, true));
    CHECK(!isOwnBusOrVbus(true, true, false, false));
}

static void testPoweredPdDockCableLiveAndInterlock() {
    // Regression for Phase 1 live finding: stale sm8845_usbcon S_CONFIGURED=1 + powered PD-IN dock VBUS
    // must NOT falsely report cableLive when UCSI confirms a connected UFP peripheral/dock!
    CHECK(!isUsbconCableLiveDecided(true, true, true, false, 4791, true, true, kPartnerUfp));
    CHECK(!isUsbconCableLiveDecided(true, true, true, false, 9000, true, true, kPartnerCableUfp));
    // When connected to Mac (DFP) or UCSI not yet valid, cableLive MUST stay true (fail closed)
    CHECK(isUsbconCableLiveDecided(true, true, true, false, 5044, true, true, kPartnerDfp));
    CHECK(isUsbconCableLiveDecided(true, true, true, false, 5044, false, false, kPartnerNone));
    CHECK(!isUsbconCableLiveDecided(false, true, true, false, 5044, true, true, kPartnerDfp));

    // FastChg 3-arg interlock blocks during UFP dock or DP Alt-Mode even before hostActive flips
    CHECK(fastChgBlockedByUsb(false, false, true));
    CHECK(!fastChgBlockedByUsb(false, false, false));

    // Verify AltModeEvent.mux decoded from real captured Android PD+DP Pin D notification
    uint8_t msg[kAltmodeNotifyBytes] = {};
    putLe32(msg + 0, kOwnerAltmode);
    putLe32(msg + 4, kPmicGlinkTypeNotif);
    putLe32(msg + 8, (static_cast<uint32_t>(kSvidDisplayPort) << 16) | kAltmodeOpNotify);
    msg[12 + 0] = 0u;    // port 0
    msg[12 + 1] = 1u;    // REVERSE
    msg[12 + 2] = 3u;    // mux=3 (USB+DP 2L)
    msg[12 + 8] = 0xc4u; // pin=4 (Pin D) | HPD=1 | IRQ=1
    AltmodeEvent ev = {};
    CHECK(parseAltmodeNotify(msg, sizeof(msg), &ev));
    CHECK(ev.svid == kSvidDisplayPort && ev.orientation == kOrientReverse);
    CHECK(ev.mux == 3u && ev.pin == 4u && ev.mode == kModeUsbDp && ev.hpdHigh && ev.hpdIrq);
}

static void testUcsiSetUorAndAutoUorGate() {
    // 1. Wire encoding matches Linux `drivers/usb/typec/ucsi/ucsi.h` & `ucsi.c:1442-1445`:
    //    UCSI_SET_UOR(0x09) | CONNECTOR(1 << 16) | ROLE_HOST(1 << 23) | ACCEPT_ROLE_SWAPS(1 << 25) = 0x02810009
    CHECK(kUcsiCmdSetUorDfp == 0x02810009ULL);

    uint8_t rx[kPmicGlinkMaxMsg], tx[kPmicGlinkMaxMsg];
    auto readLe64 = [](const uint8_t *p) -> uint64_t {
        return static_cast<uint64_t>(getLe32(p)) | (static_cast<uint64_t>(getLe32(p + 4)) << 32);
    };
    auto makeWriteAck = [&](uint32_t rc) {
        std::memset(rx, 0, kUcsiWriteAckBytes);
        putLe32(rx + 0, kOwnerUcsi);
        putLe32(rx + 4, kPmicGlinkTypeReq);
        putLe32(rx + 8, kUcsiOpWrite);
        putLe32(rx + 12, rc);
    };

    // 2. Real captured LG UltraFine 4K (24MD4KL) attach vector (`raw = 0x202b0a44`:
    //    connected=1, powerSource=0, opMode=PD(3), partnerUsb=1, partnerAltMode=0, partnerType=DFP(1)).
    UcsiSm sm = {};
    sm.state = kUcsiReady;
    sm.version = 0x0210u;
    sm.bufBytes = kUcsiV2BufBytes;
    sm.statusValid = true;
    sm.generation = 10u;
    sm.conn = decodeConnectorStatus(0x202b0a44u, 0u);
    CHECK(sm.conn.connected && !sm.conn.powerSource && sm.conn.opMode == kOpModePd);
    CHECK(sm.conn.partnerUsb && !sm.conn.partnerAltMode && sm.conn.partnerType == kPartnerDfp);

    AutoUorGate gate = {};
    // Pre-debounce: t=1000 ms (0 ms elapsed) and t=1799 ms (799 ms elapsed) MUST wait (return 1).
    CHECK(autoUorStep(&gate, true, false, false, false, false, sm, 1000ULL) == 1);
    CHECK(gate.armed && !gate.firedForAttach);
    CHECK(autoUorStep(&gate, true, false, false, false, false, sm, 1799ULL) == 1);
    // Unsigned clock rollback guard (`nowMs < sinceMs`): MUST wait, never underflow into firing.
    CHECK(autoUorStep(&gate, true, false, false, false, false, sm, 900ULL) == 1);

    // Negative cases during debounce:
    //   a) DELL P2725DE swaps itself to UFP at +60 ms (`0x402b0800`) -> disarms cleanly (0 SET_UOR).
    {
        AutoUorGate dellGate = gate;
        UcsiSm dellSm = sm;
        dellSm.conn = decodeConnectorStatus(0x402b0800u, 0u);
        CHECK(autoUorStep(&dellGate, true, false, false, false, false, dellSm, 1060ULL) == 0);
        CHECK(!dellGate.armed && !dellGate.firedForAttach);
    }
    //   b) Non-PD Type-C 3.0A Rp charger (`0x002d5204`, `partner=NONE, opmode=TypeC30A(5)`) -> never arms;
    //      whereas real cold-ESP-boot LG UltraFine 4K/5K upstream PD attach (`0x200b0844`: `partner=DFP,
    //      opmode=PD(3), src=0, partnerUsb=0, partnerAltMode=0`, captured live on `gen=2` before any USB host
    //      link exists on either side!) MUST arm and fire `SET_UOR(DFP)` after 800 ms, while `0x200b0040 <->
    //      0x200b0000` `changeBits`-only notifications MUST NOT report `ucsiDidConnectorChange == true`
    //      (preventing 70-line log spam and `thread_call_enter_delayed` deadline-reset livelock on `otgCall`).
    {
        AutoUorGate rpGate = {};
        UcsiSm rpSm = sm;
        rpSm.conn = decodeConnectorStatus(0x002d5204u, 0u);
        CHECK(rpSm.conn.partnerType == kPartnerNone && rpSm.conn.opMode == kOpModeTypeC30A);
        CHECK(autoUorStep(&rpGate, true, false, false, false, false, rpSm, 1000ULL) == 0);
        CHECK(!rpGate.armed && !rpGate.firedForAttach);

        // Transition on same `gen=2` from `0x002d5204` -> `0x200b0844` (real captured cold-boot LG UltraFine):
        UcsiSm lgColdSm = rpSm;
        lgColdSm.conn = decodeConnectorStatus(0x200b0844u, 0u);
        CHECK(!lgColdSm.conn.partnerUsb && !lgColdSm.conn.partnerAltMode);
        CHECK(ucsiDidConnectorChange(true, 0x002d5204u, lgColdSm.generation, lgColdSm.attachSeq, lgColdSm));
        // Repeated `0x200b0000` <-> `0x200b0040` `changeBits`-only toggles MUST NOT report connector change!
        lgColdSm.conn = decodeConnectorStatus(0x200b0000u, 0u);
        CHECK(!ucsiDidConnectorChange(true, 0x200b0844u, lgColdSm.generation, lgColdSm.attachSeq, lgColdSm));
        lgColdSm.conn = decodeConnectorStatus(0x200b0040u, 0u);
        CHECK(!ucsiDidConnectorChange(true, 0x200b0000u, lgColdSm.generation, lgColdSm.attachSeq, lgColdSm));

        AutoUorGate lgColdGate = {};
        CHECK(autoUorStep(&lgColdGate, true, false, false, false, false, lgColdSm, 2000ULL) == 1);
        CHECK(lgColdGate.armed && !lgColdGate.firedForAttach);
        CHECK(!autoUorReadyToFireOnUcsiIdle(lgColdGate, lgColdSm, 2799ULL));
        lgColdSm.state = kUcsiAckChange;
        CHECK(!autoUorReadyToFireOnUcsiIdle(lgColdGate, lgColdSm, 2800ULL));
        lgColdSm.state = kUcsiReady;
        CHECK(autoUorReadyToFireOnUcsiIdle(lgColdGate, lgColdSm, 2800ULL));
        CHECK(autoUorStep(&lgColdGate, true, false, false, false, false, lgColdSm, 2800ULL) == 2);
        CHECK(!lgColdGate.armed && lgColdGate.firedForAttach);
        CHECK(!autoUorReadyToFireOnUcsiIdle(lgColdGate, lgColdSm, 2800ULL));
    }
    //   c) Confirmed Mac/Linux USB host enumerates DWC3 (`cableLive == true, needCableRepoll == false`) ->
    //      disarms cleanly AND latches `hostSeenForAttach` for `sm.attachSeq` so even if the host computer
    //      later enters >8s USB L2 bus suspend (`sm8845_usbcon` soft-reconnect clearing `cableLive -> false`
    //      while 5V PD VBUS keeps `attachSeq` unchanged), `SET_UOR(DFP)` is NEVER sent to the sleeping host!
    //      Conversely, a fail-closed TOCTOU repoll (`cableLive == true, needCableRepoll == true`) MUST NOT
    //      latch `hostSeenForAttach`, allowing `SET_UOR(DFP)` to arm once DWC3 probe confirms `cableLive == false`.
    {
        UcsiSm hostSm = sm;
        hostSm.attachSeq = 7u;
        AutoUorGate macGate = gate;
        // Fail-closed repoll (`needCableRepoll = true`): disarms transiently without latching `hostSeenForAttach`!
        CHECK(autoUorStep(&macGate, true, /*cableLive=*/true, false, false, false,
                          hostSm, 1500ULL, kAutoUorDebounceMs, /*needCableRepoll=*/true) == 0);
        CHECK(!macGate.armed && !macGate.firedForAttach && !macGate.hostSeenForAttach);
        // Once repoll resolves `cableLive == false`, monitor can still arm normally:
        CHECK(autoUorStep(&macGate, true, /*cableLive=*/false, false, false, false, hostSm, 1750ULL) == 1);
        CHECK(macGate.armed);

        // Confirmed USB data host (`cableLive == true, needCableRepoll == false`) latches `hostSeenForAttach`!
        CHECK(autoUorStep(&macGate, true, /*cableLive=*/true, false, false, false,
                          hostSm, 1900ULL, kAutoUorDebounceMs, /*needCableRepoll=*/false) == 0);
        CHECK(!macGate.armed && !macGate.firedForAttach && macGate.hostSeenForAttach && macGate.hostAttachSeq == 7u);
        // 10 seconds later, host sleeps in USB L2 (`cableLive` drops to `false` on same `attachSeq == 7`):
        // MUST stay suppressed (`return 0`, 0 `SET_UOR`)!
        CHECK(autoUorStep(&macGate, true, /*cableLive=*/false, false, false, false, hostSm, 12000ULL) == 0);
        CHECK(autoUorStep(&macGate, true, /*cableLive=*/false, false, false, false, hostSm, 13000ULL) == 0);
        CHECK(!macGate.armed && macGate.hostSeenForAttach);
        // Switching cable to LG UltraFine 4K (`attachSeq` bumps 7 -> 8) clears `hostSeenForAttach` and arms!
        hostSm.attachSeq = 8u;
        hostSm.generation = 11u;
        CHECK(autoUorStep(&macGate, true, /*cableLive=*/false, false, false, false, hostSm, 14000ULL) == 1);
        CHECK(macGate.armed && !macGate.hostSeenForAttach);
    }
    //   d) Debounce reached while UCSI state machine is busy (`!ucsiCanIssueRoleCmd`, including right after
    //      a real `kUcsiOpNotify` packet puts a `12 B READ_REQ` in flight on PMIC-GLINK!): MUST hold armed
    //      (`return 1`, `!firedForAttach`) and fire (`return 2`) only after UCSI finishes refreshing status
    //      and returns to idle `kUcsiReady`!
    {
        AutoUorGate busyGate = gate;
        UcsiSm busySm = sm;
        uint8_t notifyPkt[kUcsiNotifyBytes] = {};
        putLe32(notifyPkt + 0, kOwnerUcsi);
        putLe32(notifyPkt + 4, 2u);
        putLe32(notifyPkt + 8, kUcsiOpNotify);
        putLe32(notifyPkt + 12, 1u << 1); // connector 1 changed
        CHECK(ucsiReceive(&busySm, notifyPkt, sizeof(notifyPkt), tx) == 12u);
        CHECK(!ucsiCanIssueRoleCmd(busySm) && ucsiNeedsTick(busySm));
        CHECK(autoUorStep(&busyGate, true, false, false, false, false, busySm, 1850ULL) == 1);
        CHECK(busyGate.armed && !busyGate.firedForAttach);

        // Complete the notification read + status refresh (still PD DFP `0x200b0844`):
        makeReadResp(rx, 1u << 1);
        CHECK(ucsiReceive(&busySm, rx, kUcsiV2MsgBytes, tx) == kUcsiV2MsgBytes);
        CHECK(busySm.state == kUcsiAskStatus && !ucsiCanIssueRoleCmd(busySm));
        CHECK(autoUorStep(&busyGate, true, false, false, false, false, busySm, 1900ULL) == 1);
        makeWriteAck(0u);
        CHECK(ucsiReceive(&busySm, rx, kUcsiWriteAckBytes, tx) == 12u);
        makeReadResp(rx, kSm8845pStatusCci, 0x200b0844u, 0u);
        CHECK(ucsiReceive(&busySm, rx, kUcsiV2MsgBytes, tx) == kUcsiV2MsgBytes);
        makeWriteAck(0u);
        CHECK(ucsiReceive(&busySm, rx, kUcsiWriteAckBytes, tx) == 12u);
        makeReadResp(rx, kCciAckComp);
        CHECK(ucsiReceive(&busySm, rx, kUcsiV2MsgBytes, tx) == kUcsiV2MsgBytes);
        makeWriteAck(0u);
        CHECK(ucsiReceive(&busySm, rx, kUcsiWriteAckBytes, tx) == 12u);
        makeReadResp(rx, kCciAckComp);
        CHECK(ucsiReceive(&busySm, rx, kUcsiV2MsgBytes, tx) == 0u);
        CHECK(busySm.state == kUcsiReady && ucsiCanIssueRoleCmd(busySm));
        CHECK(autoUorStep(&busyGate, true, false, false, false, false, busySm, 1910ULL) == 2);
        CHECK(!busyGate.armed && busyGate.firedForAttach);
    }

    // At t=1800 ms (exact 800 ms debounce), LG UltraFine 4K still at `partner=DFP` -> fires SET_UOR(DFP)!
    CHECK(autoUorStep(&gate, true, false, false, false, false, sm, 1800ULL) == 2);
    CHECK(!gate.armed && gate.firedForAttach);

    const uint32_t wLen = ucsiRequestDfpRole(&sm, tx);
    CHECK(wLen == kUcsiV2MsgBytes);
    CHECK(sm.state == kUcsiSetUor && sm.uorAttempts == 1u && ucsiNeedsTick(sm));
    CHECK(getLe32(tx + 8) == kUcsiOpWrite && readLe64(tx + 12 + kUcsiOffControl) == kUcsiCmdSetUorDfp);

    // Write ACK -> 12 B READ_REQ; BUSY -> keeps polling; CMD_COMPLETE + ConnectorChange(1) -> ACK_CC_CI(Command)
    makeWriteAck(0u);
    CHECK(ucsiReceive(&sm, rx, kUcsiWriteAckBytes, tx) == 12u);
    makeReadResp(rx, kCciBusy);
    CHECK(ucsiReceive(&sm, rx, kUcsiV2MsgBytes, tx) == 0u && sm.polling && sm.state == kUcsiSetUor);

    makeReadResp(rx, kCciCmdComp | (1u << 1)); // connector 1 changed alongside completion
    CHECK(ucsiReceive(&sm, rx, kUcsiV2MsgBytes, tx) == kUcsiV2MsgBytes);
    CHECK(sm.state == kUcsiAckUor && sm.uorSucceeded == 1u && !sm.uorLastFailed && sm.changePending);
    CHECK(readLe64(tx + 12 + kUcsiOffControl) == kUcsiCmdAckCommand);

    // ACK_COMPLETE transitions straight into GET_CONNECTOR_STATUS refresh -> reads UFP + AltMode (`0x406b0800`)
    makeWriteAck(0u);
    CHECK(ucsiReceive(&sm, rx, kUcsiWriteAckBytes, tx) == 12u);
    makeReadResp(rx, kCciAckComp | (1u << 1));
    CHECK(ucsiReceive(&sm, rx, kUcsiV2MsgBytes, tx) == kUcsiV2MsgBytes);
    CHECK(sm.state == kUcsiAskStatus && sm.changeRead && !sm.changePending);
    CHECK(readLe64(tx + 12 + kUcsiOffControl) == kUcsiCmdGetConnStat);

    makeWriteAck(0u);
    CHECK(ucsiReceive(&sm, rx, kUcsiWriteAckBytes, tx) == 12u);
    makeReadResp(rx, kSm8845pStatusCci, 0x406b0800u, 0u);
    CHECK(ucsiReceive(&sm, rx, kUcsiV2MsgBytes, tx) == kUcsiV2MsgBytes);
    CHECK(sm.state == kUcsiAckStatus && sm.conn.partnerType == kPartnerUfp && sm.conn.partnerAltMode);

    makeWriteAck(0u);
    CHECK(ucsiReceive(&sm, rx, kUcsiWriteAckBytes, tx) == 12u);
    makeReadResp(rx, kCciAckComp);
    CHECK(ucsiReceive(&sm, rx, kUcsiV2MsgBytes, tx) == kUcsiV2MsgBytes);
    CHECK(sm.state == kUcsiAckChange && readLe64(tx + 12 + kUcsiOffControl) == kUcsiCmdAckChange);

    makeWriteAck(0u);
    CHECK(ucsiReceive(&sm, rx, kUcsiWriteAckBytes, tx) == 12u);
    makeReadResp(rx, kCciAckComp);
    CHECK(ucsiReceive(&sm, rx, kUcsiV2MsgBytes, tx) == 0u);
    CHECK(sm.state == kUcsiReady && !sm.polling);

    // 3. Rejection path (e.g. pure TB3 27MD5KA returning kCciError): ACKs cleanly, preserves partner,
    //    and `firedForAttach` prevents ANY retry loop until confirmed physical unplug (`present=0`).
    UcsiSm tb3 = {};
    tb3.state = kUcsiReady;
    tb3.version = 0x0210u;
    tb3.bufBytes = kUcsiV2BufBytes;
    tb3.statusValid = true;
    tb3.everSampledStatus = true;
    tb3.lastKnownConnected = true;
    tb3.generation = 15u;
    tb3.attachSeq = 3u;
    tb3.conn = decodeConnectorStatus(0x202b0a44u, 0u);

    AutoUorGate tb3Gate = {};
    CHECK(autoUorStep(&tb3Gate, true, false, false, false, false, tb3, 2000ULL) == 1);
    CHECK(autoUorStep(&tb3Gate, true, false, false, false, false, tb3, 2800ULL) == 2);
    CHECK(ucsiRequestDfpRole(&tb3, tx) == kUcsiV2MsgBytes);
    makeWriteAck(0u);
    CHECK(ucsiReceive(&tb3, rx, kUcsiWriteAckBytes, tx) == 12u);
    makeReadResp(rx, kCciCmdComp | kCciError);
    CHECK(ucsiReceive(&tb3, rx, kUcsiV2MsgBytes, tx) == kUcsiV2MsgBytes);
    CHECK(tb3.state == kUcsiAckUor && tb3.uorRejected == 1u && tb3.uorLastFailed);
    makeWriteAck(0u);
    CHECK(ucsiReceive(&tb3, rx, kUcsiWriteAckBytes, tx) == 12u);
    makeReadResp(rx, kCciAckComp);
    CHECK(ucsiReceive(&tb3, rx, kUcsiV2MsgBytes, tx) == 0u);
    CHECK(tb3.state == kUcsiReady && tb3.statusValid && tb3.conn.partnerType == kPartnerDfp);
    // Subsequent ticks while still plugged in MUST NOT re-fire!
    CHECK(autoUorStep(&tb3Gate, true, false, false, false, false, tb3, 5000ULL) == 0);
    // Even if UCSI restarted and bumped `generation` (with `attachSeq` unchanged), `firedForAttach` stays latched!
    tb3.generation = 16u;
    CHECK(autoUorStep(&tb3Gate, true, false, false, false, false, tb3, 9000ULL) == 0);

    // Coalesced physical unplug+replug (`statusValid && lastKnownConnected && connected && connectChange`,
    // e.g. quick replug or USB-C KVM switch where `!connected` was never sampled): drive REAL
    // `kUcsiOpNotify` -> `READ_REQ(CCI=1<<1)` -> `kUcsiAskStatus` -> `kUcsiAckStatus` -> `kUcsiAckChange`
    // TWICE back-to-back (without poking `connectChangeLatched`!) after a non-`changeRead` status query
    // that had `connectChange=1` (proving `connectChangeLatched` is cleared on `kUcsiReady`).
    auto driveRealConnectorNotify = [&](UcsiSm *target, uint32_t word0) {
        uint8_t notifyPkt[kUcsiNotifyBytes] = {};
        putLe32(notifyPkt + 0, kOwnerUcsi);
        putLe32(notifyPkt + 4, 2u); // PMIC-GLINK notification type
        putLe32(notifyPkt + 8, kUcsiOpNotify);
        putLe32(notifyPkt + 12, 1u << 1); // connector 1 changed
        CHECK(ucsiReceive(target, notifyPkt, sizeof(notifyPkt), tx) == 12u);
        makeReadResp(rx, 1u << 1);
        CHECK(ucsiReceive(target, rx, kUcsiV2MsgBytes, tx) == kUcsiV2MsgBytes);
        CHECK(target->state == kUcsiAskStatus && target->changeRead);
        makeWriteAck(0u);
        CHECK(ucsiReceive(target, rx, kUcsiWriteAckBytes, tx) == 12u);
        makeReadResp(rx, kSm8845pStatusCci, word0, 0u);
        CHECK(ucsiReceive(target, rx, kUcsiV2MsgBytes, tx) == kUcsiV2MsgBytes);
        CHECK(target->state == kUcsiAckStatus);
        makeWriteAck(0u);
        CHECK(ucsiReceive(target, rx, kUcsiWriteAckBytes, tx) == 12u);
        makeReadResp(rx, kCciAckComp);
        CHECK(ucsiReceive(target, rx, kUcsiV2MsgBytes, tx) == kUcsiV2MsgBytes);
        CHECK(target->state == kUcsiAckChange);
        makeWriteAck(0u);
        CHECK(ucsiReceive(target, rx, kUcsiWriteAckBytes, tx) == 12u);
        makeReadResp(rx, kCciAckComp);
        CHECK(ucsiReceive(target, rx, kUcsiV2MsgBytes, tx) == 0u);
        CHECK(target->state == kUcsiReady && !target->connectChangeLatched);
    };
    {
        UcsiSm kvm = tb3;
        AutoUorGate kvmGate = tb3Gate;
        // First simulate a non-`changeRead` status query returning `connectChange=1` (e.g. post-UOR refresh
        // without `CCI` connector-change bit): settling into `kUcsiReady` MUST clear `connectChangeLatched`!
        (void)ucsiIssue(&kvm, kUcsiAskStatus, tx, kUcsiCmdGetConnStat);
        makeWriteAck(0u);
        CHECK(ucsiReceive(&kvm, rx, kUcsiWriteAckBytes, tx) == 12u);
        makeReadResp(rx, kSm8845pStatusCci, 0x202b4a44u, 0u); // bumps attachSeq 3 -> 4
        CHECK(ucsiReceive(&kvm, rx, kUcsiV2MsgBytes, tx) == kUcsiV2MsgBytes);
        makeWriteAck(0u);
        CHECK(ucsiReceive(&kvm, rx, kUcsiWriteAckBytes, tx) == 12u);
        makeReadResp(rx, kCciAckComp);
        CHECK(ucsiReceive(&kvm, rx, kUcsiV2MsgBytes, tx) == 0u);
        CHECK(kvm.state == kUcsiReady && !kvm.connectChangeLatched && kvm.attachSeq == 4u);
        CHECK(autoUorStep(&kvmGate, true, false, false, false, false, kvm, 10000ULL) == 1);
        CHECK(autoUorStep(&kvmGate, true, false, false, false, false, kvm, 10800ULL) == 2);

        // KVM switch #2 via REAL `kUcsiOpNotify` path (identical `0x202b4a44u` rawStatus!) ->
        // MUST bump attachSeq 4 -> 5, report `ucsiDidConnectorChange == true` so `onUcsiRx` wakes `onOtg`, and rearm!
        const bool prevValid2 = kvm.statusValid;
        const uint32_t prevRaw2 = kvm.conn.rawStatus;
        const uint32_t prevGen2 = kvm.generation;
        const uint32_t prevAtt2 = kvm.attachSeq;
        driveRealConnectorNotify(&kvm, 0x202b4a44u);
        CHECK(kvm.attachSeq == 5u && kvm.conn.rawStatus == prevRaw2);
        CHECK(ucsiDidConnectorChange(prevValid2, prevRaw2, prevGen2, prevAtt2, kvm));
        CHECK(!ucsiDidConnectorChange(kvm.statusValid, kvm.conn.rawStatus, kvm.generation, kvm.attachSeq, kvm));
        CHECK(autoUorStep(&kvmGate, true, false, false, false, false, kvm, 11000ULL) == 1);
        CHECK(autoUorStep(&kvmGate, true, false, false, false, false, kvm, 11800ULL) == 2);

        // KVM switch #3 back-to-back via REAL `kUcsiOpNotify` -> MUST bump attachSeq 5 -> 6, wake `onOtg`, and rearm!
        const bool prevValid3 = kvm.statusValid;
        const uint32_t prevRaw3 = kvm.conn.rawStatus;
        const uint32_t prevGen3 = kvm.generation;
        const uint32_t prevAtt3 = kvm.attachSeq;
        driveRealConnectorNotify(&kvm, 0x202b4a44u);
        CHECK(kvm.attachSeq == 6u && kvm.conn.rawStatus == prevRaw3);
        CHECK(ucsiDidConnectorChange(prevValid3, prevRaw3, prevGen3, prevAtt3, kvm));
        CHECK(autoUorStep(&kvmGate, true, false, false, false, false, kvm, 12000ULL) == 1);
        CHECK(autoUorStep(&kvmGate, true, false, false, false, false, kvm, 12800ULL) == 2);

        // Explicit `ucsiRestart(&kvm, tx, /*bumpBackoff=*/false)` (`kCmdUcsiInit`/`kCmdUcsiForceInit`
        // after PMIC-GLINK flap) MUST preserve `attachSeq == 6` & `generation` while resetting `restarts=0`!
        kvm.restarts = 3u;
        const uint32_t prevGenKvm = kvm.generation;
        CHECK(ucsiRestart(&kvm, tx, false) == 12u);
        CHECK(kvm.state == kUcsiFirstRead && kvm.restarts == 0u);
        CHECK(kvm.attachSeq == 6u && kvm.generation == prevGenKvm && kvm.everSampledStatus && kvm.lastKnownConnected);
        CHECK(autoUorStep(&kvmGate, true, false, false, false, false, kvm, 15000ULL) == 0); // still latched for attachSeq=6!
    }

    // Confirmed physical unplug (`present=0`) rearms `tb3Gate` for the next monitor plug-in.
    tb3.conn = decodeConnectorStatus(0x00005844u, 0u);
    CHECK(!tb3.conn.connected);
    CHECK(autoUorStep(&tb3Gate, true, false, false, false, false, tb3, 9500ULL) == 0);
    CHECK(!tb3Gate.firedForAttach);

    // 4. Role-command silence timeout (22 polls = 5050 ms -> kUcsiFailed):
    //    - `ucsiTrackStable` MUST NOT wipe `restarts = 0` at +5000 ms while `kUcsiSetUor` is hung!
    //    - Post-PPM-reset initial `GET_CONNECTOR_STATUS` (`!statusValid`, `connectChange=1`) MUST NOT bump
    //      `attachSeq` when `everSampledStatus && lastKnownConnected` were already true before timeout!
    UcsiSm hung = tb3;
    hung.conn = decodeConnectorStatus(0x202b0a44u, 0u);
    hung.restarts = 2u;
    hung.validSinceMs = 1000ULL;
    CHECK(ucsiRequestDfpRole(&hung, tx) == kUcsiV2MsgBytes);
    uint64_t simMs = 2000ULL;
    while (hung.state != kUcsiFailed) {
        CHECK(ucsiNeedsTick(hung));
        simMs += ucsiPollDelayMs(hung);
        ucsiTrackStable(&hung, simMs);
        (void)ucsiTick(&hung, tx);
        ucsiTrackStable(&hung, simMs);
    }
    CHECK(simMs >= 7000ULL);
    CHECK(hung.state == kUcsiFailed && !hung.statusValid && hung.restarts == 2u && hung.uorAttempts == 2u);
    CHECK(ucsiTick(&hung, tx) == 12u && hung.state == kUcsiFirstRead && hung.restarts == 3u);
    CHECK(hung.uorAttempts == 2u && hung.uorRejected == 1u && hung.attachSeq == 3u && hung.lastKnownConnected);
    // Simulate post-PPM-reset initial status read with `connectChange=1` while same TB3 cable stayed plugged in:
    hung.version = 0x0210u;
    hung.bufBytes = kUcsiV2BufBytes;
    (void)ucsiIssue(&hung, kUcsiAskStatus, tx, kUcsiCmdGetConnStat);
    makeReadResp(rx, kSm8845pStatusCci, 0x202b4a44u, 0u);
    CHECK(ucsiReceive(&hung, rx, kUcsiV2MsgBytes, tx) == kUcsiV2MsgBytes);
    CHECK(hung.attachSeq == 3u); // MUST NOT bump on timeout recovery!
    makeWriteAck(0u);
    CHECK(ucsiReceive(&hung, rx, kUcsiWriteAckBytes, tx) == 12u);
    makeReadResp(rx, kCciAckComp);
    CHECK(ucsiReceive(&hung, rx, kUcsiV2MsgBytes, tx) == 0u);
    CHECK(hung.state == kUcsiReady && !hung.connectChangeLatched);
    // And a real KVM switch right after post-PPM-reset recovery MUST NOT be swallowed!
    driveRealConnectorNotify(&hung, 0x202b4a44u);
    CHECK(hung.attachSeq == 4u);

    // 5. Stale usbcon configured-latch, TOCTOU sequence guard & fail-closed MMIO probe filter
    CHECK(isDwc3DeviceLinkActive(true, 0x00000000u));              // U0/ON with GDSC ON, not halted
    CHECK(!isDwc3DeviceLinkActive(false, 0x00000000u));            // GDSC OFF -> never active
    CHECK(!isDwc3DeviceLinkActive(true, kDstsDevCtrlHlt));         // DEVCTRLHLT -> not active
    CHECK(!isDwc3DeviceLinkActive(true, 3u << 18));                // L2/Suspend (no host SOFs) -> not active
    CHECK(evaluateDwc3DeviceLinkProbe(false, 0u, false, 0u));      // GDSC map failed -> fail CLOSED (true)
    CHECK(!evaluateDwc3DeviceLinkProbe(true, 0u, false, 0u));      // GDSC OFF -> inactive (false)
    CHECK(evaluateDwc3DeviceLinkProbe(true, kGdscPwrOnBit, false, 0u)); // DWC3 map failed -> fail CLOSED (true)
    CHECK(!evaluateDwc3DeviceLinkProbe(true, kGdscPwrOnBit, true, 3u << 18)); // GDSC ON + L2 idle -> inactive (false)
    CHECK(evaluateDwc3DeviceLinkProbe(true, kGdscPwrOnBit, true, 0u));       // GDSC ON + U0/ON -> active (true)
    CHECK(effectiveUsbconCableLive(true, false, false));           // No prior unplug -> live
    CHECK(!effectiveUsbconCableLive(true, true, false));           // Unplugged & no new SOFs -> stale (false)
    CHECK(effectiveUsbconCableLive(true, true, true));             // Replugged into Mac with live SOFs -> true

    // Sequence-guarded TOCTOU tests (`UsbconUnplugLatch`):
    {
        UsbconUnplugLatch latch = {};
        uint32_t pseq = 0u;
        bool repoll = false;
        // a) Unprobed concurrent unplug (`beginUsbconDwcProbe` saw `!sawUnplug`, then `noteUsbconUnplug`
        //    ran while unlocked): MUST fail CLOSED (`true`) and set `repoll = true`!
        CHECK(!beginUsbconDwcProbe(&latch, true, true, &pseq));
        noteUsbconUnplug(&latch);
        CHECK(resolveUsbconCableLive(&latch, true, true, false, pseq, false, &repoll));
        CHECK(repoll && latch.sawUnplug);

        // b) Stale pre-unplug `dwcLinkActive = true` MUST NOT wipe a newer unplug (`latch.seq != pseq`)!
        CHECK(beginUsbconDwcProbe(&latch, true, true, &pseq) && pseq == 1u);
        noteUsbconUnplug(&latch); // concurrent unplug bumps seq 1 -> 2 while probing DWC3!
        repoll = false;
        CHECK(resolveUsbconCableLive(&latch, true, true, true, pseq, /*dwcLinkActive=*/true, &repoll));
        CHECK(repoll && latch.sawUnplug && latch.seq == 2u);

        // c) Next poll probes DWC3 cleanly at `seq == 2` with `dwcLinkActive = false` (monitor without host):
        //    returns `cableLive == false` (`repoll == false`) so `SET_UOR(DFP)` can proceed!
        CHECK(beginUsbconDwcProbe(&latch, true, true, &pseq) && pseq == 2u);
        CHECK(!resolveUsbconCableLive(&latch, true, true, true, pseq, /*dwcLinkActive=*/false, &repoll));
        CHECK(!repoll && latch.sawUnplug);

        // d) Replugging a real Mac (`dwcLinkActive = true` with matching `seq == 2`) clears `sawUnplug`!
        CHECK(beginUsbconDwcProbe(&latch, true, true, &pseq) && pseq == 2u);
        CHECK(resolveUsbconCableLive(&latch, true, true, true, pseq, /*dwcLinkActive=*/true, &repoll));
        CHECK(!repoll && !latch.sawUnplug);

        // e) Stale `!usbconConfigured` resolution with mismatched `probeSeq` MUST NOT wipe a newer `noteUsbconUnplug`!
        noteUsbconUnplug(&latch); // seq == 3
        CHECK(beginUsbconDwcProbe(&latch, true, true, &pseq) && pseq == 3u);
        noteUsbconUnplug(&latch); // concurrent unplug + reconfigure bumps seq 3 -> 4!
        CHECK(!resolveUsbconCableLive(&latch, /*usbconConfigured=*/false, false, true, pseq, false, &repoll));
        CHECK(latch.sawUnplug && latch.seq == 4u);
        // Matching sequence with `!usbconConfigured` clears cleanly:
        CHECK(!resolveUsbconCableLive(&latch, /*usbconConfigured=*/false, false, false, 0u, false, &repoll));
        CHECK(!latch.sawUnplug);

        // f) Transient MMIO map failure (`probeMapOk == false`) fails CLOSED (`cableLive = true`) AND keeps
        //    `sawUnplug = true` + `repoll = true` (never clearing `sawUnplug` or masquerading as confirmed U0)!
        bool mapOk = true;
        CHECK(evaluateDwc3DeviceLinkProbe(false, 0u, false, 0u, &mapOk) && !mapOk);
        CHECK(evaluateDwc3DeviceLinkProbe(true, kGdscPwrOnBit, false, 0u, &mapOk) && !mapOk);
        CHECK(!evaluateDwc3DeviceLinkProbe(true, 0u, false, 0u, &mapOk) && mapOk);
        noteUsbconUnplug(&latch); // seq == 5
        CHECK(beginUsbconDwcProbe(&latch, true, true, &pseq) && pseq == 5u);
        repoll = false;
        CHECK(resolveUsbconCableLive(&latch, true, true, true, pseq, true, &repoll, /*probeMapOk=*/false));
        CHECK(repoll && latch.sawUnplug);
    }

    // 7. `DpAltAttachState`: current-attach DP Alt-Mode suppresses `SET_UOR(DFP)`, while stale DP state
    //    from a previous monitor (e.g. screen-off DP unplug or async `onDpWork` teardown / coalesced KVM
    //    switch where `pin=0` was skipped) NEVER deadlocks a newly attached PD DFP monitor!
    {
        DpAltAttachState dpSt = {};
        UcsiSm dpSm = sm;
        dpSm.everSampledStatus = true;
        dpSm.lastKnownConnected = true;
        dpSm.attachSeq = 1u;
        AltmodeEvent enterEv = {};
        enterEv.svid = kSvidDisplayPort;
        enterEv.pin = 4u; // Pin C
        enterEv.orientation = kOrientNormal;
        noteDpAltEvent(&dpSt, enterEv, dpSm);
        CHECK(isDpAltActiveOnAttach(dpSt, dpSm));

        // Genuine DP Alt-Mode on current `attachSeq == 1` suppresses `autoUorStep`:
        AutoUorGate dpGate = {};
        CHECK(autoUorStep(&dpGate, true, false, false, false, isDpAltActiveOnAttach(dpSt, dpSm), dpSm, 2000ULL) == 0);
        CHECK(!dpGate.armed);

        // Surviving UCSI timeout while same monitor stays plugged in (`!statusValid, lastKnownConnected=true`):
        dpSm.statusValid = false;
        syncDpAltWithUcsi(&dpSt, dpSm);
        CHECK(isDpAltActiveOnAttach(dpSt, dpSm));
        dpSm.statusValid = true;
        syncDpAltWithUcsi(&dpSt, dpSm);
        CHECK(isDpAltActiveOnAttach(dpSt, dpSm));

        // Scenario A: Screen-off unplug (`pin=0` or UCSI `!connected`) clears `dpAltOnAttach`, so replugging
        // LG UltraFine 4K (`attachSeq = 2`) arms `autoUorStep` (`return 1`) and fires `SET_UOR(DFP)` (`return 2`)
        // regardless of whether `Opd2515Dp` still had `s1Active == 1`!
        dpSm.conn = decodeConnectorStatus(0x00005844u, 0u); // disconnected
        syncDpAltWithUcsi(&dpSt, dpSm);
        CHECK(!isDpAltActiveOnAttach(dpSt, dpSm));
        dpSm.conn = decodeConnectorStatus(0x202b0a44u, 0u); // LG UltraFine 4K replugged
        dpSm.attachSeq = 2u;
        dpSm.generation = 20u;
        syncDpAltWithUcsi(&dpSt, dpSm);
        CHECK(!isDpAltActiveOnAttach(dpSt, dpSm));
        CHECK(autoUorStep(&dpGate, true, false, false, false, isDpAltActiveOnAttach(dpSt, dpSm), dpSm, 3000ULL) == 1);
        CHECK(autoUorStep(&dpGate, true, false, false, false, isDpAltActiveOnAttach(dpSt, dpSm), dpSm, 3800ULL) == 2);

        // Scenario B: Coalesced KVM switch directly from active DP monitor (`attachSeq = 2`) to LG UltraFine 4K
        // (`attachSeq = 3`) where PMIC coalesced `pin=0` -> `syncDpAltWithUcsi` clears `dpSt` on `attachSeq` bump!
        noteDpAltEvent(&dpSt, enterEv, dpSm);
        CHECK(isDpAltActiveOnAttach(dpSt, dpSm));
        dpSm.attachSeq = 3u;
        dpSm.generation = 21u;
        syncDpAltWithUcsi(&dpSt, dpSm);
        CHECK(!isDpAltActiveOnAttach(dpSt, dpSm));
        CHECK(autoUorStep(&dpGate, true, false, false, false, isDpAltActiveOnAttach(dpSt, dpSm), dpSm, 5000ULL) == 1);
        CHECK(autoUorStep(&dpGate, true, false, false, false, isDpAltActiveOnAttach(dpSt, dpSm), dpSm, 5800ULL) == 2);

        // Scenario C: Single-packet `onAltmodeRx(pin=4)` arrives on an empty port (`statusValid=true, !connected`)
        // OR while a 4-packet UCSI connector-change status refresh is already in flight: intermediate UCSI RX
        // packets (#1 notify, #2 CCI read, #3 write ACK) MUST NOT wipe `dpSt`, and packet #4 (`GET_CONNECTOR_STATUS`)
        // MUST bind `dpSt.attachSeq` to the new `attachSeq`!
        UcsiSm raceSm = {};
        raceSm.state = kUcsiReady;
        raceSm.version = 0x0210u;
        raceSm.bufBytes = kUcsiV2BufBytes;
        raceSm.statusValid = true;
        raceSm.everSampledStatus = true;
        raceSm.lastKnownConnected = false;
        raceSm.conn = decodeConnectorStatus(0x00005844u, 0u); // empty port
        DpAltAttachState raceDp = {};
        noteDpAltEvent(&raceDp, enterEv, raceSm);
        CHECK(raceDp.activeOnAttach && raceDp.attachSeq == 0u);

        auto stepUcsiAndSync = [&](const uint8_t *inPkt, uint32_t inLen) {
            const UcsiState prevSt = raceSm.state;
            const bool prevVal = raceSm.statusValid;
            const bool prevRef = ucsiStatusRefreshPending(raceSm);
            (void)ucsiReceive(&raceSm, inPkt, inLen, tx);
            if (ucsiShouldSyncDpAlt(prevSt, prevVal, raceSm, prevRef)) {
                syncDpAltWithUcsi(&raceDp, raceSm);
            }
        };
        uint8_t nPkt[kUcsiNotifyBytes] = {};
        putLe32(nPkt + 0, kOwnerUcsi);
        putLe32(nPkt + 4, 2u);
        putLe32(nPkt + 8, kUcsiOpNotify);
        putLe32(nPkt + 12, 1u << 1);
        stepUcsiAndSync(nPkt, sizeof(nPkt));             // Packet #1: notify
        CHECK(raceDp.activeOnAttach);
        makeReadResp(rx, 1u << 1);
        stepUcsiAndSync(rx, kUcsiV2MsgBytes);            // Packet #2: CCI read -> AskStatus
        CHECK(raceDp.activeOnAttach);
        makeWriteAck(0u);
        stepUcsiAndSync(rx, kUcsiWriteAckBytes);         // Packet #3: Write ACK
        CHECK(raceDp.activeOnAttach);
        makeReadResp(rx, kSm8845pStatusCci, 0x200b4844u, 0u);
        stepUcsiAndSync(rx, kUcsiV2MsgBytes);            // Packet #4: GET_CONNECTOR_STATUS (attachSeq -> 1)
        CHECK(raceSm.attachSeq == 1u && raceDp.activeOnAttach && raceDp.attachSeq == 1u);
        CHECK(isDpAltActiveOnAttach(raceDp, raceSm));
        makeWriteAck(0u); stepUcsiAndSync(rx, kUcsiWriteAckBytes);
        makeReadResp(rx, kCciAckComp); stepUcsiAndSync(rx, kUcsiV2MsgBytes);
        makeWriteAck(0u); stepUcsiAndSync(rx, kUcsiWriteAckBytes);
        makeReadResp(rx, kCciAckComp); stepUcsiAndSync(rx, kUcsiV2MsgBytes);
        CHECK(raceSm.state == kUcsiReady && isDpAltActiveOnAttach(raceDp, raceSm));

        // Now start a coalesced switch (`attachSeq` 1 -> 2): Packet #1 arrives first, THEN `noteDpAltEvent`
        // for monitor #2 arrives while status refresh is pending, THEN Packets #2..#4 complete:
        stepUcsiAndSync(nPkt, sizeof(nPkt));             // Packet #1: notify in flight!
        noteDpAltEvent(&raceDp, enterEv, raceSm);        // AltMode push for monitor #2 while refresh pending!
        CHECK(raceDp.activeOnAttach && raceDp.attachSeq == 0u);
        makeReadResp(rx, 1u << 1); stepUcsiAndSync(rx, kUcsiV2MsgBytes);
        makeWriteAck(0u); stepUcsiAndSync(rx, kUcsiWriteAckBytes);
        makeReadResp(rx, kSm8845pStatusCci, 0x200b4844u, 0u);
        stepUcsiAndSync(rx, kUcsiV2MsgBytes);            // Packet #4 bumps attachSeq 1 -> 2 and binds raceDp!
        CHECK(raceSm.attachSeq == 2u && raceDp.activeOnAttach && raceDp.attachSeq == 2u);
        CHECK(isDpAltActiveOnAttach(raceDp, raceSm));
        makeWriteAck(0u); stepUcsiAndSync(rx, kUcsiWriteAckBytes);
        makeReadResp(rx, kCciAckComp); stepUcsiAndSync(rx, kUcsiV2MsgBytes);
        makeWriteAck(0u); stepUcsiAndSync(rx, kUcsiWriteAckBytes);
        makeReadResp(rx, kCciAckComp); stepUcsiAndSync(rx, kUcsiV2MsgBytes);
        CHECK(raceSm.state == kUcsiReady);

        // Regression (`[OPEN-1]`):
        //   (a) `noteDpAltEvent` arriving during `kUcsiAckStatus` (`changeRead == true`, post-sample) MUST
        //       bind immediately to Monitor #1's `attachSeq` (`3`), never leaving `attachSeq == 0` unbound.
        //   (b) `noteDpAltEvent` arriving while a non-connector-change `notifyReadPending` (`CCI=0`) is in
        //       flight during `kUcsiReady` MUST bind to Monitor #1's `attachSeq` (`3`) as soon as the pending
        //       read settles (`prevRefreshPending -> !ucsiStatusRefreshPending`), so a subsequent coalesced
        //       KVM switch (`attachSeq` `3 -> 4`, `pin=0` coalesced) to an LG UltraFine 4K PD DFP monitor
        //       clears Monitor #1's stale `activeOnAttach` instead of deadlocking `SET_UOR(DFP)`!
        raceDp = {};
        stepUcsiAndSync(nPkt, sizeof(nPkt));             // Monitor #1 connector-change notify
        makeReadResp(rx, 1u << 1); stepUcsiAndSync(rx, kUcsiV2MsgBytes);
        makeWriteAck(0u); stepUcsiAndSync(rx, kUcsiWriteAckBytes);
        makeReadResp(rx, kSm8845pStatusCci, 0x200b4844u, 0u);
        stepUcsiAndSync(rx, kUcsiV2MsgBytes);            // `kUcsiAskStatus -> kUcsiAckStatus` (`changeRead=true`, `attachSeq=3`)
        CHECK(raceSm.state == kUcsiAckStatus && raceSm.changeRead && raceSm.attachSeq == 3u);
        noteDpAltEvent(&raceDp, enterEv, raceSm);        // AltMode event during `kUcsiAckStatus`!
        CHECK(raceDp.activeOnAttach && raceDp.attachSeq == 3u);
        makeWriteAck(0u); stepUcsiAndSync(rx, kUcsiWriteAckBytes);
        // Also test AltMode event arriving while `notifyReadPending == true` for `kCciAckComp`:
        raceDp = {};
        putLe32(nPkt + 12, kCciAckComp);
        stepUcsiAndSync(nPkt, sizeof(nPkt));             // `notifyReadPending = true` in `kUcsiAckStatus`
        CHECK(raceSm.notifyReadPending);
        noteDpAltEvent(&raceDp, enterEv, raceSm);
        CHECK(raceDp.activeOnAttach && raceDp.attachSeq == 0u);
        makeReadResp(rx, kCciAckComp); stepUcsiAndSync(rx, kUcsiV2MsgBytes); // settles `notifyReadPending -> false`!
        CHECK(raceDp.activeOnAttach && raceDp.attachSeq == 3u);
        makeWriteAck(0u); stepUcsiAndSync(rx, kUcsiWriteAckBytes);
        makeReadResp(rx, kCciAckComp); stepUcsiAndSync(rx, kUcsiV2MsgBytes);
        CHECK(raceSm.state == kUcsiReady && raceDp.attachSeq == 3u);

        // Also test non-status `notifyReadPending` (`CCI=0`) in `kUcsiReady`:
        raceDp = {};
        putLe32(nPkt + 12, 0u);
        stepUcsiAndSync(nPkt, sizeof(nPkt));
        CHECK(raceSm.notifyReadPending && ucsiStatusRefreshPending(raceSm));
        noteDpAltEvent(&raceDp, enterEv, raceSm);        // HPD IRQ AltMode push while `CCI=0` read in flight
        CHECK(raceDp.activeOnAttach && raceDp.attachSeq == 0u);
        makeReadResp(rx, 0u); stepUcsiAndSync(rx, kUcsiV2MsgBytes); // `CCI=0` read completes without AskStatus!
        CHECK(!ucsiStatusRefreshPending(raceSm));
        CHECK(raceDp.activeOnAttach && raceDp.attachSeq == 3u);

        // Now perform a fast coalesced KVM switch (`attachSeq` 3 -> 4, `pin=0` coalesced) directly to LG UltraFine 4K (`0x200b4844`):
        putLe32(nPkt + 12, 1u << 1);
        stepUcsiAndSync(nPkt, sizeof(nPkt));
        makeReadResp(rx, 1u << 1); stepUcsiAndSync(rx, kUcsiV2MsgBytes);
        makeWriteAck(0u); stepUcsiAndSync(rx, kUcsiWriteAckBytes);
        makeReadResp(rx, kSm8845pStatusCci, 0x200b4844u, 0u);
        stepUcsiAndSync(rx, kUcsiV2MsgBytes);            // `attachSeq` 3 -> 4!
        makeWriteAck(0u); stepUcsiAndSync(rx, kUcsiWriteAckBytes);
        makeReadResp(rx, kCciAckComp); stepUcsiAndSync(rx, kUcsiV2MsgBytes);
        makeWriteAck(0u); stepUcsiAndSync(rx, kUcsiWriteAckBytes);
        makeReadResp(rx, kCciAckComp); stepUcsiAndSync(rx, kUcsiV2MsgBytes);
        CHECK(raceSm.state == kUcsiReady && raceSm.attachSeq == 4u);
        CHECK(!raceDp.activeOnAttach && raceDp.attachSeq == 0u);
        CHECK(!isDpAltActiveOnAttach(raceDp, raceSm));
        AutoUorGate kvmGate = {};
        CHECK(autoUorStep(&kvmGate, true, false, false, false, isDpAltActiveOnAttach(raceDp, raceSm), raceSm, 30000ULL) == 1);
        CHECK(autoUorStep(&kvmGate, true, false, false, false, isDpAltActiveOnAttach(raceDp, raceSm), raceSm, 30800ULL) == 2);
    }

    // 6. `shouldRearmOtgForAutoDock`: 5V OTG auto-off / manual off MUST keep `otgCall` alive for
    //    self-powered PD monitors/docks while doing 0 extra wakeups on an empty port or bus-powered OTG leave.
    {
        UcsiSm emptySm = {};
        emptySm.statusValid = true;
        emptySm.conn = decodeConnectorStatus(0x00005844u, 0u); // disconnected
        AutoUorGate ug = {};
        HostGate hg = {};
        UsbconUnplugLatch ul = {};
        CHECK(!shouldRearmOtgForAutoDock(true, false, false, emptySm, ug, hg, ul));
        CHECK(!shouldRearmOtgForAutoDock(false, false, false, sm, ug, hg, ul));

        // Bus-powered OTG device (`powerSource == true`) leaving OTG host mode -> do NOT rearm!
        UcsiSm busPowered = {};
        busPowered.statusValid = true;
        busPowered.conn.connected = true;
        busPowered.conn.powerSource = true;
        busPowered.conn.partnerType = kPartnerUfp;
        hg.wanted = true;
        CHECK(!shouldRearmOtgForAutoDock(true, /*byOtgLeavingHost=*/true, /*inHost=*/true, busPowered, ug, hg, ul));

        // Self-powered PD DFP monitor (`!powerSource`, e.g. LG UltraFine 4K) attached when 5V OTG idle-expires
        // (both before `ug.armed` is set and while `ug.armed` is mid-debounce) -> MUST rearm `otgCall`!
        hg.wanted = false;
        UcsiSm pdMon = {};
        pdMon.statusValid = true;
        pdMon.conn = decodeConnectorStatus(0x202b0a44u, 0u); // connected, !powerSource, PD DFP
        CHECK(shouldRearmOtgForAutoDock(true, false, false, pdMon, ug, hg, ul));
        ug.armed = true;
        CHECK(shouldRearmOtgForAutoDock(true, true, false, emptySm, ug, hg, ul));
        ug.armed = false;
        ul.sawUnplug = true;
        CHECK(shouldRearmOtgForAutoDock(true, false, false, emptySm, ug, hg, ul));
    }

    // 7. `[OPEN-1]` regression: `kUcsiOpNotify` in `kUcsiReady` followed by `kCciBusy` OR truncated V2
    //    `kUcsiOpRead` (`kUcsiV2MsgBytes - 1`) MUST keep `notifyReadPending` & `ucsiNeedsTick` alive,
    //    poll via `ucsiTick`, and complete `GET_CONNECTOR_STATUS -> ACK_CC_CI` without stranding
    //    `changePending == true` with `ucsiNeedsTick == false`!
    {
        UcsiSm busySm = {};
        busySm.state = kUcsiReady;
        busySm.version = 0x0210u;
        busySm.bufBytes = kUcsiV2BufBytes;
        busySm.statusValid = true;
        busySm.everSampledStatus = true;
        busySm.lastKnownConnected = false;
        busySm.conn = decodeConnectorStatus(0x00005844u, 0u);

        uint8_t nPkt[kUcsiNotifyBytes] = {};
        putLe32(nPkt + 0, kOwnerUcsi);
        putLe32(nPkt + 4, 2u);
        putLe32(nPkt + 8, kUcsiOpNotify);
        putLe32(nPkt + 12, 1u << 1);
        CHECK(ucsiReceive(&busySm, nPkt, sizeof(nPkt), tx) == 12u);
        CHECK(busySm.notifyReadPending && busySm.changePending && !ucsiCanIssueRoleCmd(busySm));

        // 1st read returns `kCciBusy`: must stay `notifyReadPending && polling && ucsiNeedsTick`!
        makeReadResp(rx, kCciBusy);
        CHECK(ucsiReceive(&busySm, rx, kUcsiV2MsgBytes, tx) == 0u);
        CHECK(busySm.state == kUcsiReady && busySm.notifyReadPending && busySm.polling &&
              busySm.changePending && ucsiNeedsTick(busySm));
        CHECK(ucsiTick(&busySm, tx) == 12u);

        // 2nd read is a truncated 543-byte V2 reply (`kUcsiV2MsgBytes - 1`): `strictReply` MUST reject
        // it into `ucsiBadReply` without dropping `notifyReadPending` or `ucsiNeedsTick`!
        makeReadResp(rx, 1u << 1);
        CHECK(ucsiReceive(&busySm, rx, kUcsiV2MsgBytes - 1u, tx) == 0u);
        CHECK(busySm.errors == 1u && busySm.notifyReadPending && busySm.polling &&
              busySm.changePending && ucsiNeedsTick(busySm));
        CHECK(ucsiTick(&busySm, tx) == 12u);

        // 3rd read returns valid `CCI = (1 << 1)`: issues `GET_CONNECTOR_STATUS` and completes cleanly!
        CHECK(ucsiReceive(&busySm, rx, kUcsiV2MsgBytes, tx) == kUcsiV2MsgBytes);
        CHECK(busySm.state == kUcsiAskStatus && !busySm.notifyReadPending && busySm.changeRead && !busySm.changePending);
        makeWriteAck(0u); CHECK(ucsiReceive(&busySm, rx, kUcsiWriteAckBytes, tx) == 12u);
        makeReadResp(rx, kSm8845pStatusCci, 0x200b4844u, 0u);
        CHECK(ucsiReceive(&busySm, rx, kUcsiV2MsgBytes, tx) == kUcsiV2MsgBytes);
        makeWriteAck(0u); CHECK(ucsiReceive(&busySm, rx, kUcsiWriteAckBytes, tx) == 12u);
        makeReadResp(rx, kCciAckComp); CHECK(ucsiReceive(&busySm, rx, kUcsiV2MsgBytes, tx) == kUcsiV2MsgBytes);
        makeWriteAck(0u); CHECK(ucsiReceive(&busySm, rx, kUcsiWriteAckBytes, tx) == 12u);
        makeReadResp(rx, kCciAckComp); CHECK(ucsiReceive(&busySm, rx, kUcsiV2MsgBytes, tx) == 0u);
        CHECK(busySm.state == kUcsiReady && !ucsiNeedsTick(busySm) && ucsiCanIssueRoleCmd(busySm));

        // Also verify `kUcsiOpNotify(cci = 0)` -> `kCciBusy` -> `CCI = 0` clears `polling = false` cleanly:
        putLe32(nPkt + 12, 0u);
        CHECK(ucsiReceive(&busySm, nPkt, sizeof(nPkt), tx) == 12u);
        makeReadResp(rx, kCciBusy);
        CHECK(ucsiReceive(&busySm, rx, kUcsiV2MsgBytes, tx) == 0u && busySm.polling && ucsiNeedsTick(busySm));
        CHECK(ucsiTick(&busySm, tx) == 12u);
        makeReadResp(rx, 0u);
        CHECK(ucsiReceive(&busySm, rx, kUcsiV2MsgBytes, tx) == 0u);
        CHECK(!busySm.notifyReadPending && !busySm.polling && !ucsiNeedsTick(busySm));
    }

    // 8. `[OPEN-2]` regression: `ucsiTrackStable` MUST NOT wipe `restarts = 0` at `+5000 ms` while
    //    `notifyReadPending` is hung in `kUcsiReady` (expiring on tick 251 = `5020 ms`), preserving
    //    automatic backoff recovery!
    {
        UcsiSm hungNotif = {};
        hungNotif.state = kUcsiReady;
        hungNotif.version = 0x0210u;
        hungNotif.bufBytes = kUcsiV2BufBytes;
        hungNotif.statusValid = true;
        hungNotif.restarts = 2u;
        hungNotif.validSinceMs = 1000ULL;
        hungNotif.conn = decodeConnectorStatus(0x200b0844u, 0u);

        uint8_t nPkt[kUcsiNotifyBytes] = {};
        putLe32(nPkt + 0, kOwnerUcsi);
        putLe32(nPkt + 4, 2u);
        putLe32(nPkt + 8, kUcsiOpNotify);
        putLe32(nPkt + 12, 1u << 1);
        CHECK(ucsiReceive(&hungNotif, nPkt, sizeof(nPkt), tx) == 12u);

        uint64_t tMs = 1500ULL;
        while (hungNotif.state != kUcsiFailed) {
            CHECK(ucsiNeedsTick(hungNotif));
            tMs += ucsiPollDelayMs(hungNotif);
            ucsiTrackStable(&hungNotif, tMs);
            (void)ucsiTick(&hungNotif, tx);
            ucsiTrackStable(&hungNotif, tMs);
        }
        CHECK(tMs >= 6520ULL);
        CHECK(hungNotif.state == kUcsiFailed && hungNotif.restarts == 2u && hungNotif.restartPending);
        CHECK(ucsiPollDelayMs(hungNotif) == 4000u);
    }

    // 9. `[OPEN-3]` regression: unplugging a `hostSeenForAttach == true` Mac (or `firedForAttach == true`
    //    partner) and plugging an LG UltraFine 4K monitor while UCSI is in `kUcsiFailed` backoff MUST
    //    advance `attachSeq` once `kUcsiAskStatus` samples the new monitor, clearing the old device's latch!
    {
        UcsiSm swapFailed = {};
        swapFailed.state = kUcsiFailed;
        swapFailed.version = 0x0210u;
        swapFailed.bufBytes = kUcsiV2BufBytes;
        swapFailed.statusValid = false;
        swapFailed.everSampledStatus = true;
        swapFailed.lastKnownConnected = true;
        swapFailed.attachSeq = 4u;

        AutoUorGate swapGate = {};
        swapGate.hostSeenForAttach = true;
        swapGate.hostAttachSeq = 4u;
        swapGate.firedForAttach = true;
        swapGate.firedAttachSeq = 4u;

        // Cable swap during `kUcsiFailed` backoff emits `kUcsiOpNotify(cci = 1 << 1)`:
        uint8_t nPkt[kUcsiNotifyBytes] = {};
        putLe32(nPkt + 0, kOwnerUcsi);
        putLe32(nPkt + 4, 2u);
        putLe32(nPkt + 8, kUcsiOpNotify);
        putLe32(nPkt + 12, 1u << 1);
        CHECK(ucsiReceive(&swapFailed, nPkt, sizeof(nPkt), tx) == 0u);
        CHECK(swapFailed.restartPending && swapFailed.connectorChangedWhileInvalid);

        // Backoff timer fires `ucsiTick -> ucsiRestart`, preserving `connectorChangedWhileInvalid`:
        CHECK(ucsiTick(&swapFailed, tx) == 12u && swapFailed.state == kUcsiFirstRead);
        CHECK(swapFailed.connectorChangedWhileInvalid);

        // Fast-forward init to `kUcsiAskStatus`, where the newly plugged LG UltraFine 4K (`0x200b0844` or `0x200b4844`) is sampled:
        swapFailed.version = 0x0210u;
        swapFailed.bufBytes = kUcsiV2BufBytes;
        (void)ucsiIssue(&swapFailed, kUcsiAskStatus, tx, kUcsiCmdGetConnStat);
        makeReadResp(rx, kSm8845pStatusCci, 0x200b0844u, 0u); // even if PPM cleared connectChange bit!
        CHECK(ucsiReceive(&swapFailed, rx, kUcsiV2MsgBytes, tx) == kUcsiV2MsgBytes);
        CHECK(swapFailed.attachSeq == 5u && !swapFailed.connectorChangedWhileInvalid);
        makeWriteAck(0u); CHECK(ucsiReceive(&swapFailed, rx, kUcsiWriteAckBytes, tx) == 12u);
        makeReadResp(rx, kCciAckComp); CHECK(ucsiReceive(&swapFailed, rx, kUcsiV2MsgBytes, tx) == 0u);
        CHECK(swapFailed.state == kUcsiReady);

        // `AutoUorGate` MUST drop the old Mac's `attachSeq=4` latch, arm on `attachSeq=5`, and fire `SET_UOR(DFP)`!
        CHECK(autoUorStep(&swapGate, true, false, false, false, false, swapFailed, 20000ULL) == 1);
        CHECK(!swapGate.hostSeenForAttach && !swapGate.firedForAttach);
        CHECK(autoUorStep(&swapGate, true, false, false, false, false, swapFailed, 20800ULL) == 2);
    }
}

static void testConnectorStatusReplies() {
    uint8_t rx[kPmicGlinkMaxMsg], tx[kPmicGlinkMaxMsg];
    auto accepted = [&](uint32_t cci, uint32_t bytes = kUcsiV2MsgBytes) {
        UcsiSm s{};
        s.state = kUcsiAskStatus;
        s.version = 0x0210u;
        s.bufBytes = kUcsiV2BufBytes;
        makeReadResp(rx, cci);
        const auto n = ucsiReceive(&s, rx, bytes, tx);
        return n == kUcsiV2MsgBytes && s.state == kUcsiAckStatus && s.statusValid;
    };
    CHECK(accepted(kSm8845pStatusCci));
    CHECK(accepted(kFullStatusCci));
    for (uint32_t length = 0; length < 18u; ++length)
        CHECK(!accepted(kCciCmdComp | (length << 8)));
    for (uint32_t bit : {kCciNotSupported, kCciCancelComp, kCciBusy, kCciError, kCciResetComp, kCciAckComp})
        CHECK(!accepted(kSm8845pStatusCci | bit));
    CHECK(!accepted(kSm8845pStatusCci, kUcsiV2MsgBytes - 1));
    CHECK(!accepted(kSm8845pStatusCci, kUcsiV1MsgBytes));
    CHECK(!accepted(kSm8845pStatusCci, kUcsiV1MsgBytes - 1));

    UcsiReadReply r{};
    r.valid = true;
    for (uint16_t version : {0x0110u, 0x0120u, 0x0200u}) {
        r.version = version;
        r.bufBytes = ucsiBufBytesForVersion(version);
        r.cci = kCciCmdComp | ((version == 0x0110u ? 9u : 11u) << 8);
        CHECK(completeConnectorSample(version, r));
        r.cci -= 1u << 8;
        CHECK(!completeConnectorSample(version, r));
    }
}

int main() {
    testConnectorStatusReplies();
    testRepeaterTables();
    testUcsiWireAndStockVectors();
    testUcsiStateMachine(kSm8845pStatusCci);
    testUcsiStateMachine(kFullStatusCci);
    testAltmode();
    testHostGateAndInterlocks();
    testInitDeadline();
    testSmmuPlanAndTable();
    testBatterySleepPoll();
    testOtgVbusPolicyAndPackets();
    testPoweredPdDockCableLiveAndInterlock();
    testUcsiSetUorAndAutoUorGate();
    std::printf("usb_host_test: ALL PASS (12/12 suites)\n");
    return 0;
}
