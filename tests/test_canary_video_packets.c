// End-to-end depacketizer coverage for the Vibeshine canary video wire format.
//
// The host side below reproduces Vibeshine canary 55001b69a src/stream.cpp
// (videoBroadcastThread) byte for byte: the 8-byte short frame header plus the
// optional u64 LE capture timestamp (x-ml-video.captureTiming), lastPayloadLen
// and PyroWave critical-packet math, concat_and_insert() of 32-byte packet
// headers, the FEC block split (standard codecs and PyroWave's critical-block
// plan), fec::encode() zero padding and Reed-Solomon parity, and the header
// fields stamped before and after encoding. It also models the host's optional
// `packetsize` cap, which silently sends smaller packets than the client asked
// for. The client side drives the production RtpVideoQueue and depacketizer
// exactly like VideoStream.c does and checks each delivered decode unit.
#define connectionDetectedFrameLoss testFrameLoss
#define connectionReceivedCompleteFrame testCompleteFrame
#define notifyKeyFrameReceived testKeyFrame
#define LiGetCurrentHostDisplayHdrMode testHdrMode
#define LiRequestIdrFrame testRequestIdr
#define connectionSawFrame testSawFrame
#define connectionSendFrameFecStatus testFecStatus
#define isReferenceFrameInvalidationEnabled testRfiEnabled
#include "../src/RtpVideoQueue.c"
#include "../src/VideoDepacketizer.c"
#include "../src/CaptureClock.h"
#include <stdarg.h>
#include <stdio.h>

static int framesLost, idrRequests;
void testFrameLoss(uint32_t start, uint32_t end) { (void)start; (void)end; ++framesLost; }
void testCompleteFrame(uint32_t frame, bool ltr) { (void)frame; (void)ltr; }
void testKeyFrame(void) {}
bool testHdrMode(void) { return false; }
void testRequestIdr(void) { ++idrRequests; }
void testSawFrame(uint32_t frameIndex) { (void)frameIndex; }
void testFecStatus(PSS_FRAME_FEC_STATUS fecStatus) { (void)fecStatus; }
static bool rfiEnabled;
bool testRfiEnabled(void) { return rfiEnabled; }

static int unrecoverableFrames;
static void logMessage(const char* format, ...) {
    if (strncmp(format, "Unrecoverable frame", 19) == 0) {
        ++unrecoverableFrames;
    }
    if (getenv("CANARY_TEST_VERBOSE")) {
        va_list args;
        va_start(args, format);
        vfprintf(stderr, format, args);
        va_end(args);
    }
}

static int failures;
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s [%s]\n", __FILE__, __LINE__, #x, scenario); ++failures; return; } } while (0)
static const char* scenario = "";

// ---------------------------------------------------------------------------
// Host (Vibeshine canary) packetizer
// ---------------------------------------------------------------------------
#define RAW_HEADER_SIZE (MAX_RTP_HEADER_SIZE + (int)sizeof(NV_VIDEO_PACKET)) // video_packet_raw_t
#define DATA_SHARDS_MAX 255
#define MAX_FEC_BLOCKS 4
#define MAX_WIRE_PACKETS 1400

typedef struct {
    int packetSize;      // session->config.packetsize after the host's optional cap
    bool captureTiming;  // session->config.capture_timing
    bool pyrowave;
    int fecPercentage;   // config::stream.fec_percentage (H.264/AV1) or pyrowave_critical_fec_percentage
    int minParity;       // x-nv-vqos[0].fec.minRequiredFecPackets
    uint32_t frameIndex;
    uint32_t lowseq;
    uint32_t rtpTimestamp;
} HOST;

typedef struct {
    uint8_t* data;
    int length;
    bool parity;
    int block;
    int shard;       // data shard index, or PARITY(n) for the block's nth parity shard
} WIRE_PACKET;

#define PARITY(n) (1000 + (n))

static WIRE_PACKET wire[MAX_WIRE_PACKETS];
static int wireCount;

typedef struct {
    size_t dataShards;
    int fecPercentage;
} FEC_BLOCK;

static size_t parityShards(size_t dataShards, int fecPercentage, size_t minParity) {
    if (fecPercentage <= 0) {
        return 0;
    }
    size_t parity = (dataShards * (size_t)fecPercentage + 99) / 100;
    return parity < minParity ? minParity : parity;
}

// pyrowave::policy::plan_fec_blocks() without the optional detail budget
static int planPyroWaveBlocks(size_t total, size_t critical, int pct, size_t minParity, FEC_BLOCK* blocks) {
    int count = 0;
    size_t maxBlocks = MAX_FEC_BLOCKS;
    size_t start = 0;
    if (critical > total) {
        critical = total;
    }
    if (critical != 0 && pct > 0 && critical + parityShards(critical, pct, minParity) <= 255) {
        blocks[count++] = (FEC_BLOCK){critical, pct};
        maxBlocks = MAX_FEC_BLOCKS - 1;
        start = critical;
    }
    if (total > start) {
        size_t shards = total - start;
        size_t n = (shards + 254) / 255;
        if (n < 1) n = 1;
        if (n > maxBlocks) n = maxBlocks;
        size_t perBlock = (shards + n - 1) / n;
        for (size_t i = 0; i < n; i++) {
            blocks[count++] = (FEC_BLOCK){i + 1 < n ? perBlock : shards - perBlock * (n - 1), 0};
        }
    }
    return count;
}

static uint32_t readU32(const uint8_t* p) {
    return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24);
}

// pyrowave::policy::record_start_shards() (non-padding records only)
static void recordStartShards(const uint8_t* frame, size_t size, size_t shardPayload, size_t headerBytes,
                              bool* starts, size_t startCount) {
    memset(starts, 0, startCount * sizeof(bool));
    for (size_t position = 0; position < size;) {
        if ((position + headerBytes) % shardPayload == 0 || position == 0) {
            starts[(position + headerBytes) / shardPayload] = true;
        }
        uint32_t word0 = readU32(frame + position);
        size_t bytes = (word0 >> 31) ? 8 : ((word0 >> 16) & 0xfff) * 4;
        position += bytes;
    }
}

static void putLe16(uint8_t* p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }

static void hostSendFrame(HOST* h, const uint8_t* frame, size_t size, uint8_t frameType,
                          uint16_t latency, uint64_t captureUs, size_t criticalBytes) {
    const size_t headerSize = 8 + (h->captureTiming ? 8 : 0);
    const size_t blocksize = (size_t)h->packetSize + MAX_RTP_HEADER_SIZE;
    const size_t payloadBlocksize = blocksize - RAW_HEADER_SIZE;
    uint8_t header[16] = {0};

    header[0] = 0x01;
    putLe16(&header[1], latency);
    header[3] = frameType;
    uint16_t lastPayloadLen = (uint16_t)((size + headerSize) % (h->packetSize - sizeof(NV_VIDEO_PACKET)));
    if (lastPayloadLen == 0) {
        lastPayloadLen = (uint16_t)(h->packetSize - sizeof(NV_VIDEO_PACKET));
    }
    putLe16(&header[4], lastPayloadLen);

    const size_t totalShards = (headerSize + size + payloadBlocksize - 1) / payloadBlocksize;
    size_t criticalShards = 0;
    if (h->pyrowave && criticalBytes) {
        criticalShards = (headerSize + criticalBytes + payloadBlocksize - 1) / payloadBlocksize;
        if (criticalShards > totalShards) criticalShards = totalShards;
    }
    putLe16(&header[6], (uint16_t)criticalShards);
    if (h->captureTiming) {
        for (int i = 0; i < 8; i++) header[8 + i] = (uint8_t)(captureUs >> (8 * i));
    }

    // concat_and_insert(sizeof(video_packet_raw_t), payload_blocksize, header, frame).
    // The final shard is zero-padded to blocksize by fec::encode().
    const size_t joinedSize = headerSize + size;
    const size_t payloadSize = joinedSize + totalShards * RAW_HEADER_SIZE;
    uint8_t* joined = malloc(joinedSize);
    uint8_t* payload = calloc(totalShards, blocksize);
    memcpy(joined, header, headerSize);
    memcpy(joined + headerSize, frame, size);
    for (size_t i = 0; i < totalShards; i++) {
        size_t count = joinedSize - i * payloadBlocksize;
        if (count > payloadBlocksize) count = payloadBlocksize;
        memcpy(payload + i * blocksize + RAW_HEADER_SIZE, joined + i * payloadBlocksize, count);
    }
    free(joined);

    FEC_BLOCK blocks[MAX_FEC_BLOCKS];
    size_t blockOffsets[MAX_FEC_BLOCKS + 1];
    int blockCount;
    size_t minParity = (size_t)h->minParity;
    if (h->pyrowave) {
        if (minParity < 2) minParity = 2;
        blockCount = planPyroWaveBlocks(totalShards, criticalShards, h->fecPercentage, minParity, blocks);
        size_t offset = 0;
        for (int i = 0; i < blockCount; i++) {
            blockOffsets[i] = offset;
            offset += blocks[i].dataShards * blocksize;
        }
        blockOffsets[blockCount] = payloadSize;
    }
    else {
        int pct = h->fecPercentage;
        size_t maxData = (size_t)((DATA_SHARDS_MAX * 100) / (100 + pct)) * blocksize;
        size_t needed = (payloadSize + maxData - 1) / maxData;
        if (needed > MAX_FEC_BLOCKS) {
            pct = 0;
            needed = MAX_FEC_BLOCKS;
        }
        size_t aligned = ((payloadSize / needed + blocksize - 1) / blocksize) * blocksize;
        blockCount = (int)needed;
        for (int i = 0; i < blockCount; i++) {
            blockOffsets[i] = i * aligned;
            blocks[i].fecPercentage = pct;
        }
        blockOffsets[blockCount] = payloadSize;
    }

    bool starts[1100];
    if (criticalShards) {
        recordStartShards(frame, size, payloadBlocksize, headerSize, starts, totalShards);
    }
    else {
        memset(starts, 0, sizeof(starts));
    }

    size_t blockFirstShard = 0;
    for (int b = 0; b < blockCount; b++) {
        size_t blockBytes = blockOffsets[b + 1] - blockOffsets[b];
        size_t packets = (blockBytes + blocksize - 1) / blocksize;
        uint8_t* base = payload + blockOffsets[b];

        for (size_t x = 0; x < packets; x++) {
            PNV_VIDEO_PACKET nv = (PNV_VIDEO_PACKET)(base + x * blocksize + MAX_RTP_HEADER_SIZE);
            nv->frameIndex = h->frameIndex;
            nv->streamPacketIndex = (uint32_t)(h->lowseq + x) << 8;
            nv->multiFecFlags = 0x10;
            nv->multiFecBlocks = (uint8_t)((b << 4) | ((blockCount - 1) << 6));
            nv->flags = FLAG_CONTAINS_PIC_DATA;
            if (x == 0) nv->flags |= FLAG_SOF;
            if (blockFirstShard + x < totalShards && starts[blockFirstShard + x]) {
                nv->extraFlags |= NV_VIDEO_PACKET_EXTRA_FLAG_PYROWAVE_RECORD_START;
            }
            if (x == packets - 1) nv->flags |= FLAG_EOF;
        }

        // fec::encode()
        size_t dataShards = packets;
        int pct = blocks[b].fecPercentage;
        size_t parity = (dataShards * pct + 99) / 100;
        if (parity < minParity && pct != 0) {
            parity = minParity;
            pct = (int)((100 * parity) / dataShards);
        }
        size_t shardCount = dataShards + parity;
        uint8_t** shards = calloc(shardCount, sizeof(uint8_t*));
        for (size_t x = 0; x < dataShards; x++) shards[x] = base + x * blocksize;
        for (size_t x = 0; x < parity; x++) shards[dataShards + x] = calloc(1, blocksize);
        if (pct != 0) {
            reed_solomon* rs = reed_solomon_new((int)dataShards, (int)parity);
            reed_solomon_encode(rs, shards, (int)shardCount, (int)blocksize);
            reed_solomon_release(rs);
        }

        for (size_t x = 0; x < shardCount; x++) {
            uint8_t* raw = shards[x];
            PNV_VIDEO_PACKET nv = (PNV_VIDEO_PACKET)(raw + MAX_RTP_HEADER_SIZE);
            nv->fecInfo = (uint32_t)(x << 12 | dataShards << 22 | (size_t)pct << 4);
            raw[0] = 0x80 | FLAG_EXTENSION;
            uint16_t seq = (uint16_t)(h->lowseq + x);
            raw[2] = (uint8_t)(seq >> 8); raw[3] = (uint8_t)seq;
            raw[4] = (uint8_t)(h->rtpTimestamp >> 24); raw[5] = (uint8_t)(h->rtpTimestamp >> 16);
            raw[6] = (uint8_t)(h->rtpTimestamp >> 8); raw[7] = (uint8_t)h->rtpTimestamp;
            nv->multiFecBlocks = (uint8_t)((b << 4) | ((blockCount - 1) << 6));
            nv->frameIndex = h->frameIndex;

            WIRE_PACKET* w = &wire[wireCount++];
            w->data = malloc(blocksize);
            memcpy(w->data, raw, blocksize);
            w->length = (int)blocksize;
            w->parity = x >= dataShards;
            w->block = b;
            w->shard = x >= dataShards ? PARITY((int)(x - dataShards)) : (int)x;
        }
        for (size_t x = 0; x < parity; x++) free(shards[dataShards + x]);
        free(shards);
        h->lowseq += (uint32_t)shardCount;
        blockFirstShard += packets;
    }
    free(payload);
    h->frameIndex++;
    h->rtpTimestamp += 1500;
}

// ---------------------------------------------------------------------------
// Client receive path (VideoStream.c VideoReceiveThreadProc)
// ---------------------------------------------------------------------------
static RTP_VIDEO_QUEUE rtpQueue;
// Model the check VideoStream.c makes on the encrypted video header before decryption
static bool encryptedPreDrop;

static void clientReceive(const WIRE_PACKET* w) {
    int decryptedSize = StreamConfig.packetSize + MAX_RTP_HEADER_SIZE;
    if (encryptedPreDrop) {
        uint32_t frameNumber;
        memcpy(&frameNumber, w->data + MAX_RTP_HEADER_SIZE + offsetof(NV_VIDEO_PACKET, frameIndex), sizeof(frameNumber));
        frameNumber = LE32(frameNumber);
        if (frameNumber && frameNumber < RtpvGetCurrentFrameNumber(&rtpQueue) &&
                !RtpvIsSkippedFrame(&rtpQueue, frameNumber)) {
            return;
        }
    }
    char* buffer = malloc(decryptedSize + sizeof(RTPV_QUEUE_ENTRY));
    int length = w->length < decryptedSize ? w->length : decryptedSize; // recvUdpSocket truncates
    memcpy(buffer, w->data, length);
    PRTP_PACKET packet = (PRTP_PACKET)buffer;
    packet->sequenceNumber = BE16(packet->sequenceNumber);
    packet->timestamp = BE32(packet->timestamp);
    packet->ssrc = BE32(packet->ssrc);
    if (RtpvAddPacket(&rtpQueue, packet, length, (PRTPV_QUEUE_ENTRY)&buffer[decryptedSize]) != RTPF_RET_QUEUED) {
        free(buffer);
    }
}

// Lose the given (block, shard) pairs; terminated by block == -1
typedef struct { int block, shard; } LOSS;

static void transmit(const LOSS* losses) {
    for (int i = 0; i < wireCount; i++) {
        bool lost = false;
        for (const LOSS* l = losses; l && l->block >= 0; l++) {
            if (l->block == wire[i].block && l->shard == wire[i].shard) lost = true;
        }
        if (!lost) clientReceive(&wire[i]);
        free(wire[i].data);
    }
    wireCount = 0;
}

static void startClient(int videoFormat, int clientPacketSize, bool captureTiming) {
    memset(&StreamConfig, 0, sizeof(StreamConfig));
    StreamConfig.packetSize = clientPacketSize;
    NegotiatedVideoFormat = videoFormat;
    CaptureTimingEnabled = captureTiming;
    // Vibeshine reports a Sunshine-style negative fourth version component
    AppVersionQuad[0] = 7; AppVersionQuad[1] = 1; AppVersionQuad[2] = 431; AppVersionQuad[3] = -1;
    memset(&VideoCallbacks, 0, sizeof(VideoCallbacks));
    memset(&ListenerCallbacks, 0, sizeof(ListenerCallbacks));
    LiSetLoggingCallback(logMessage);
    framesLost = idrRequests = 0;
    RtpvInitializeQueue(&rtpQueue);
    initializeVideoDepacketizer(clientPacketSize);
}

static void stopClient(void) {
    RtpvCleanupQueue(&rtpQueue);
    stopVideoDepacketizer();
    destroyVideoDepacketizer();
}

static void hostInit(HOST* h, int packetSize, bool captureTiming, bool pyrowave, int fec) {
    memset(h, 0, sizeof(*h));
    h->packetSize = packetSize;
    h->captureTiming = captureTiming;
    h->pyrowave = pyrowave;
    h->fecPercentage = fec;
    h->minParity = 2;
    h->frameIndex = 1;
    h->rtpTimestamp = 90000;
}

// ---------------------------------------------------------------------------
// Frame content
// ---------------------------------------------------------------------------
static uint32_t rngState = 0x12345678;
static uint8_t rngByte(void) {
    rngState = rngState * 1103515245 + 12345;
    return (uint8_t)(1 + (rngState >> 16) % 255); // never zero: trailing padding stays visible
}

static size_t makeH264(uint8_t* out, size_t size, bool idr) {
    static const uint8_t sps[] = {0, 0, 0, 1, 0x67, 0x64, 0x00, 0x28, 0xac, 0xd9};
    static const uint8_t pps[] = {0, 0, 0, 1, 0x68, 0xeb, 0xe3, 0xcb};
    size_t pos = 0;
    if (idr) {
        memcpy(out, sps, sizeof(sps)); pos += sizeof(sps);
        memcpy(out + pos, pps, sizeof(pps)); pos += sizeof(pps);
    }
    out[pos++] = 0; out[pos++] = 0; out[pos++] = 0; out[pos++] = 1;
    out[pos++] = idr ? 0x65 : 0x41;
    while (pos < size) out[pos++] = rngByte();
    return pos;
}

static size_t makeOpaque(uint8_t* out, size_t size) {
    for (size_t i = 0; i < size; i++) out[i] = rngByte();
    return size;
}

// PyroWave record framing: a record's first u32 holds its length in words at
// bits 16..27. Size records so each one starts a shard, as the host encoder
// aligns them to shard payload boundaries after the frame header.
static size_t makePyroWave(uint8_t* out, size_t shardPayload, size_t headerSize, size_t records) {
    size_t pos = 0;
    for (size_t r = 0; r < records; r++) {
        size_t bytes = (r == 0 ? shardPayload - headerSize : shardPayload);
        if (r == records - 1) bytes = 4 * (17 + r % 16); // short final record
        for (size_t i = 0; i < bytes; i++) out[pos + i] = rngByte();
        uint32_t word0 = (uint32_t)(bytes / 4) << 16 | (uint32_t)r;
        out[pos] = (uint8_t)word0; out[pos + 1] = (uint8_t)(word0 >> 8);
        out[pos + 2] = (uint8_t)(word0 >> 16); out[pos + 3] = (uint8_t)(word0 >> 24) & 0x7f;
        pos += bytes;
    }
    return pos;
}

// ---------------------------------------------------------------------------
// Assertions on delivered frames
// ---------------------------------------------------------------------------
typedef struct {
    const uint8_t* frame;
    size_t size;
    uint64_t captureUs;
    uint16_t latency;
    int frameType;
    bool zeroPaddingAllowed;   // H.264/HEVC keep the final shard's FEC padding
    size_t shardPayload;       // host payload_blocksize
    size_t headerSize;
    int criticalPackets;
    const int* lostShards;     // frame-relative data shard indexes delivered as BUFFER_TYPE_LOST, -1 ends
} EXPECT;

static void checkFrame(const EXPECT* e) {
    VIDEO_FRAME_HANDLE handle;
    PDECODE_UNIT du;
    CHECK(LiPollNextVideoFrame(&handle, &du));

    uint8_t* joined = malloc(du->fullLength + 1);
    int length = 0;
    int buffers = 0;
    size_t shardOffset = 0; // offset in the frame (after header) where the current shard starts
    bool ok = true;
    for (PLENTRY entry = du->bufferList; entry != NULL; entry = entry->next, buffers++) {
        memcpy(joined + length, entry->data, entry->length);
        if (e->lostShards) {
            // PyroWave: one buffer per shard; check its length and lost status
            size_t expectedLength = buffers == 0 ? e->shardPayload - e->headerSize : e->shardPayload;
            if (shardOffset + expectedLength > e->size) expectedLength = e->size - shardOffset;
            bool expectLost = false;
            for (const int* l = e->lostShards; *l >= 0; l++) if (*l == buffers) expectLost = true;
            if ((size_t)entry->length != expectedLength) {
                fprintf(stderr, "shard %d: length %d, expected %zu\n", buffers, entry->length, expectedLength);
                ok = false;
            }
            if (expectLost != (entry->bufferType == BUFFER_TYPE_LOST)) {
                fprintf(stderr, "shard %d: buffer type %d\n", buffers, entry->bufferType);
                ok = false;
            }
            if (!expectLost && memcmp(entry->data, e->frame + shardOffset, entry->length) != 0) {
                fprintf(stderr, "shard %d: data mismatch\n", buffers);
                ok = false;
            }
            if (!expectLost && entry->bufferType != BUFFER_TYPE_LOST && e->criticalPackets) {
                // Records were aligned to shard starts: every intact shard starts a record
                if (entry->bufferType != BUFFER_TYPE_RECORD_START) {
                    fprintf(stderr, "shard %d: missing record start\n", buffers);
                    ok = false;
                }
            }
            shardOffset += entry->length;
        }
        length += entry->length;
    }
    CHECK(ok);
    CHECK(length == du->fullLength);
    CHECK(du->captureStartHostUs == e->captureUs);
    CHECK(du->frameHostProcessingLatency == e->latency);
    CHECK(du->frameType == e->frameType);
    CHECK(du->pyrowaveCriticalPackets == e->criticalPackets);
    if (!e->lostShards) {
        if (e->zeroPaddingAllowed) {
            // The frame header is stripped exactly once; only the final shard's
            // FEC padding may follow the frame, and never more than one shard.
            size_t shards = (e->size + e->headerSize + e->shardPayload - 1) / e->shardPayload;
            CHECK((size_t)length == shards * e->shardPayload - e->headerSize);
            for (int i = (int)e->size; i < length; i++) CHECK(joined[i] == 0);
        }
        else {
            CHECK((size_t)length == e->size);
        }
        CHECK(memcmp(joined, e->frame, e->size) == 0);
    }
    else {
        CHECK(shardOffset == e->size);
    }
    free(joined);
    LiCompleteVideoFrame(handle, DR_OK);
}

static void checkNoFrame(void) {
    VIDEO_FRAME_HANDLE handle;
    PDECODE_UNIT du;
    CHECK(!LiPollNextVideoFrame(&handle, &du));
}

// ---------------------------------------------------------------------------
// Scenarios
// ---------------------------------------------------------------------------
static uint8_t frameBuffer[2 * 1024 * 1024];

// H.264: an IDR then P-frames, single and multi FEC block, with recoverable loss
// of first, interior and final data packets and of parity packets.
static void runH264(int clientPacketSize, int hostPacketSize, bool captureTiming, int videoFormat) {
    HOST h;
    const size_t headerSize = captureTiming ? 16 : 8;
    const size_t shardPayload = hostPacketSize - 16;
    hostInit(&h, hostPacketSize, captureTiming, false, 20);
    startClient(videoFormat, clientPacketSize, captureTiming);
    bool h264 = videoFormat & VIDEO_FORMAT_MASK_H264;

    struct { size_t size; bool idr; LOSS losses[6]; } frames[] = {
        {20000, true, {{0, 0}, {0, 3}, {-1, -1}}},               // lose the SOF packet and an interior one
        {shardPayload - headerSize, false, {{-1, -1}}},           // exactly one full shard
        {shardPayload * 7 - headerSize, false, {{0, 6}, {-1, -1}}}, // exact multiple; lose the EOF packet
        {20000, false, {{0, 2}, {0, PARITY(0)}, {-1, -1}}},       // lose a parity packet and a data packet
        {300000, false, {{0, 1}, {1, 0}, {1, 7}, {2, 10}, {-1, -1}}}, // multi-FEC-block frame
        {40, false, {{0, 0}, {-1, -1}}},                          // tiny single-packet frame recovered from parity
    };
    for (size_t i = 0; i < sizeof(frames) / sizeof(frames[0]); i++) {
        size_t size = h264 ? makeH264(frameBuffer, frames[i].size, frames[i].idr) : makeOpaque(frameBuffer, frames[i].size);
        uint64_t capture = captureTiming ? 0x0123456789abcdefULL + i * 16667 : 0;
        uint16_t latency = (uint16_t)(37 + i);
        hostSendFrame(&h, frameBuffer, size, frames[i].idr ? 2 : 1, latency, capture, 0);
        transmit(frames[i].losses);
        EXPECT e = {frameBuffer, size, capture, latency, frames[i].idr ? FRAME_TYPE_IDR : FRAME_TYPE_PFRAME,
                    h264, shardPayload, headerSize, 0, NULL};
        checkFrame(&e);
    }

    // Unrecoverable loss (more data packets lost than parity) drops just that frame
    size_t size = h264 ? makeH264(frameBuffer, 6000, false) : makeOpaque(frameBuffer, 6000);
    hostSendFrame(&h, frameBuffer, size, 1, 1, 7, 0);
    LOSS heavy[] = {{0, 0}, {0, 1}, {0, 2}, {0, 3}, {-1, -1}};
    transmit(heavy);
    checkNoFrame();
    size = h264 ? makeH264(frameBuffer, 4000, true) : makeOpaque(frameBuffer, 4000);
    hostSendFrame(&h, frameBuffer, size, 2, 5, captureTiming ? 99 : 0, 0);
    transmit(NULL);
    EXPECT recovered = {frameBuffer, size, captureTiming ? 99 : 0, 5, FRAME_TYPE_IDR, h264, shardPayload, headerSize, 0, NULL};
    checkFrame(&recovered);

    // Capture timestamp 0 means "unavailable" and still occupies the header
    size = h264 ? makeH264(frameBuffer, 3000, false) : makeOpaque(frameBuffer, 3000);
    hostSendFrame(&h, frameBuffer, size, 1, 0, 0, 0);
    transmit(NULL);
    EXPECT zero = {frameBuffer, size, 0, 0, FRAME_TYPE_PFRAME, h264, shardPayload, headerSize, 0, NULL};
    checkFrame(&zero);
    stopClient();
}

// PyroWave record framing: a protected critical block (recoverable loss) and
// unprotected detail blocks whose losses are delivered as BUFFER_TYPE_LOST.
static void runPyroWave(int clientPacketSize, int hostPacketSize, bool captureTiming) {
    HOST h;
    const size_t headerSize = captureTiming ? 16 : 8;
    const size_t shardPayload = hostPacketSize - 16;
    hostInit(&h, hostPacketSize, captureTiming, true, 20);
    startClient(VIDEO_FORMAT_PYROWAVE, clientPacketSize, captureTiming);

    struct { size_t records; size_t criticalShards; LOSS losses[6]; int lost[6]; } frames[] = {
        // Lose the frame's first packet (header and capture time) and recover it
        {40, 6, {{0, 0}, {-1, -1}}, {-1}},
        // Recover an interior critical packet; lose interior and final detail packets
        {60, 8, {{0, 4}, {1, 3}, {1, 51}, {-1, -1}}, {11, 59, -1}},
        // Detail spread over several RS-sized blocks; lose packets in two of them
        {600, 4, {{0, 1}, {1, 0}, {2, 9}, {-1, -1}}, {4, 4 + 199 + 9, -1}},
    };
    for (size_t i = 0; i < sizeof(frames) / sizeof(frames[0]); i++) {
        size_t size = makePyroWave(frameBuffer, shardPayload, headerSize, frames[i].records);
        size_t criticalBytes = frames[i].criticalShards * shardPayload - headerSize;
        uint64_t capture = captureTiming ? 1000000 + i : 0;
        hostSendFrame(&h, frameBuffer, size, 2, (uint16_t)(10 + i), capture, criticalBytes);
        transmit(frames[i].losses);
        if (frames[i].lost[0] >= 0) {
            // A lost final packet leaves the block open; the reassembly deadline
            // (or the next frame) delivers it with zero-filled stand-ins.
            RtpvExpirePendingFrame(&rtpQueue, UINT64_MAX);
        }
        EXPECT e = {frameBuffer, size, capture, (uint16_t)(10 + i), FRAME_TYPE_IDR, false,
                    shardPayload, headerSize, (int)frames[i].criticalShards, frames[i].lost};
        checkFrame(&e);
    }
    stopClient();
}

// ---------------------------------------------------------------------------
// Reordering across frame boundaries (RtpVideoQueue deferred packets)
// ---------------------------------------------------------------------------
#define REORDER_FRAMES 4
static uint8_t reorderFrames[REORDER_FRAMES][400 * 1024];
static size_t reorderSizes[REORDER_FRAMES];
static bool reorderIdr[REORDER_FRAMES];
static int reorderFirst[REORDER_FRAMES + 1]; // wire[] index of each frame's first packet
static int reorderCount;
static bool reorderSent[MAX_WIRE_PACKETS];

static void reorderQueueFrame(HOST* h, size_t size, bool idr) {
    int n = reorderCount++;
    reorderSizes[n] = makeH264(reorderFrames[n], size, idr);
    reorderIdr[n] = idr;
    reorderFirst[n] = wireCount;
    hostSendFrame(h, reorderFrames[n], reorderSizes[n], idr ? 2 : 1, (uint16_t)(50 + n), 0, 0);
    reorderFirst[n + 1] = wireCount;
}

// Packet i of frame f; negative i counts from the frame's last packet (-1)
static void reorderSend(int f, int i) {
    int index = i >= 0 ? reorderFirst[f] + i : reorderFirst[f + 1] + i;
    if (!reorderSent[index]) {
        reorderSent[index] = true;
        clientReceive(&wire[index]);
    }
}

static void reorderLose(int f, int i) {
    reorderSent[i >= 0 ? reorderFirst[f] + i : reorderFirst[f + 1] + i] = true;
}

// The frame's packets that were not sent (or lost) yet, in order
static void reorderSendRest(int f) {
    for (int i = reorderFirst[f]; i < reorderFirst[f + 1]; i++) reorderSend(f, i - reorderFirst[f]);
}

static void reorderCheckFrame(int f, size_t shardPayload) {
    EXPECT e = {reorderFrames[f], reorderSizes[f], 0, (uint16_t)(50 + f),
                reorderIdr[f] ? FRAME_TYPE_IDR : FRAME_TYPE_PFRAME, true, shardPayload, 8, 0, NULL};
    checkFrame(&e);
}

static void reorderEnd(void) {
    for (int i = 0; i < wireCount; i++) free(wire[i].data);
    wireCount = 0;
    reorderCount = 0;
    memset(reorderSent, 0, sizeof(reorderSent));
}

static void runReorder(uint32_t firstSequenceNumber, bool rfi, bool preDrop) {
    HOST h;
    const int packetSize = 1392;
    const size_t shardPayload = packetSize - 16;
    hostInit(&h, packetSize, false, false, 20);
    h.lowseq = firstSequenceNumber;
    rfiEnabled = rfi;
    encryptedPreDrop = preDrop;
    startClient(VIDEO_FORMAT_H264, packetSize, false);
    // As in a stream that has been running for a while
    rtpQueue.nextContiguousSequenceNumber = U16(firstSequenceNumber);
    unrecoverableFrames = 0;

    // A host that delivers in order: a packet of the next frame ends the current
    // frame at once (nothing is deferred), so loss detection is not delayed.
    reorderQueueFrame(&h, 6000, true);
    reorderQueueFrame(&h, 6000, false);
    reorderQueueFrame(&h, 6000, true);
    reorderSendRest(0);
    reorderCheckFrame(0, shardPayload);
    reorderLose(1, 0); reorderLose(1, 1); reorderLose(1, 2); reorderLose(1, 3);
    reorderSendRest(1);
    CHECK(!rtpQueue.receivedOosData);
    reorderSend(2, 0);
    CHECK(rtpQueue.deferredPacketList.count == 0);
    CHECK(rtpQueue.currentFrameNumber == 3);
    CHECK(unrecoverableFrames == 1);
    reorderSendRest(2);
    reorderCheckFrame(2, shardPayload);
    // Late parity of a completed frame is not OOS data, but a packet of the frame
    // that was given up is: the next frame overtook it
    reorderSent[reorderFirst[0] + 5] = false;
    reorderSend(0, 5);
    CHECK(!rtpQueue.receivedOosData);
    CHECK(!RtpvIsSkippedFrame(&rtpQueue, 1));
    CHECK(RtpvIsSkippedFrame(&rtpQueue, 2));
    CHECK(!RtpvIsSkippedFrame(&rtpQueue, 3));
    reorderSent[reorderFirst[1] + 2] = false;
    reorderSend(1, 2);
    CHECK(rtpQueue.receivedOosData);
    CHECK(framesLost == (rfi ? 1 : 0));
    reorderEnd();

    // A packet of the next frame overtakes the last packets of the current one
    reorderQueueFrame(&h, 6000, false);
    reorderQueueFrame(&h, 6000, false);
    reorderQueueFrame(&h, 6000, false);
    reorderSend(0, 0); reorderSend(0, 1);
    reorderSend(1, 2);
    checkNoFrame();
    CHECK(rtpQueue.deferredPacketList.count == 1);
    reorderSendRest(0);
    reorderCheckFrame(0, shardPayload);
    CHECK(rtpQueue.deferredPacketList.count == 0);
    reorderSendRest(1);
    reorderCheckFrame(1, shardPayload);
    reorderSendRest(2);
    reorderCheckFrame(2, shardPayload);
    reorderEnd();

    // ... and packets of the next two frames arrive before the current one starts,
    // the later frame first
    reorderQueueFrame(&h, 6000, false);
    reorderQueueFrame(&h, 6000, false);
    reorderQueueFrame(&h, 6000, false);
    reorderSend(2, 0);
    reorderSend(1, 3);
    reorderSend(2, -1);
    CHECK(rtpQueue.deferredPacketList.count == 3);
    reorderSendRest(0);
    reorderCheckFrame(0, shardPayload);
    CHECK(rtpQueue.deferredPacketList.count == 2);
    reorderSendRest(1);
    reorderCheckFrame(1, shardPayload);
    CHECK(rtpQueue.deferredPacketList.count == 0);
    reorderSendRest(2);
    reorderCheckFrame(2, shardPayload);
    reorderEnd();

    // The current frame completes through FEC when its late packets arrive, and a
    // complete deferred frame follows it immediately
    reorderQueueFrame(&h, 6000, false);
    reorderQueueFrame(&h, 3000, false);
    reorderLose(0, 1);
    reorderSend(0, 0);
    reorderSendRest(1);
    checkNoFrame();
    reorderSendRest(0);
    reorderCheckFrame(0, shardPayload);
    reorderCheckFrame(1, shardPayload);
    CHECK(rtpQueue.deferredPacketList.count == 0);
    reorderEnd();

    // A later FEC block of the same frame overtakes the current block
    reorderQueueFrame(&h, 300000, false);
    reorderQueueFrame(&h, 6000, false);
    reorderSend(0, 0);
    reorderSend(0, -1);  // parity packet of the last block
    reorderSend(0, 150); // data packet of a later block
    reorderSend(1, 0);
    CHECK(rtpQueue.deferredPacketList.count == 3);
    reorderSendRest(0);
    reorderCheckFrame(0, shardPayload);
    reorderSendRest(1);
    reorderCheckFrame(1, shardPayload);
    CHECK(rtpQueue.deferredPacketList.count == 0);
    CHECK(unrecoverableFrames == 1);
    reorderEnd();

    // An unrecoverable frame is given up after enough packets of later frames have
    // been deferred, exactly once, and the later frames are not lost
    reorderQueueFrame(&h, 6000, false);
    reorderQueueFrame(&h, 300000, true);
    reorderQueueFrame(&h, 6000, false);
    reorderLose(0, 1); reorderLose(0, 2); reorderLose(0, 3); reorderLose(0, -1);
    reorderSendRest(0);
    for (int i = 0; i < REORDER_MAX_DEFERRED_PACKETS; i++) reorderSend(1, i);
    CHECK(rtpQueue.deferredPacketList.count == REORDER_MAX_DEFERRED_PACKETS);
    CHECK(unrecoverableFrames == 1);
    reorderSend(1, REORDER_MAX_DEFERRED_PACKETS);
    CHECK(unrecoverableFrames == 2);
    CHECK(rtpQueue.currentFrameNumber == h.frameIndex - 2);
    // Its late packets are rejected now
    reorderSent[reorderFirst[0] + 1] = false;
    reorderSend(0, 1);
    reorderSendRest(1);
    CHECK(unrecoverableFrames == 2);
    reorderCheckFrame(1, shardPayload);
    reorderSendRest(2);
    reorderCheckFrame(2, shardPayload);
    reorderEnd();

    // ... or after the deferral time, here with the next frame already complete
    reorderQueueFrame(&h, 6000, false);
    reorderQueueFrame(&h, 6000, true);
    reorderLose(0, 0); reorderLose(0, 1); reorderLose(0, 2); reorderLose(0, 3);
    reorderSendRest(0);
    reorderSendRest(1);
    RtpvCheckDeferredPackets(&rtpQueue);
    checkNoFrame();
    CHECK(rtpQueue.deferredPacketList.count != 0);
    PltSleepMs(REORDER_MAX_DEFERRAL_TIME_US / 1000 + 5);
    RtpvCheckDeferredPackets(&rtpQueue);
    CHECK(rtpQueue.deferredPacketList.count == 0);
    CHECK(unrecoverableFrames == 3);
    reorderCheckFrame(1, shardPayload);
    CHECK(rtpQueue.pendingFecBlockList.count == 0);
    CHECK(RtpvGetDeferredPacketTimeoutMs(&rtpQueue) == -1);
    // With RFI, every lost frame was reported to the host exactly once
    CHECK(framesLost == (rfi ? 3 : 0));
    reorderEnd();

    // The stream stops while a frame is incomplete and packets are deferred
    reorderQueueFrame(&h, 6000, false);
    reorderQueueFrame(&h, 6000, false);
    reorderSend(0, 0);
    reorderSend(1, 1); reorderSend(1, 2);
    CHECK(rtpQueue.pendingFecBlockList.count == 1);
    CHECK(rtpQueue.deferredPacketList.count == 2);
    int timeoutMs = RtpvGetDeferredPacketTimeoutMs(&rtpQueue);
    CHECK(timeoutMs > 0 && timeoutMs <= REORDER_MAX_DEFERRAL_TIME_US / 1000);
    reorderEnd();
    stopClient();
    CHECK(rtpQueue.deferredPacketList.count == 0 && rtpQueue.deferredPacketList.head == NULL);
    rfiEnabled = false;
    encryptedPreDrop = false;
}

// PyroWave never defers: the incomplete block is delivered with holes as soon
// as the next frame starts, also on a host that sends OOS data.
static void runPyroWaveReorder(void) {
    HOST h;
    const int packetSize = 1392;
    const size_t shardPayload = packetSize - 16;
    static uint8_t next[64 * 1024];
    hostInit(&h, packetSize, false, true, 20);
    startClient(VIDEO_FORMAT_PYROWAVE, packetSize, false);
    rtpQueue.receivedOosData = true;

    size_t size = makePyroWave(frameBuffer, shardPayload, 8, 40);
    hostSendFrame(&h, frameBuffer, size, 2, 10, 0, 6 * shardPayload - 8);
    int firstFrameEnd = wireCount;
    size_t nextSize = makePyroWave(next, shardPayload, 8, 30);
    hostSendFrame(&h, next, nextSize, 2, 11, 0, 6 * shardPayload - 8);

    for (int i = 0; i < firstFrameEnd - 3; i++) clientReceive(&wire[i]);
    clientReceive(&wire[firstFrameEnd + 2]);
    CHECK(rtpQueue.deferredPacketList.count == 0);
    static const int lost[] = {37, 38, 39, -1};
    EXPECT e = {frameBuffer, size, 0, 10, FRAME_TYPE_IDR, false, shardPayload, 8, 6, lost};
    checkFrame(&e);
    for (int i = firstFrameEnd; i < wireCount; i++) clientReceive(&wire[i]);
    static const int none[] = {-1};
    EXPECT e2 = {next, nextSize, 0, 11, FRAME_TYPE_IDR, false, shardPayload, 8, 6, none};
    checkFrame(&e2);
    for (int i = 0; i < wireCount; i++) free(wire[i].data);
    wireCount = 0;
    stopClient();
}

// ---------------------------------------------------------------------------
// PyroWave partial-frame grace (LiSetPartialFrameGrace())
// ---------------------------------------------------------------------------
// Any nonzero time in the past: the on-time deadline has passed, so the late
// packet silence governs and the deadline is precise.
static uint64_t pastReassemblyDeadline(uint32_t rtpTimestamp) { (void)rtpTimestamp; return 1; }

// Sends a 100-shard PyroWave frame (6 critical) losing `lostCount` detail shards
// starting at detail shard 50 (or delivering the first of them late when
// `lateArrives` is set), then checks the deadline the queue sets for it.
static void runGraceCase(bool callback, int graceUs, int lostCount, bool lateArrives,
                         bool expectGrace) {
    HOST h;
    const int packetSize = 1392;
    const size_t shardPayload = packetSize - 16;
    hostInit(&h, packetSize, false, true, 20);
    startClient(VIDEO_FORMAT_PYROWAVE, packetSize, false);
    LiSetVideoReassemblyDeadlineCallback(callback ? pastReassemblyDeadline : NULL);
    LiSetPartialFrameGrace(graceUs, 97);

    size_t size = makePyroWave(frameBuffer, shardPayload, 8, 100);
    hostSendFrame(&h, frameBuffer, size, 2, 10, 0, 6 * shardPayload - 8);
    int late = -1;
    for (int i = 0; i < wireCount; i++) {
        if (wire[i].block == 1 && wire[i].shard >= 50 && wire[i].shard < 50 + lostCount) {
            if (late < 0) late = i;
            continue;
        }
        clientReceive(&wire[i]);
    }

    uint64_t deadline = RtpvGetPendingFrameDeadlineUs(&rtpQueue);
    CHECK(deadline != 0);
    CHECK(RtpvPendingFrameDeadlineIsPrecise(&rtpQueue) == callback);
    int lost[8];
    int n = 0;
    if (expectGrace) {
        CHECK(!RtpvExpirePendingFrame(&rtpQueue, deadline));
        CHECK(RtpvGetPendingFrameDeadlineUs(&rtpQueue) == deadline + (uint64_t)graceUs);
        CHECK(!RtpvExpirePendingFrame(&rtpQueue, deadline + (uint64_t)graceUs - 1));
        if (lateArrives) {
            // The missing packet makes it within the grace: the frame is whole
            clientReceive(&wire[late]);
            CHECK(RtpvGetPendingFrameDeadlineUs(&rtpQueue) == 0);
        }
        else {
            CHECK(RtpvExpirePendingFrame(&rtpQueue, deadline + (uint64_t)graceUs));
        }
    }
    else {
        CHECK(RtpvExpirePendingFrame(&rtpQueue, deadline));
    }
    if (!lateArrives) {
        for (int i = 0; i < lostCount; i++) lost[n++] = 6 + 50 + i;
    }
    lost[n] = -1;
    EXPECT e = {frameBuffer, size, 0, 10, FRAME_TYPE_IDR, false, shardPayload, 8, 6, lost};
    checkFrame(&e);
    for (int i = 0; i < wireCount; i++) free(wire[i].data);
    wireCount = 0;
    LiSetVideoReassemblyDeadlineCallback(NULL);
    LiSetPartialFrameGrace(200, 97);
    stopClient();
}

static void runPartialGrace(void) {
    scenario = "PyroWave grace: 99% in at the on-time deadline, cut after the grace";
    runGraceCase(true, 200, 1, false, true);
    scenario = "PyroWave grace: missing packet arrives within the grace";
    runGraceCase(true, 200, 1, true, true);
    scenario = "PyroWave grace: off (graceUs 0)";
    runGraceCase(true, 0, 1, false, false);
    scenario = "PyroWave grace: 96% in is below the threshold";
    runGraceCase(true, 200, 4, false, false);
    scenario = "PyroWave grace: no deadline callback, plain packet silence";
    runGraceCase(false, 200, 1, false, false);
}

static void runCaptureTimingOptOut(void) {
    static const char describe[] =
        "v=0\r\na=x-ss-general.featureFlags:3\r\na=x-ss-video.captureTiming:1\r\n";
    AppVersionQuad[0] = 7; AppVersionQuad[1] = 1; AppVersionQuad[2] = 431; AppVersionQuad[3] = -1;
    scenario = "opt-out";
    unsetenv("MOONLIGHT_CAPTURE_TIMING");
    CHECK(captureTimingSupportedBySdp(describe));
    setenv("MOONLIGHT_CAPTURE_TIMING", "1", 1);
    CHECK(captureTimingSupportedBySdp(describe));
    setenv("MOONLIGHT_CAPTURE_TIMING", "0", 1);
    CHECK(!captureTimingRequested());
    CHECK(!captureTimingSupportedBySdp(describe));
    unsetenv("MOONLIGHT_CAPTURE_TIMING");
    // Stock Sunshine / Vibeshine master never offer it; GFE is never asked
    CHECK(!captureTimingSupportedBySdp("v=0\r\na=x-ss-general.featureFlags:3\r\n"));
    AppVersionQuad[3] = 0;
    CHECK(!captureTimingSupportedBySdp(describe));
}

int main(void) {
    static const struct { const char* name; int client, host; bool timing; } configs[] = {
        {"timing, packet size as requested", 1392, 1392, true},
        {"no timing, packet size as requested", 1392, 1392, false},
        {"timing, host packetsize cap 1008 < 1392", 1392, 1008, true},
        {"timing, host packetsize cap 500 < 1024", 1024, 500, true},
        {"no timing, host packetsize cap 1008 < 1392", 1392, 1008, false},
    };
    char name[160];
    srand(1);
    // The production clock starts at zero on first use; zero means "unset" to the queue
    PltGetMicroseconds();
    PltSleepMs(2);
    for (size_t c = 0; c < sizeof(configs) / sizeof(configs[0]); c++) {
        snprintf(name, sizeof(name), "H.264, %s", configs[c].name);
        scenario = name;
        runH264(configs[c].client, configs[c].host, configs[c].timing, VIDEO_FORMAT_H264);
        snprintf(name, sizeof(name), "AV1, %s", configs[c].name);
        scenario = name;
        runH264(configs[c].client, configs[c].host, configs[c].timing, VIDEO_FORMAT_AV1_MAIN8);
        snprintf(name, sizeof(name), "PyroWave, %s", configs[c].name);
        scenario = name;
        runPyroWave(configs[c].client, configs[c].host, configs[c].timing);
    }
    scenario = "reordering across frames";
    runReorder(100, false, false);
    // The 16-bit sequence number wraps between a deferred packet and the frame it waits for
    scenario = "reordering across frames, sequence number wrap 1";
    runReorder(65536 - 33, false, false);
    scenario = "reordering across frames, sequence number wrap 2";
    runReorder(65536 - 62, false, false);
    scenario = "reordering across frames, sequence number wrap 3";
    runReorder(65536 - 97, false, false);
    scenario = "reordering across frames, RFI enabled";
    runReorder(100, true, false);
    scenario = "reordering across frames, encrypted video (stale frames dropped before decryption)";
    runReorder(100, false, true);
    scenario = "reordering across frames, RFI enabled, encrypted video";
    runReorder(65536 - 62, true, true);
    scenario = "PyroWave, reordering across frames";
    runPyroWaveReorder();
    runPartialGrace();
    runCaptureTimingOptOut();
    if (failures) {
        fprintf(stderr, "%d canary video packet check(s) failed\n", failures);
        return 1;
    }
    puts("canary video packet regressions passed");
    return 0;
}
