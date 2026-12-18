// RtpAudioQueue under reordering (backlog commonc-audio-reorder-tolerance,
// upstream-fix/audio-reorder-tolerance). Drives the production queue the way
// AudioStream.c does, with a fake clock, real Opus-sized payloads and real
// Reed-Solomon parity, and checks what the decoder would get: which sequence
// numbers, which ones as loss-concealment placeholders, and the FEC stats.
//
// LC_DEBUG enables the queue's own invariant checks (validateFecBlockState).
// LC_FUZZING keeps its debug-only FEC validation mode (a random synthetic drop
// that needs one shard more) out of the way, so the counts are deterministic.
#ifndef LC_DEBUG
#define LC_DEBUG
#endif
#ifndef LC_FUZZING
#define LC_FUZZING
#endif
#define PltGetMicroseconds testNowUs
#include "../src/RtpAudioQueue.c"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t nowUs;
uint64_t testNowUs(void) { return nowUs; }

#define PAYLOAD 32
#define LOST (-1)

static RTP_AUDIO_QUEUE queue;
static int out[256];
static int outCount;
static int failures;

static void expect(int cond, const char* what, int line) {
    if (!cond) {
        fprintf(stderr, "FAIL line %d: %s\n", line, what);
        failures++;
    }
}
#define EXPECT(cond) expect((cond), #cond, __LINE__)

static uint8_t payloadByte(uint16_t seq, int i) {
    return (uint8_t)(seq * 31 + i * 7 + 1);
}

static void record(PRTP_PACKET packet, uint16_t length) {
    if (length == 0) {
        out[outCount++] = LOST;
        return;
    }
    EXPECT(length == sizeof(RTP_PACKET) + PAYLOAD);
    // Recovered or not, the decoder must get the host's exact payload
    const uint8_t* data = (const uint8_t*)(packet + 1);
    for (int i = 0; i < PAYLOAD; i++) {
        if (data[i] != payloadByte(packet->sequenceNumber, i)) {
            EXPECT(!"payload mismatch");
            break;
        }
    }
    out[outCount++] = packet->sequenceNumber;
}

// What AudioReceiveThreadProc() does with RtpaAddPacket()'s result
static void deliver(PRTP_PACKET packet, uint16_t length) {
    int status = RtpaAddPacket(&queue, packet, length);
    if (RTPQ_HANDLE_NOW(status)) {
        record(packet, length);
    }
    else if (RTPQ_PACKET_READY(status)) {
        PRTP_PACKET queued;
        uint16_t queuedLength;
        while ((queued = RtpaGetQueuedPacket(&queue, 0, &queuedLength)) != NULL) {
            record(queued, queuedLength);
            free(queued);
        }
    }
}

static void buildData(uint16_t seq, uint8_t* buf) {
    PRTP_PACKET rtp = (PRTP_PACKET)buf;
    rtp->header = 0x80;
    rtp->packetType = RTP_PAYLOAD_TYPE_AUDIO;
    rtp->sequenceNumber = seq;
    rtp->timestamp = (uint32_t)seq * 5;
    rtp->ssrc = 0;
    for (int i = 0; i < PAYLOAD; i++) {
        buf[sizeof(RTP_PACKET) + i] = payloadByte(seq, i);
    }
}

static void data(uint16_t seq) {
    uint8_t buf[sizeof(RTP_PACKET) + PAYLOAD];
    buildData(seq, buf);
    deliver((PRTP_PACKET)buf, sizeof(buf));
}

// FEC shard 'index' of the block starting at 'base', computed like the host does
static void fec(uint16_t base, uint8_t index) {
    uint8_t dataBufs[RTPA_DATA_SHARDS][sizeof(RTP_PACKET) + PAYLOAD];
    uint8_t parity[RTPA_FEC_SHARDS][PAYLOAD];
    uint8_t* shards[RTPA_TOTAL_SHARDS];
    for (int i = 0; i < RTPA_DATA_SHARDS; i++) {
        buildData((uint16_t)(base + i), dataBufs[i]);
        shards[i] = dataBufs[i] + sizeof(RTP_PACKET);
    }
    for (int i = 0; i < RTPA_FEC_SHARDS; i++) {
        shards[RTPA_DATA_SHARDS + i] = parity[i];
    }
    reed_solomon_encode(queue.rs, shards, RTPA_TOTAL_SHARDS, PAYLOAD);

    uint8_t buf[sizeof(RTP_PACKET) + sizeof(AUDIO_FEC_HEADER) + PAYLOAD];
    PRTP_PACKET rtp = (PRTP_PACKET)buf;
    rtp->header = 0x80;
    rtp->packetType = RTP_PAYLOAD_TYPE_FEC;
    rtp->sequenceNumber = 0;
    rtp->timestamp = 0;
    rtp->ssrc = 0;
    PAUDIO_FEC_HEADER fecHeader = (PAUDIO_FEC_HEADER)(rtp + 1);
    fecHeader->fecShardIndex = index;
    fecHeader->payloadType = RTP_PAYLOAD_TYPE_AUDIO;
    fecHeader->baseSequenceNumber = BE16(base);
    fecHeader->baseTimestamp = BE32((uint32_t)base * 5);
    fecHeader->ssrc = 0;
    memcpy(fecHeader + 1, parity[index], PAYLOAD);
    deliver(rtp, sizeof(buf));
}

static void at(uint64_t ms) {
    nowUs = 1000000 + ms * 1000;
}

// A fresh queue, synchronized to start at sequence number 8 (block 8-11).
// With 'oos', the host has already sent out-of-sequence audio (a late
// packet of the completed block 4-7), so the queue waits for reordered data.
static void start(bool oos) {
    RtpaInitializeQueue(&queue);
    outCount = 0;
    at(0);
    data(0); // synchronizes: the first full block is 4-7
    for (uint16_t s = 4; s < 8; s++) {
        data(s);
    }
    if (oos) {
        data(5);
        EXPECT(queue.receivedOosData);
    }
    EXPECT(!queue.receivedOosData == !oos);
    EXPECT(outCount == 4);
    outCount = 0;
}

static int failedBlocks(void) {
    return (int)atomic_load(&queue.stats.packetCountFecFailed);
}

static int recoveredShards(void) {
    return (int)atomic_load(&queue.stats.packetCountFecRecovered);
}

static bool outIs(const int* expected, int count) {
    if (outCount != count) {
        return false;
    }
    for (int i = 0; i < count; i++) {
        if (out[i] != expected[i]) {
            return false;
        }
    }
    return true;
}
#define OUT_IS(...) do { \
        static const int e_[] = { __VA_ARGS__ }; \
        if (!outIs(e_, (int)(sizeof(e_) / sizeof(e_[0])))) { \
            fprintf(stderr, "  got:"); \
            for (int i_ = 0; i_ < outCount; i_++) fprintf(stderr, " %d", out[i_]); \
            fprintf(stderr, "\n"); \
            EXPECT(!"output is " #__VA_ARGS__); \
        } \
    } while (0)

static void testInOrder(void) {
    start(false);
    for (uint16_t s = 8; s < 16; s++) {
        at(s * 5);
        data(s);
        if (s % 4 == 3) {
            fec((uint16_t)(s - 3), 0);
            fec((uint16_t)(s - 3), 1);
        }
    }
    OUT_IS(8, 9, 10, 11, 12, 13, 14, 15);
    EXPECT(failedBlocks() == 0);
    EXPECT(recoveredShards() == 0);
    EXPECT(!queue.receivedOosData);
    RtpaCleanupQueue(&queue);
}

// The in-order packet that makes a block recoverable must not bypass FEC
// recovery (it used to take the fast path, and the block was then given up).
static void testLateInOrderPacketCompletesBlock(void) {
    start(false);
    at(10);
    data(9);
    data(10);
    fec(8, 0);
    // 11 is lost; 8 arrives last and makes 3 data + 1 FEC shards
    at(12);
    data(8);
    OUT_IS(8, 9, 10, 11);
    EXPECT(recoveredShards() == 1);
    at(20);
    data(12);
    OUT_IS(8, 9, 10, 11, 12);
    EXPECT(failedBlocks() == 0);
    RtpaCleanupQueue(&queue);
}

// In-block reordering is handed out in order, and only after the gap fills
static void testInBlockReorder(void) {
    start(false);
    at(40);
    data(8);
    data(10);
    data(9);
    data(11);
    OUT_IS(8, 9, 10, 11);
    EXPECT(failedBlocks() == 0);
    RtpaCleanupQueue(&queue);
}

// Without OOS history, a missing shard is given up as soon as the next block
// starts and a missing block is skipped at once (unchanged upstream behaviour).
static void testNoOosGivesUpAtOnce(void) {
    start(false);
    at(40);
    data(8);
    data(9);
    data(10);
    at(60);
    data(12);
    OUT_IS(8, 9, 10, LOST, 12);
    EXPECT(failedBlocks() == 1);

    // Block 16-19 never arrives: skipped without placeholders
    at(70);
    data(13);
    data(14);
    data(15);
    at(80);
    data(20);
    OUT_IS(8, 9, 10, LOST, 12, 13, 14, 15, 20);
    RtpaCleanupQueue(&queue);
}

// The first packet of a block overtook the rest of it. The wait must count
// from when the block should be complete, not from that early packet.
static void testEarlyFirstPacketOfBlock(void) {
    start(true);
    at(40);
    data(9); // early
    at(60);
    data(12); // next block begins; block 8 due at max(40 + 20, 60)
    at(66);
    data(13);
    at(68);
    data(8);
    data(10);
    data(11);
    OUT_IS(8, 9, 10, 11, 12, 13);
    EXPECT(failedBlocks() == 0);
    RtpaCleanupQueue(&queue);
}

// A packet of the next block overtook all packets of the block we wait for
static void testWholeBlockOvertaken(void) {
    start(true);
    at(40);
    data(12); // early: block 8 not seen yet
    at(45);
    data(8);
    at(48);
    data(9);
    data(10);
    data(11);
    data(13);
    OUT_IS(8, 9, 10, 11, 12, 13);
    EXPECT(failedBlocks() == 0);
    RtpaCleanupQueue(&queue);
}

// In OOS mode a block that is really lost is still skipped, after the wait
static void testOosLostBlockSkippedAfterWait(void) {
    start(true);
    at(40);
    data(12);
    at(40 + RTPQ_OOS_WAIT_TIME_MS);
    data(13);
    EXPECT(outCount == 0);
    at(41 + RTPQ_OOS_WAIT_TIME_MS);
    data(14);
    OUT_IS(12, 13, 14);
    EXPECT(failedBlocks() == 0);
    RtpaCleanupQueue(&queue);
}

// In OOS mode a missing shard is given up once the wait after the due time ends
static void testOosLostShardGivenUpAfterWait(void) {
    start(true);
    at(40);
    data(8);
    data(9);
    data(10);
    at(60);
    data(12); // due at max(40 + 20, 60) = 60
    at(60 + RTPQ_OOS_WAIT_TIME_MS);
    data(13);
    OUT_IS(8, 9, 10);
    EXPECT(failedBlocks() == 0);
    at(61 + RTPQ_OOS_WAIT_TIME_MS);
    data(14);
    OUT_IS(8, 9, 10, LOST, 12, 13, 14);
    EXPECT(failedBlocks() == 1);

    // The late packet is dropped and keeps OOS mode on
    data(11);
    OUT_IS(8, 9, 10, LOST, 12, 13, 14);
    EXPECT(queue.receivedOosData);
    RtpaCleanupQueue(&queue);
}

// A late FEC shard within the wait recovers the block
static void testOosLateFecRecovers(void) {
    start(true);
    at(40);
    data(8);
    data(10);
    data(11);
    at(60);
    data(12);
    at(65);
    fec(8, 1);
    OUT_IS(8, 9, 10, 11, 12);
    EXPECT(recoveredShards() == 1);
    EXPECT(failedBlocks() == 0);
    RtpaCleanupQueue(&queue);
}

int main(void) {
    AudioPacketDuration = 5;

    testInOrder();
    testLateInOrderPacketCompletesBlock();
    testInBlockReorder();
    testNoOosGivesUpAtOnce();
    testEarlyFirstPacketOfBlock();
    testWholeBlockOvertaken();
    testOosLostBlockSkippedAfterWait();
    testOosLostShardGivenUpAfterWait();
    testOosLateFecRecovers();

    if (failures != 0) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    printf("rtp_audio_queue: all tests passed\n");
    return 0;
}
