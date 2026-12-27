#include "Limelight-internal.h"
#include "CaptureClock.h"
#include "ControllerHaptics.h"
#include "ControllerSpeakerPcm.h"

// This is a private header, but it just contains some time macros
#include <enet/time.h>

#ifndef MIN
#define MIN(x, y) ((x) < (y) ? (x) : (y))
#endif

typedef struct _NVCTL_ENET_PACKET_HEADER_V1 {
    unsigned short type;
} NVCTL_ENET_PACKET_HEADER_V1, *PNVCTL_ENET_PACKET_HEADER_V1;

typedef struct _NVCTL_ENET_PACKET_HEADER_V2 {
    unsigned short type;
    unsigned short payloadLength;
} NVCTL_ENET_PACKET_HEADER_V2, *PNVCTL_ENET_PACKET_HEADER_V2;

#define AES_GCM_TAG_LENGTH 16
typedef struct _NVCTL_ENCRYPTED_PACKET_HEADER {
    unsigned short encryptedHeaderType; // Always LE 0x0001
    unsigned short length; // sizeof(seq) + 16 byte tag + secondary header and data
    unsigned int seq; // Monotonically increasing sequence number (used as IV for AES-GCM)

    // encrypted NVCTL_ENET_PACKET_HEADER_V2 and payload data follow
} NVCTL_ENCRYPTED_PACKET_HEADER, *PNVCTL_ENCRYPTED_PACKET_HEADER;

#pragma pack(push, 1)
typedef struct _NVCTL_ENCRYPTED_PACKET_HEADER_JUMBO {
    unsigned short encryptedHeaderType; // Always LE 0x0002
    unsigned int length; // sizeof(seq) + 16 byte tag + secondary header and data
    unsigned int seq; // Monotonically increasing sequence number (used as IV for AES-GCM)

    // encrypted NVCTL_ENET_PACKET_HEADER_V1 and payload data follow
} NVCTL_ENCRYPTED_PACKET_HEADER_JUMBO, *PNVCTL_ENCRYPTED_PACKET_HEADER_JUMBO;
#pragma pack(pop)


typedef struct _QUEUED_REFERENCE_FRAME_CONTROL {
    uint32_t startFrame;
    uint32_t endFrame;
    bool invalidate; // true: RFI(startFrame, endFrame); false: LTR_ACK(startFrame)
    LINKED_BLOCKING_QUEUE_ENTRY entry;
} QUEUED_REFERENCE_FRAME_CONTROL, *PQUEUED_REFERENCE_FRAME_CONTROL;

typedef struct _QUEUED_FRAME_FEC_STATUS {
    SS_FRAME_FEC_STATUS fecStatus;
    LINKED_BLOCKING_QUEUE_ENTRY entry;
} QUEUED_FRAME_FEC_STATUS, *PQUEUED_FRAME_FEC_STATUS;

typedef struct _QUEUED_ASYNC_CALLBACK {
    unsigned short packetType;
    union {
        struct {
            uint16_t controllerNumber;
            uint16_t lowFreqRumble;
            uint16_t highFreqRumble;
        } rumble;
        struct {
            uint16_t controllerNumber;
            uint16_t leftTriggerMotor;
            uint16_t rightTriggerMotor;
        } rumbleTriggers;
        struct {
            uint16_t controllerNumber;
            uint16_t reportRateHz;
            uint8_t motionType;
        } setMotionEventState;
        struct {
            uint16_t controllerNumber;
            uint8_t r;
            uint8_t g;
            uint8_t b;
        } setControllerLed;
        struct {
            uint16_t controllerNumber;
            /**
             * 0x04 - Right trigger
             * 0x08 - Left trigger
             */
            uint8_t eventFlags;
            uint8_t typeLeft;
            uint8_t typeRight;
            // arrays of size DS_EFFECT_PAYLOAD_SIZE
            // this is an opaque payload that will be read directly from the joypad and set as is to the client controller
            // if you are curious about the actual data, there's some rationale in
            // https://gist.github.com/Nielk1/6d54cc2c00d2201ccb8c2720ad7538db
            uint8_t left[DS_EFFECT_PAYLOAD_SIZE];
            uint8_t right[DS_EFFECT_PAYLOAD_SIZE];
        } dsAdaptiveTrigger;
        struct {
            uint16_t controllerNumber;
            uint8_t length;
            uint8_t report[STEAM_HAPTIC_REPORT_MAX];
        } steamHaptic;
        struct {
            uint16_t controllerNumber;
            uint8_t command;
            uint8_t count;
            uint8_t triples[STEAM_SETTINGS_PAYLOAD_SIZE];
        } steamSettings;
    } data;
    LINKED_BLOCKING_QUEUE_ENTRY entry;
} QUEUED_ASYNC_CALLBACK, *PQUEUED_ASYNC_CALLBACK;

static ENetHost* client;
static ENetPeer* peer;
static PLT_MUTEX enetMutex;

static PLT_THREAD lossStatsThread;
static PLT_THREAD invalidateRefFramesThread;
static PLT_THREAD requestIdrFrameThread;
static PLT_THREAD controlReceiveThread;
static PLT_THREAD asyncCallbackThread;
static atomic_uint lastSeenFrame;
static atomic_bool stopping;
static atomic_bool disconnectPending;
static atomic_bool hdrEnabled;
static SS_HDR_METADATA hdrMetadata;
static PLT_MUTEX hdrMutex;

static int intervalGoodFrameCount;
static int intervalTotalFrameCount;
static uint64_t intervalStartTimeMs;
static int lastIntervalLossPercentage;
static int lastConnectionStatusUpdate;
static uint32_t currentEnetSequenceNumber;
static uint64_t firstFrameTimeMs;

static atomic_uint lastEnetRtt;
static atomic_uint lastEnetRttVariance;

// Low 32 bits of PltGetMillis() at the last input packet sent on the control stream
static atomic_uint lastInputSendTimeMs;

static LINKED_BLOCKING_QUEUE referenceFrameControlQueue;
static LINKED_BLOCKING_QUEUE frameFecStatusQueue;
static LINKED_BLOCKING_QUEUE asyncCallbackQueue;
static PLT_EVENT idrFrameRequiredEvent;

static PPLT_CRYPTO_CONTEXT encryptionCtx;
static PPLT_CRYPTO_CONTEXT decryptionCtx;

#define CONN_IMMEDIATE_POOR_LOSS_RATE 30
#define CONN_CONSECUTIVE_POOR_LOSS_RATE 15
#define CONN_OKAY_LOSS_RATE 5
#define CONN_STATUS_SAMPLE_PERIOD 3000

#define PTYPE_REQUEST_IDR_FRAME     0x0302
#define PTYPE_START_B               0x0307
#define PTYPE_PERIODIC_PING         0x0200
#define PTYPE_INPUT_DATA            0x0206
#define PTYPE_RUMBLE_DATA           0x010b
#define PTYPE_TERMINATION           0x0109
#define PTYPE_HDR_INFO              0x010e
#define PTYPE_RUMBLE_TRIGGER_DATA   0x5500 // Sunshine protocol extension
#define PTYPE_SET_MOTION_EVENT      0x5501 // Sunshine protocol extension
#define PTYPE_SET_RGB_LED           0x5502 // Sunshine protocol extension
#define PTYPE_DS_ADAPTIVE_TRIGGERS  0x5503 // Sunshine protocol extension
#define PTYPE_STEAM_HAPTIC          0x5504 // Steam Controller haptic report (Vibepollo protocol extension)
#define PTYPE_STEAM_SETTINGS        0x5505 // Steam Controller settings write (Vibepollo protocol extension)

// Settings chunks queued for the listener at most; a burst of haptic events never evicts one
// (a 20-triple write arrives as three chunks, and a dropped chunk is a partial write applied).
#define STEAM_SETTINGS_QUEUE_LIMIT 16

#define PAYLOAD_REQUEST_IDR_FRAME     "\x00\x00"
#define PAYLOAD_LEN_REQUEST_IDR_FRAME 2
#define PAYLOAD_START_B               "\x00"
#define PAYLOAD_LEN_START_B           1

#define CONTROL_STREAM_TIMEOUT_SEC 10
#define CONTROL_STREAM_LINGER_TIMEOUT_SEC 2

#define PERIODIC_PING_INTERVAL_MS 100

#define CAPTURE_CLOCK_REQUEST 0x5510
#define CAPTURE_CLOCK_REPLY 0x5511
static PLT_MUTEX captureClockMutex;
static CAPTURE_CLOCK_TRACKER captureClock;

void LiResetCaptureClock(void) {
    if (!CaptureTimingEnabled) {
        return;
    }
    PltLockMutex(&captureClockMutex);
    captureClockReset(&captureClock);
    PltUnlockMutex(&captureClockMutex);
}

bool LiIsCaptureTimingEnabled(void) {
    return CaptureTimingEnabled;
}

bool LiGetCaptureClockEstimate(uint64_t hostCaptureUs, LI_CAPTURE_CLOCK_ESTIMATE* estimate) {
    if (!CaptureTimingEnabled) {
        return false;
    }
    PltLockMutex(&captureClockMutex);
    const bool valid = captureClockSelect(&captureClock, LiGetMicroseconds(), hostCaptureUs, estimate);
    PltUnlockMutex(&captureClockMutex);
    return valid;
}

bool LiGetCaptureClockOffset(int64_t* offsetUs, uint64_t* uncertaintyUs) {
    LI_CAPTURE_CLOCK_ESTIMATE estimate;
    if (!LiGetCaptureClockEstimate(0, &estimate)) {
        return false;
    }
    *offsetUs = estimate.offsetUs;
    *uncertaintyUs = estimate.uncertaintyUs;
    return true;
}

static void acceptCaptureClockReply(char* payload, size_t length, uint64_t receivedUs) {
    BYTE_BUFFER buffer;
    uint64_t clientSentUs, hostReceivedUs, hostSentUs;
    if (length != 24) {
        return;
    }
    BbInitializeWrappedBuffer(&buffer, payload, 0, (int)length, BYTE_ORDER_LITTLE);
    BbGet64(&buffer, &clientSentUs);
    BbGet64(&buffer, &hostReceivedUs);
    BbGet64(&buffer, &hostSentUs);
    PltLockMutex(&captureClockMutex);
    captureClockAccept(&captureClock, clientSentUs, hostReceivedUs, hostSentUs, receivedUs);
    PltUnlockMutex(&captureClockMutex);
}

// Initializes the control stream
int initializeControlStream(void) {
    atomic_store_explicit(&stopping, false, memory_order_relaxed);
    PltCreateEvent(&idrFrameRequiredEvent);
    LbqInitializeLinkedBlockingQueue(&referenceFrameControlQueue, 20);
    LbqInitializeLinkedBlockingQueue(&frameFecStatusQueue, 8); // Limits number of frame status reports per periodic ping interval
    // Steam haptic reports are queued one per packet (a stop must not be coalesced
    // away), so a burst of UI clicks needs more headroom than rumble/LED callbacks.
    // 16 * (7 raw states/stops + 8 conventional states) + HDR = 241 state keys.
    // Ordinary haptic events have a separate 32-entry limit.
    LbqInitializeLinkedBlockingQueue(&asyncCallbackQueue, 256);
    PltCreateMutex(&enetMutex);
    PltCreateMutex(&hdrMutex);
    PltCreateMutex(&captureClockMutex);
    memset(&captureClock, 0, sizeof(captureClock));
    captureClockReset(&captureClock);

    atomic_store_explicit(&lastEnetRtt, 0, memory_order_relaxed);
    atomic_store_explicit(&lastEnetRttVariance, 0, memory_order_relaxed);
    atomic_store_explicit(&lastInputSendTimeMs, (uint32_t)PltGetMillis() - 50, memory_order_relaxed);

    atomic_store_explicit(&lastSeenFrame, 0, memory_order_relaxed);
    atomic_store_explicit(&disconnectPending, false, memory_order_relaxed);
    intervalGoodFrameCount = 0;
    intervalTotalFrameCount = 0;
    intervalStartTimeMs = 0;
    lastIntervalLossPercentage = 0;
    lastConnectionStatusUpdate = CONN_STATUS_OKAY;
    firstFrameTimeMs = 0;
    currentEnetSequenceNumber = 0;
    encryptionCtx = PltCreateCryptoContext(0);
    decryptionCtx = PltCreateCryptoContext(CTRL_CHANNEL_COUNT);
    atomic_store_explicit(&hdrEnabled, false, memory_order_relaxed);
    memset(&hdrMetadata, 0, sizeof(hdrMetadata));

    return 0;
}

static void freeBasicLbqList(PLINKED_BLOCKING_QUEUE_ENTRY entry) {
    PLINKED_BLOCKING_QUEUE_ENTRY nextEntry;

    while (entry != NULL) {
        nextEntry = entry->flink;
        free(entry->data);
        entry = nextEntry;
    }
}

// Cleans up control stream
void destroyControlStream(void) {
    LC_ASSERT(atomic_load_explicit(&stopping, memory_order_relaxed));
    PltDestroyCryptoContext(encryptionCtx);
    PltDestroyCryptoContext(decryptionCtx);
    PltCloseEvent(&idrFrameRequiredEvent);
    freeBasicLbqList(LbqDestroyLinkedBlockingQueue(&referenceFrameControlQueue));
    freeBasicLbqList(LbqDestroyLinkedBlockingQueue(&frameFecStatusQueue));
    freeBasicLbqList(LbqDestroyLinkedBlockingQueue(&asyncCallbackQueue));

    CaptureTimingEnabled = false;
    PltDeleteMutex(&captureClockMutex);
    PltDeleteMutex(&hdrMutex);
    PltDeleteMutex(&enetMutex);
}

static void queueFrameInvalidationTuple(uint32_t startFrame, uint32_t endFrame) {
    LC_ASSERT(!isBefore32(endFrame, startFrame));

    if (isReferenceFrameInvalidationEnabled()) {
        PQUEUED_REFERENCE_FRAME_CONTROL qfit;
        qfit = malloc(sizeof(*qfit));
        if (qfit != NULL) {
            int err;

            *qfit = (QUEUED_REFERENCE_FRAME_CONTROL){
                .startFrame = startFrame,
                .endFrame = endFrame,
                .invalidate = true,
            };

            err = LbqOfferQueueItem(&referenceFrameControlQueue, qfit, &qfit->entry);
            if (err != LBQ_SUCCESS) {
                Limelog("Failed to queue RFI range: %d\n", err);
                free(qfit);
                LiRequestIdrFrame();
            }
        }
        else {
            LiRequestIdrFrame();
        }
    }
    else {
        LiRequestIdrFrame();
    }
}

// Request an IDR frame on demand by the decoder
void LiRequestIdrFrame(void) {
    // Any reference frame invalidation requests should be dropped now.
    // We require a full IDR frame to recover.
    freeBasicLbqList(LbqFlushQueueItems(&referenceFrameControlQueue));

    // Request the IDR frame
    PltSetEvent(&idrFrameRequiredEvent);
}

// Invalidate reference frames lost by the network
void connectionDetectedFrameLoss(uint32_t startFrame, uint32_t endFrame) {
    queueFrameInvalidationTuple(startFrame, endFrame);
}

// When we receive a frame, update the number of our current frame
// and send ACK control message if the frame is LTR
void connectionReceivedCompleteFrame(uint32_t frameIndex, bool frameIsLTR) {
    intervalGoodFrameCount++;

    if (frameIsLTR && IS_SUNSHINE() && isReferenceFrameInvalidationEnabled()) {
        // Queue LTR frame ACK control message
        PQUEUED_REFERENCE_FRAME_CONTROL qfit;
        qfit = malloc(sizeof(*qfit));
        if (qfit != NULL) {
            int err;

            *qfit = (QUEUED_REFERENCE_FRAME_CONTROL){
                .startFrame = frameIndex,
                .invalidate = false,
            };

            err = LbqOfferQueueItem(&referenceFrameControlQueue, qfit, &qfit->entry);
            if (err != LBQ_SUCCESS) {
                // This shouldn't happen and indicates that something has gone wrong with the queue
                LC_ASSERT(false);
                Limelog("Couldn't queue LTR ACK: %d\n", err);
                free(qfit);
                LiRequestIdrFrame();
            }
        }
    }
}

void connectionSendFrameFecStatus(PSS_FRAME_FEC_STATUS fecStatus) {
    // This is a Sunshine protocol extension
    if (!IS_SUNSHINE()) {
        return;
    }

    // Queue a frame FEC status message. This is best-effort only.
    PQUEUED_FRAME_FEC_STATUS queuedFecStatus = malloc(sizeof(*queuedFecStatus));
    if (queuedFecStatus != NULL) {
        queuedFecStatus->fecStatus = *fecStatus;
        if (LbqOfferQueueItem(&frameFecStatusQueue, queuedFecStatus, &queuedFecStatus->entry) != LBQ_SUCCESS) {
            free(queuedFecStatus);
        }
    }
}

void connectionSawFrame(uint32_t frameIndex) {
    uint32_t prevLastSeenFrame = atomic_load_explicit(&lastSeenFrame, memory_order_relaxed);
    LC_ASSERT_VT(!isBefore32(frameIndex, prevLastSeenFrame));

    uint64_t now = PltGetMillis();

    // Suppress connection status warnings for the first sampling period
    // to allow the network and host to settle.
    if (prevLastSeenFrame == 0) {
        atomic_store_explicit(&lastSeenFrame, frameIndex, memory_order_relaxed);
        firstFrameTimeMs = now;
        return;
    }
    else if (now - firstFrameTimeMs < CONN_STATUS_SAMPLE_PERIOD) {
        atomic_store_explicit(&lastSeenFrame, frameIndex, memory_order_relaxed);
        return;
    }

    if (now - intervalStartTimeMs >= CONN_STATUS_SAMPLE_PERIOD) {
        if (intervalTotalFrameCount != 0) {
            // Notify the client of connection status changes based on frame loss rate
            int frameLossPercent = 100 - (intervalGoodFrameCount * 100) / intervalTotalFrameCount;
            if (lastConnectionStatusUpdate != CONN_STATUS_POOR &&
                    (frameLossPercent >= CONN_IMMEDIATE_POOR_LOSS_RATE ||
                     (frameLossPercent >= CONN_CONSECUTIVE_POOR_LOSS_RATE && lastIntervalLossPercentage >= CONN_CONSECUTIVE_POOR_LOSS_RATE))) {
                // We require 2 consecutive intervals above CONN_CONSECUTIVE_POOR_LOSS_RATE or a single
                // interval above CONN_IMMEDIATE_POOR_LOSS_RATE to notify of a poor connection.
                ListenerCallbacks.connectionStatusUpdate(CONN_STATUS_POOR);
                lastConnectionStatusUpdate = CONN_STATUS_POOR;
            }
            else if (frameLossPercent <= CONN_OKAY_LOSS_RATE && lastConnectionStatusUpdate != CONN_STATUS_OKAY) {
                ListenerCallbacks.connectionStatusUpdate(CONN_STATUS_OKAY);
                lastConnectionStatusUpdate = CONN_STATUS_OKAY;
            }

            lastIntervalLossPercentage = frameLossPercent;
        }

        // Reset interval
        intervalStartTimeMs = now;
        intervalGoodFrameCount = intervalTotalFrameCount = 0;
    }

    intervalTotalFrameCount += frameIndex - prevLastSeenFrame;
    atomic_store_explicit(&lastSeenFrame, frameIndex, memory_order_relaxed);
}

static void populateOutgoingIv(unsigned int seq, unsigned char* iv, int* ivSize) {
    // NB: Setting the IV must happen while encPacket->seq is still in native byte-order!
    if (EncryptionFeaturesEnabled & SS_ENC_CONTROL_V2) {
        // Populate the IV in little endian byte order
        iv[3] = (unsigned char)(seq >> 24);
        iv[2] = (unsigned char)(seq >> 16);
        iv[1] = (unsigned char)(seq >> 8);
        iv[0] = (unsigned char)(seq >> 0);

        // Set high bytes to something unique to ensure no IV collisions
        iv[10] = (unsigned char)'C'; // Client originated
        iv[11] = (unsigned char)'C'; // Control stream

        // Use 12-byte IV which is ideal for AES-GCM
        *ivSize = 12;
    }
    else {
        // This is a truncating cast, but it's what Nvidia does, so we have to mimic it.
        iv[0] = (unsigned char)seq;

        // Nvidia's old style encryption uses a 16-byte IV
        *ivSize = 16;
    }
}

static void populateIncomingIv(unsigned int seq, unsigned char* iv, int* ivSize, int* cipherFlags) {
    if (EncryptionFeaturesEnabled & SS_ENC_CONTROL_V2) {
        // Populate the IV in little endian byte order
        iv[3] = (unsigned char)(seq >> 24);
        iv[2] = (unsigned char)(seq >> 16);
        iv[1] = (unsigned char)(seq >> 8);
        iv[0] = (unsigned char)(seq >> 0);

        // Set high bytes to something unique to ensure no IV collisions
        iv[10] = (unsigned char)'H'; // Host originated
        iv[11] = (unsigned char)'C'; // Control stream

        // Use 12-byte IV which is ideal for AES-GCM
        *ivSize = 12;
        *cipherFlags = 0;
    }
    else {
        // This is a truncating cast, but it's what Nvidia does, so we have to mimic it.
        iv[0] = (unsigned char)seq;
        *cipherFlags = CIPHER_FLAG_NO_REPLAY_CHECK;

        // Nvidia's old style encryption uses a 16-byte IV
        *ivSize = 16;
    }
}

static bool encryptControlMessage(PNVCTL_ENCRYPTED_PACKET_HEADER encPacket, PNVCTL_ENET_PACKET_HEADER_V2 packet) {
    unsigned char iv[16] = { 0 };
    int ivSize;
    int encryptedSize = sizeof(*packet) + packet->payloadLength;

    // NB: Setting the IV must happen while encPacket->seq is still in native byte-order!
    populateOutgoingIv(encPacket->seq, iv, &ivSize);

    encPacket->encryptedHeaderType = LE16(encPacket->encryptedHeaderType);
    encPacket->length = LE16(encPacket->length);
    encPacket->seq = LE32(encPacket->seq);

    packet->type = LE16(packet->type);
    packet->payloadLength = LE16(packet->payloadLength);

    LC_ASSERT(ivSize <= (int)sizeof(iv));
    LC_ASSERT(ivSize == 12 || ivSize == 16);
    return PltEncryptMessage(encryptionCtx, ALGORITHM_AES_GCM, 0,
                             (unsigned char*)StreamConfig.remoteInputAesKey, sizeof(StreamConfig.remoteInputAesKey),
                             iv, ivSize,
                             (unsigned char*)(encPacket + 1), AES_GCM_TAG_LENGTH, // Write tag into the space after the encrypted header
                             (unsigned char*)packet, encryptedSize,
                             ((unsigned char*)(encPacket + 1)) + AES_GCM_TAG_LENGTH, &encryptedSize); // Write ciphertext after the GCM tag
}

static bool encryptJumboControlMessage(PNVCTL_ENCRYPTED_PACKET_HEADER_JUMBO encPacket, PNVCTL_ENET_PACKET_HEADER_V1 packet, unsigned int payloadLength) {
    unsigned char iv[16] = { 0 };
    int ivSize;
    int encryptedSize = sizeof(*packet) + payloadLength;

    // NB: Setting the IV must happen while encPacket->seq is still in native byte-order!
    populateOutgoingIv(encPacket->seq, iv, &ivSize);

    encPacket->encryptedHeaderType = LE16(encPacket->encryptedHeaderType);
    encPacket->length = LE32(encPacket->length);
    encPacket->seq = LE32(encPacket->seq);

    packet->type = LE16(packet->type);

    LC_ASSERT(ivSize <= (int)sizeof(iv));
    LC_ASSERT(ivSize == 12 || ivSize == 16);
    return PltEncryptMessage(encryptionCtx, ALGORITHM_AES_GCM, 0,
                             (unsigned char*)StreamConfig.remoteInputAesKey, sizeof(StreamConfig.remoteInputAesKey),
                             iv, ivSize,
                             (unsigned char*)(encPacket + 1), AES_GCM_TAG_LENGTH, // Write tag into the space after the encrypted header
                             (unsigned char*)packet, encryptedSize,
                             ((unsigned char*)(encPacket + 1)) + AES_GCM_TAG_LENGTH, &encryptedSize); // Write ciphertext after the GCM tag
}

// Caller must free() *packet on success!!!
static bool decryptControlMessageToV1(uint8_t channelId, PNVCTL_ENCRYPTED_PACKET_HEADER encPacket, int encPacketLength, PNVCTL_ENET_PACKET_HEADER_V1* packet, int* packetLength) {
    unsigned char iv[16] = { 0 };
    int ivSize;
    int cipherFlags;

    *packet = NULL;

    // It must be an encrypted packet to begin with
    LC_ASSERT(encPacket->encryptedHeaderType == 0x0001);

    // Make sure the host isn't lying to us about the packet length
    int expectedEncLength = encPacket->length + sizeof(encPacket->encryptedHeaderType) + sizeof(encPacket->length);
    LC_ASSERT_VT(encPacketLength == expectedEncLength);
    if (encPacketLength < expectedEncLength) {
        Limelog("Length exceeds packet boundary (needed %d, got %d)\n", expectedEncLength, encPacketLength);
        return false;
    }

    // Check length first so we don't underflow
    if (encPacket->length < sizeof(encPacket->seq) + AES_GCM_TAG_LENGTH + sizeof(NVCTL_ENET_PACKET_HEADER_V2)) {
        Limelog("Received runt packet (%d). Unable to decrypt.\n", encPacket->length);
        return false;
    }

    populateIncomingIv(encPacket->seq, iv, &ivSize, &cipherFlags);

    int plaintextLength = encPacket->length - sizeof(encPacket->seq) - AES_GCM_TAG_LENGTH;
    *packet = malloc(plaintextLength);
    if (*packet == NULL) {
        return false;
    }

    LC_ASSERT(ivSize <= (int)sizeof(iv));
    LC_ASSERT(ivSize == 12 || ivSize == 16);
    if (!PltDecryptMessage(decryptionCtx, ALGORITHM_AES_GCM, cipherFlags, channelId, encPacket->seq,
                           (unsigned char*)StreamConfig.remoteInputAesKey, sizeof(StreamConfig.remoteInputAesKey),
                           iv, ivSize,
                           (unsigned char*)(encPacket + 1), AES_GCM_TAG_LENGTH, // The tag is located right after the header
                           ((unsigned char*)(encPacket + 1)) + AES_GCM_TAG_LENGTH, plaintextLength, // The ciphertext is after the tag
                           (unsigned char*)*packet, &plaintextLength)) {
        free(*packet);
        *packet = NULL;
        return false;
    }

    // Now we do an in-place V2 to V1 header conversion, so our existing parsing code doesn't have to change.
    // All we need to do is eliminate the new length field in V2 by shifting everything by 2 bytes.
    memmove(((unsigned char*)*packet) + 2, ((unsigned char*)*packet) + 4, plaintextLength - 4);
    *packetLength = plaintextLength - 2;

    return true;
}

// Caller must free() *packet on success!!!
static bool decryptJumboControlMessageToV1(uint8_t channelId, PNVCTL_ENCRYPTED_PACKET_HEADER_JUMBO encPacket, int encPacketLength, PNVCTL_ENET_PACKET_HEADER_V1* packet, int* packetLength) {
    unsigned char iv[16] = { 0 };
    int ivSize;
    int cipherFlags;

    *packet = NULL;

    // It must be an encrypted jumbo packet to begin with
    LC_ASSERT(encPacket->encryptedHeaderType == 0x0002);

    // Make sure the host isn't lying to us about the packet length
    const uint64_t expectedEncLength = (uint64_t)encPacket->length + sizeof(encPacket->encryptedHeaderType) + sizeof(encPacket->length);
    LC_ASSERT_VT(encPacketLength >= 0 && (uint64_t)encPacketLength == expectedEncLength);
    if (encPacketLength < 0 || (uint64_t)encPacketLength < expectedEncLength) {
        Limelog("Length exceeds packet boundary (needed %llu, got %d)\n", (unsigned long long)expectedEncLength, encPacketLength);
        return false;
    }

    // Check length first so we don't underflow
    if (encPacket->length < sizeof(encPacket->seq) + AES_GCM_TAG_LENGTH + sizeof(NVCTL_ENET_PACKET_HEADER_V1)) {
        Limelog("Received runt jumbo packet (%u). Unable to decrypt.\n", encPacket->length);
        return false;
    }

    populateIncomingIv(encPacket->seq, iv, &ivSize, &cipherFlags);

    int plaintextLength = (int)(encPacket->length - sizeof(encPacket->seq) - AES_GCM_TAG_LENGTH);
    *packet = malloc(plaintextLength);
    if (*packet == NULL) {
        return false;
    }

    LC_ASSERT(ivSize <= (int)sizeof(iv));
    LC_ASSERT(ivSize == 12 || ivSize == 16);
    if (!PltDecryptMessage(decryptionCtx, ALGORITHM_AES_GCM, cipherFlags, channelId, encPacket->seq,
                           (unsigned char*)StreamConfig.remoteInputAesKey, sizeof(StreamConfig.remoteInputAesKey),
                           iv, ivSize,
                           (unsigned char*)(encPacket + 1), AES_GCM_TAG_LENGTH, // The tag is located right after the header
                           ((unsigned char*)(encPacket + 1)) + AES_GCM_TAG_LENGTH, plaintextLength, // The ciphertext is after the tag
                           (unsigned char*)*packet, &plaintextLength)) {
        free(*packet);
        *packet = NULL;
        return false;
    }

    // Jumbo packets contain NVCTL_ENET_PACKET_HEADER_V1 and payload directly,
    // so no conversion is necessary.
    *packetLength = plaintextLength;

    return true;
}

static void enetPacketFreeCb(ENetPacket* packet) {
    if (packet->userData) {
        // userData contains a bool that we will set when freed
        *(volatile bool*)packet->userData = true;
    }
}


// Must be called with enetMutex held
static bool isPacketSentWaitingForAck(ENetPacket* packet) {
    ENetOutgoingCommand* outgoingCommand = NULL;
    ENetListIterator currentCommand;

    // Look for our packet on the sent commands list
    for (currentCommand = enet_list_begin(&peer->sentReliableCommands);
         currentCommand != enet_list_end(&peer->sentReliableCommands);
         currentCommand = enet_list_next(currentCommand))
    {
        outgoingCommand = (ENetOutgoingCommand*)currentCommand;
        if (outgoingCommand->packet == packet) {
            return true;
        }
    }

    return false;
}

static bool sendMessageEnet(short ptype, unsigned int paylen, const void* payload, uint8_t channelId, uint32_t flags, bool moreData) {
    ENetPacket* enetPacket;
    int err;

    // Only send reliable packets to GFE
    if (!IS_SUNSHINE()) {
        flags = ENET_PACKET_FLAG_RELIABLE;
    }

    if (sizeof(uint32_t) + AES_GCM_TAG_LENGTH + sizeof(NVCTL_ENET_PACKET_HEADER_V2) + paylen <= 0xFFFF) {
        PNVCTL_ENCRYPTED_PACKET_HEADER encPacket;
        PNVCTL_ENET_PACKET_HEADER_V2 packet;

        enetPacket = enet_packet_create(NULL,
                                        sizeof(*encPacket) + AES_GCM_TAG_LENGTH + sizeof(*packet) + paylen,
                                        flags);
        if (enetPacket == NULL) {
            return false;
        }

        // We (ab)use the enetMutex to protect currentEnetSequenceNumber and the cipherContext
        // used inside encryptControlMessage().
        PltLockMutex(&enetMutex);

        encPacket = (PNVCTL_ENCRYPTED_PACKET_HEADER)enetPacket->data;
        encPacket->encryptedHeaderType = 0x0001;
        encPacket->length = (unsigned short)(sizeof(encPacket->seq) + AES_GCM_TAG_LENGTH + sizeof(*packet) + paylen);
        encPacket->seq = currentEnetSequenceNumber++;

        // Construct the plaintext data for encryption
        packet = (PNVCTL_ENET_PACKET_HEADER_V2)(((unsigned char*)(encPacket + 1)) + AES_GCM_TAG_LENGTH);
        packet->type = ptype;
        packet->payloadLength = paylen;
        memcpy(&packet[1], payload, paylen);

        // Encrypt the data into the final packet (and byteswap for BE machines)
        if (!encryptControlMessage(encPacket, packet)) {
            Limelog("Failed to encrypt control stream message\n");
            enet_packet_destroy(enetPacket);
            PltUnlockMutex(&enetMutex);
            return false;
        }
    }
    else if (IS_SUNSHINE() && (EncryptionFeaturesEnabled & SS_ENC_CONTROL_V2)) {
        PNVCTL_ENCRYPTED_PACKET_HEADER_JUMBO encPacket;
        PNVCTL_ENET_PACKET_HEADER_V1 packet;

        enetPacket = enet_packet_create(NULL,
                                        sizeof(*encPacket) + AES_GCM_TAG_LENGTH + sizeof(*packet) + paylen,
                                        flags);
        if (enetPacket == NULL) {
            return false;
        }

        // We (ab)use the enetMutex to protect currentEnetSequenceNumber and the cipherContext
        // used inside encryptJumboControlMessage().
        PltLockMutex(&enetMutex);

        encPacket = (PNVCTL_ENCRYPTED_PACKET_HEADER_JUMBO)enetPacket->data;
        encPacket->encryptedHeaderType = 0x0002;
        encPacket->length = sizeof(encPacket->seq) + AES_GCM_TAG_LENGTH + sizeof(*packet) + paylen;
        encPacket->seq = currentEnetSequenceNumber++;

        // Construct the plaintext data for encryption
        packet = (PNVCTL_ENET_PACKET_HEADER_V1)(((unsigned char*)(encPacket + 1)) + AES_GCM_TAG_LENGTH);
        packet->type = ptype;
        memcpy(&packet[1], payload, paylen);

        // Encrypt the data into the final packet (and byteswap for BE machines)
        if (!encryptJumboControlMessage(encPacket, packet, paylen)) {
            Limelog("Failed to encrypt control stream message\n");
            enet_packet_destroy(enetPacket);
            PltUnlockMutex(&enetMutex);
            return false;
        }
    }
    else {
        Limelog("Server does not support jumbo control messages!\n");
        return false;
    }

    // enetMutex still locked here

    volatile bool packetFreed = false;

    // Set a callback to use to let us know if the packet has been freed.
    // Freeing can only happen when the packet is acked or send fails.
    enetPacket->userData = (void*)&packetFreed;
    enetPacket->freeCallback = enetPacketFreeCb;

    // Always use channel 0 for GFE and if the requested channel exceeds
    // the peer's supported channel count.
    if (!IS_SUNSHINE() || channelId >= peer->channelCount) {
        channelId = 0;
    }

    // Queue the packet to be sent
    err = enet_peer_send(peer, channelId, enetPacket);
    bool packetQueued = (err == 0);

    // If there is no more data coming soon, send the packet now
    if (!moreData && packetQueued) {
        err = enet_host_service(client, NULL, 0);

        // Wait until the packet is actually sent to provide backpressure on senders
        // sending small packets (like the input thread sending mouse/keyboard/gamepad data)
        if (paylen < (ENET_HOST_DEFAULT_MTU - 128) && (flags & ENET_PACKET_FLAG_RELIABLE)) {
            // Don't wait longer than 10 milliseconds to avoid blocking callers for too long
            for (int i = 0; err >= 0 && i < 10; i++) {
                // Break on disconnected, acked/freed, or sent (pending ack).
                if (peer->state != ENET_PEER_STATE_CONNECTED || packetFreed || isPacketSentWaitingForAck(enetPacket)) {
                    break;
                }

                // Release the lock before sleeping to allow another thread to send/receive
                PltUnlockMutex(&enetMutex);
                PltSleepMs(1);
                PltLockMutex(&enetMutex);

                // Try to send the packet again
                err = enet_host_service(client, NULL, 0);
            }

            if (err >= 0 && peer->state == ENET_PEER_STATE_CONNECTED && !packetFreed && !isPacketSentWaitingForAck(enetPacket)) {
                Limelog("Control message took over 10 ms to send (net latency: %u ms | packet loss: %f%%)\n",
                        peer->roundTripTime, peer->packetLoss / (float)ENET_PEER_PACKET_LOSS_SCALE);
            }
        }
    }

    // Remove the free callback now that the packet was sent
    if (!packetFreed) {
        enetPacket->userData = NULL;
        enetPacket->freeCallback = NULL;
    }

    PltUnlockMutex(&enetMutex);

    if (err < 0) {
        Limelog("Failed to send ENet control packet\n");
        if (!packetQueued) {
            enet_packet_destroy(enetPacket);
        }
        return false;
    }

    return true;
}

// ENet's packet throttle drops a share of the unreliable packets at the sender
// whenever a reliable packet's round trip is slower than the best of the previous
// 5 seconds plus twice the variance (1 in 32 after one such round trip, more with
// each further one).
// Our periodic ping feeds it 10 round trips per second, so on jittery links (Wi-Fi,
// VPN) it regularly discards some of the input we send unreliably (touch, pen and
// controller motion/touchpad events). Those packets are tiny, so dropping them
// relieves no congestion, but each one lost is a visible hitch in the motion.
//
// Keep the throttle fully open: with no deceleration, a slow round trip can't lower
// it. This must be done after the connection is established, because ENet validates
// the throttle parameters echoed by the host during the handshake. It only changes
// our local send behavior. Nothing is sent to the host.
static void disableEnetPacketThrottle(ENetPeer* enetPeer) {
    enetPeer->packetThrottleDeceleration = 0;
    enetPeer->packetThrottle = enetPeer->packetThrottleLimit;
}

// The control peer's default timeout: a silent host (or network) ends the stream after this.
#define CONTROL_PEER_TIMEOUT_MS 10000
// Upper bound for LiSetNetworkGracePeriodMs(), so a bogus value cannot hang a dead stream for hours.
#define CONTROL_PEER_MAX_GRACE_MS 600000

static int networkGracePeriodMs;

void LiSetNetworkGracePeriodMs(int gracePeriodMs) {
    if (gracePeriodMs <= 0) {
        gracePeriodMs = 0;
    }
    else if (gracePeriodMs > CONTROL_PEER_MAX_GRACE_MS) {
        gracePeriodMs = CONTROL_PEER_MAX_GRACE_MS;
    }
    networkGracePeriodMs = gracePeriodMs;
}

// The control peer timeout for the next connection: the default, or a longer network grace period.
static enet_uint32 controlPeerTimeoutMs(void) {
    return networkGracePeriodMs > CONTROL_PEER_TIMEOUT_MS ? (enet_uint32)networkGracePeriodMs : CONTROL_PEER_TIMEOUT_MS;
}

// Set the peer timeout and limit backoff to 2x RTT. ENet already treats "no route" send errors
// (ENETUNREACH, EHOSTUNREACH, ...) as packet loss, so during a Wi-Fi roam or dropout this
// timeout is what ends the stream.
static void setControlPeerTimeout(ENetPeer* enetPeer) {
    enet_uint32 timeoutMs = controlPeerTimeoutMs();
    enet_peer_timeout(enetPeer, 2, timeoutMs, timeoutMs);
    if (timeoutMs != CONTROL_PEER_TIMEOUT_MS) {
        Limelog("Control peer timeout: %u ms (network grace period)\n", (unsigned)timeoutMs);
    }
}

// This intercept function drops disconnect events to allow us to process
// pending receives first. It works around what appears to be a bug in ENet
// where pending disconnects can cause loss of unprocessed received data.
static int ignoreDisconnectIntercept(ENetHost* host, ENetEvent* event) {
    if (host->receivedDataLength >= sizeof(ENetProtocolCommandHeader)) {
        ENetProtocolHeader* protoHeader = (ENetProtocolHeader*)host->receivedData;
        enet_uint16 peerID = ENET_NET_TO_HOST_16(protoHeader->peerID);
        size_t headerSize = (peerID & ENET_PROTOCOL_HEADER_FLAG_SENT_TIME) ?
                            sizeof(ENetProtocolHeader) :
                            sizeof(ENetProtocolHeader) - sizeof(protoHeader->sentTime);
        ENetProtocolDisconnect* disconnect;

        // ENet appends the checksum after the optional sentTime field.
        if (host->checksum != NULL) {
            headerSize += sizeof(enet_uint32);
        }

        // A disconnect datagram contains exactly one disconnect command.
        if (host->receivedDataLength != headerSize + sizeof(ENetProtocolDisconnect)) {
            return 0;
        }

        disconnect = (ENetProtocolDisconnect*)(host->receivedData + headerSize);
        enet_uint8 sessionID = (peerID & ENET_PROTOCOL_HEADER_SESSION_MASK) >> ENET_PROTOCOL_HEADER_SESSION_SHIFT;

        peerID &= ~(ENET_PROTOCOL_HEADER_FLAG_MASK | ENET_PROTOCOL_HEADER_SESSION_MASK);

        // This runs before ENet validates the packet at all, so only act on disconnects
        // that are addressed to our peer and come from the address we're talking to.
        // Anything else is left for ENet's own processing.
        if (peer == NULL ||
            peerID != peer->incomingPeerID ||
            sessionID != peer->incomingSessionID ||
            !enet_address_equal(&host->receivedPeerAddress, &peer->address)) {
            return 0;
        }

        if ((disconnect->header.command & ENET_PROTOCOL_COMMAND_MASK) == ENET_PROTOCOL_COMMAND_DISCONNECT) {
            Limelog("ENet disconnect event pending\n");
            atomic_store_explicit(&disconnectPending, true, memory_order_relaxed);
            if (event) {
                event->type = ENET_EVENT_TYPE_NONE;
            }
            return 1;
        }
    }

    return 0;
}
static bool canBatchAsyncCallback(void* current, void* next) {
    PQUEUED_ASYNC_CALLBACK a = current, b = next;
    if (a->packetType != b->packetType) return false;
    switch (a->packetType) {
    case PTYPE_RUMBLE_DATA: return a->data.rumble.controllerNumber == b->data.rumble.controllerNumber;
    case PTYPE_RUMBLE_TRIGGER_DATA: return a->data.rumbleTriggers.controllerNumber == b->data.rumbleTriggers.controllerNumber;
    case PTYPE_SET_RGB_LED: return a->data.setControllerLed.controllerNumber == b->data.setControllerLed.controllerNumber;
    case PTYPE_HDR_INFO: return true;
    default: return false;
    }
}

static void asyncCallbackThreadFunc(void* context) {
    PQUEUED_ASYNC_CALLBACK queuedCb, nextCb;

    while (LbqWaitForQueueElement(&asyncCallbackQueue, (void**)&queuedCb) == LBQ_SUCCESS) {
        // Priority insertion can replace queued items. Match and take ownership
        // under one lock instead of dereferencing a borrowed peek after unlocking.
        while (LbqPollQueueElementMatching(&asyncCallbackQueue, (void**)&nextCb,
                canBatchAsyncCallback, queuedCb) == LBQ_SUCCESS) {
            free(queuedCb);
            queuedCb = nextCb;
        }
        switch (queuedCb->packetType) {
        case PTYPE_RUMBLE_DATA:
            ListenerCallbacks.rumble(queuedCb->data.rumble.controllerNumber,
                                     queuedCb->data.rumble.lowFreqRumble,
                                     queuedCb->data.rumble.highFreqRumble);
            break;
        case PTYPE_RUMBLE_TRIGGER_DATA:
            ListenerCallbacks.rumbleTriggers(queuedCb->data.rumbleTriggers.controllerNumber,
                                             queuedCb->data.rumbleTriggers.leftTriggerMotor,
                                             queuedCb->data.rumbleTriggers.rightTriggerMotor);
            break;
        case PTYPE_SET_RGB_LED:
            ListenerCallbacks.setControllerLED(queuedCb->data.setControllerLed.controllerNumber,
                                               queuedCb->data.setControllerLed.r,
                                               queuedCb->data.setControllerLed.g,
                                               queuedCb->data.setControllerLed.b);
            break;
        case PTYPE_HDR_INFO:
            // HDR state is maintained globally, so we just invoke the client callback here.
            ListenerCallbacks.setHdrMode(LiGetCurrentHostDisplayHdrMode());
            break;

        case PTYPE_SET_MOTION_EVENT:
            // These events are infrequent and cannot be batched
            ListenerCallbacks.setMotionEventState(queuedCb->data.setMotionEventState.controllerNumber,
                                                  queuedCb->data.setMotionEventState.motionType,
                                                  queuedCb->data.setMotionEventState.reportRateHz);
            break;
        case PTYPE_DS_ADAPTIVE_TRIGGERS:
            ListenerCallbacks.setAdaptiveTriggers(queuedCb->data.dsAdaptiveTrigger.controllerNumber,
                                                  queuedCb->data.dsAdaptiveTrigger.eventFlags,
                                                  queuedCb->data.dsAdaptiveTrigger.typeLeft,
                                                  queuedCb->data.dsAdaptiveTrigger.typeRight,
                                                  queuedCb->data.dsAdaptiveTrigger.left,
                                                  queuedCb->data.dsAdaptiveTrigger.right);
            break;
        case PTYPE_STEAM_HAPTIC:
            // Pulses/commands remain events; 0x80 state and explicit stops may be
            // coalesced at insertion, after intervening effects.
            if (SteamHapticCallback) {
                SteamHapticCallback(queuedCb->data.steamHaptic.controllerNumber,
                                    queuedCb->data.steamHaptic.length,
                                    queuedCb->data.steamHaptic.report);
            }
            break;
        case PTYPE_STEAM_SETTINGS:
            // Settings writes are events delivered whole and in order: a chunk of a
            // longer write must not replace or outrun its siblings.
            if (SteamSettingsCallback) {
                SteamSettingsCallback(queuedCb->data.steamSettings.controllerNumber,
                                      queuedCb->data.steamSettings.command,
                                      queuedCb->data.steamSettings.count,
                                      queuedCb->data.steamSettings.triples);
            }
            break;
        default:
            // Unhandled packet type from queueAsyncCallback()
            LC_ASSERT(false);
            break;
        }

        free(queuedCb);
    }
}

static bool needsAsyncCallback(unsigned short packetType) {
    return packetType == PTYPE_RUMBLE_DATA ||
           packetType == PTYPE_RUMBLE_TRIGGER_DATA ||
           packetType == PTYPE_SET_MOTION_EVENT ||
           packetType == PTYPE_SET_RGB_LED ||
           packetType == PTYPE_HDR_INFO ||
           packetType == PTYPE_DS_ADAPTIVE_TRIGGERS ||
           packetType == PTYPE_STEAM_HAPTIC ||
           packetType == PTYPE_STEAM_SETTINGS;
}

// Return a stop key including both report family and actuator mask.
// Keep families distinct: do not assume their hardware stop effects are interchangeable.
static unsigned steam_haptic_stop_key(const unsigned char *report, unsigned length) {
    if (length >= 10 && report[0] == 0x80 &&
            report[4] == 0 && report[5] == 0 && report[7] == 0 && report[8] == 0) {
        return (0x80u << 2) | 3;
    }
    if (length < 2 || report[1] > 2) return 0;
    if ((length >= 8 && report[0] == 0x81 &&
            ((report[2] == 0 && report[3] == 0) || (report[6] == 0 && report[7] == 0))) ||
            (length >= 4 && report[0] == 0x82 && report[2] == 0)) {
        return ((unsigned)report[0] << 2) | (report[1] == 2 ? 3 : 1u << report[1]);
    }
    return 0;
}

// Small distinct value per async callback packet type, for asyncCallbackStateKey()
static unsigned asyncCallbackKind(unsigned short packetType) {
    switch (packetType) {
    case PTYPE_RUMBLE_DATA: return 1;
    case PTYPE_RUMBLE_TRIGGER_DATA: return 2;
    case PTYPE_SET_MOTION_EVENT: return 3;
    case PTYPE_SET_RGB_LED: return 4;
    case PTYPE_HDR_INFO: return 5;
    case PTYPE_DS_ADAPTIVE_TRIGGERS: return 6;
    case PTYPE_STEAM_HAPTIC: return 7;
    case PTYPE_STEAM_SETTINGS: return 8;
    default: return 0;
    }
}

// A non-zero key names a piece of controller feedback state (only the newest value
// matters); zero means an event that must be delivered as it arrived.
static uint32_t asyncCallbackStateKey(void* value) {
    PQUEUED_ASYNC_CALLBACK cb = value;
    unsigned controller = 0, subkey = 0;
    switch (cb->packetType) {
    case PTYPE_RUMBLE_DATA: controller = cb->data.rumble.controllerNumber; break;
    case PTYPE_RUMBLE_TRIGGER_DATA: controller = cb->data.rumbleTriggers.controllerNumber; break;
    case PTYPE_SET_RGB_LED: controller = cb->data.setControllerLed.controllerNumber; break;
    case PTYPE_SET_MOTION_EVENT:
        controller = cb->data.setMotionEventState.controllerNumber;
        subkey = cb->data.setMotionEventState.motionType;
        if (subkey != 1 && subkey != 2) return 0;
        break;
    case PTYPE_DS_ADAPTIVE_TRIGGERS:
        controller = cb->data.dsAdaptiveTrigger.controllerNumber;
        subkey = cb->data.dsAdaptiveTrigger.eventFlags & (DS_EFFECT_LEFT_TRIGGER | DS_EFFECT_RIGHT_TRIGGER);
        if (subkey == 0) return 0;
        break;
    case PTYPE_STEAM_HAPTIC:
        controller = cb->data.steamHaptic.controllerNumber;
        subkey = cb->data.steamHaptic.length >= 10 && cb->data.steamHaptic.report[0] == 0x80 ? (0x80u << 2) | 3 :
            steam_haptic_stop_key(cb->data.steamHaptic.report, cb->data.steamHaptic.length);
        if (subkey == 0) return 0;
        break;
    case PTYPE_HDR_INFO: break;
    case PTYPE_STEAM_SETTINGS: return 0;  // never coalesced (each chunk carries distinct ids); bounded on its own
    default: return 0;
    }
    if (controller >= 16) return 0;
    return ((uint32_t)asyncCallbackKind(cb->packetType) << 24) | (controller << 16) | subkey;
}

static bool isCallbackState(void* value) { return asyncCallbackStateKey(value) != 0; }
// A settings chunk is an event (never coalesced), but one a burst of haptic events must not
// evict: the controller would apply the write with a chunk missing. It has its own bound.
static bool isSettingsCallback(void* value) { return ((PQUEUED_ASYNC_CALLBACK)value)->packetType == PTYPE_STEAM_SETTINGS; }
static bool sameCallbackState(void* a, void* b) {
    uint32_t key = asyncCallbackStateKey(a);
    return key != 0 && key == asyncCallbackStateKey(b);
}

static void queueAsyncCallback(PNVCTL_ENET_PACKET_HEADER_V1 ctlHdr, int packetLength) {
    BYTE_BUFFER bb;
    PQUEUED_ASYNC_CALLBACK queuedCb;
    void* displaced = NULL;
    int err;
    bool valid = true;

    if (packetLength < (int)sizeof(*ctlHdr)) {
        return;
    }

    LC_ASSERT(needsAsyncCallback(ctlHdr->type));

    queuedCb = malloc(sizeof(*queuedCb));
    if (!queuedCb) {
        return;
    }

    BbInitializeWrappedBuffer(&bb, (char*)ctlHdr, sizeof(*ctlHdr), packetLength - sizeof(*ctlHdr), BYTE_ORDER_LITTLE);

    queuedCb->packetType = ctlHdr->type;

    if (ctlHdr->type == PTYPE_RUMBLE_DATA) {
        valid = BbAdvanceBuffer(&bb, 4) &&
                BbGet16(&bb, &queuedCb->data.rumble.controllerNumber) &&
                BbGet16(&bb, &queuedCb->data.rumble.lowFreqRumble) &&
                BbGet16(&bb, &queuedCb->data.rumble.highFreqRumble);

    }
    else if (ctlHdr->type == PTYPE_RUMBLE_TRIGGER_DATA) {
        valid = BbGet16(&bb, &queuedCb->data.rumbleTriggers.controllerNumber) &&
                BbGet16(&bb, &queuedCb->data.rumbleTriggers.leftTriggerMotor) &&
                BbGet16(&bb, &queuedCb->data.rumbleTriggers.rightTriggerMotor);

    }
    else if (ctlHdr->type == PTYPE_SET_MOTION_EVENT) {
        valid = BbGet16(&bb, &queuedCb->data.setMotionEventState.controllerNumber) &&
                BbGet16(&bb, &queuedCb->data.setMotionEventState.reportRateHz) &&
                BbGet8(&bb, &queuedCb->data.setMotionEventState.motionType);

    }
    else if (ctlHdr->type == PTYPE_SET_RGB_LED) {
        valid = BbGet16(&bb, &queuedCb->data.setControllerLed.controllerNumber) &&
                BbGet8(&bb, &queuedCb->data.setControllerLed.r) &&
                BbGet8(&bb, &queuedCb->data.setControllerLed.g) &&
                BbGet8(&bb, &queuedCb->data.setControllerLed.b);

    }
    else if (ctlHdr->type == PTYPE_HDR_INFO) {
    }
    else if (ctlHdr->type == PTYPE_DS_ADAPTIVE_TRIGGERS){
        valid = BbGet16(&bb, &queuedCb->data.dsAdaptiveTrigger.controllerNumber) &&
                BbGet8(&bb, &queuedCb->data.dsAdaptiveTrigger.eventFlags) &&
                BbGet8(&bb, &queuedCb->data.dsAdaptiveTrigger.typeLeft) &&
                BbGet8(&bb, &queuedCb->data.dsAdaptiveTrigger.typeRight) &&
                BbGetBytes(&bb, queuedCb->data.dsAdaptiveTrigger.left, DS_EFFECT_PAYLOAD_SIZE) &&
                BbGetBytes(&bb, queuedCb->data.dsAdaptiveTrigger.right, DS_EFFECT_PAYLOAD_SIZE);
    }
    else if (ctlHdr->type == PTYPE_STEAM_HAPTIC) {
        // Registered through LiStartConnectionWithSteamController(); without it the host should
        // never send these (the client did not advertise the capability), so just drop them.
        if (SteamHapticCallback == NULL ||
                !BbGet16(&bb, &queuedCb->data.steamHaptic.controllerNumber) ||
                !BbGet8(&bb, &queuedCb->data.steamHaptic.length) ||
                !BbGetBytes(&bb, queuedCb->data.steamHaptic.report, STEAM_HAPTIC_REPORT_MAX) ||
                queuedCb->data.steamHaptic.length < 2 ||
                queuedCb->data.steamHaptic.length > STEAM_HAPTIC_REPORT_MAX) {
            // The wire always carries the full fixed-size report array. ByteBuffer
            // zero-fills failed reads, so ignoring their result fabricates a report.
            free(queuedCb);
            return;
        }
    }
    else if (ctlHdr->type == PTYPE_STEAM_SETTINGS) {
        // Fixed-size wire format: controller, command, count, then the full triple
        // array. A short packet, an unknown command, or a count the command or the
        // array cannot carry is dropped rather than applied in part.
        if (SteamSettingsCallback == NULL ||
                !BbGet16(&bb, &queuedCb->data.steamSettings.controllerNumber) ||
                !BbGet8(&bb, &queuedCb->data.steamSettings.command) ||
                !BbGet8(&bb, &queuedCb->data.steamSettings.count) ||
                !BbGetBytes(&bb, queuedCb->data.steamSettings.triples, STEAM_SETTINGS_PAYLOAD_SIZE) ||
                queuedCb->data.steamSettings.count > STEAM_SETTINGS_TRIPLES_MAX ||
                (queuedCb->data.steamSettings.command == STEAM_SETTINGS_SET_VALUES
                    ? queuedCb->data.steamSettings.count == 0
                    : queuedCb->data.steamSettings.command != STEAM_SETTINGS_LOAD_DEFAULTS ||
                      queuedCb->data.steamSettings.count != 0)) {
            free(queuedCb);
            return;
        }
    }
    else {
        // Unhandled packet type from needsAsyncCallback()
        LC_ASSERT(false);
        free(queuedCb);
        return;
    }

    if (!valid) {
        // Failed ByteBuffer reads fabricate zero-valued fields. A partial state
        // must not invoke a callback or displace a complete pending update.
        free(queuedCb);
        return;
    }

    // State (the newest rumble/LED/trigger value, a Steam haptic stop) replaces its queued
    // predecessor in place; ordinary events keep their arrival order and are bounded to 32;
    // Steam settings chunks are reserved events with their own bound that a haptic burst
    // cannot evict.
    err = LbqOfferQueueItemClassed(&asyncCallbackQueue, queuedCb, &queuedCb->entry,
        sameCallbackState, isCallbackState, 32, isSettingsCallback, STEAM_SETTINGS_QUEUE_LIMIT, &displaced);
    free(displaced);
    if (err != LBQ_SUCCESS) {
        Limelog("Failed to queue async callback: %d\n", err);
        free(queuedCb);
    }
}

static void controlReceiveThreadFunc(void* context) {
    int err;

    PltSetCurrentThreadLatencySensitive("ControlRecv");

    while (!PltIsThreadInterrupted(&controlReceiveThread)) {
        ENetEvent event;
        enet_uint32 waitTimeMs = 0;
        bool noReliableDataInFlight = false;

        PltLockMutex(&enetMutex);

        // Poll for new packets and process retransmissions
        err = serviceEnetHost(client, &event, 0);

        // Compute the next time we need to wake up to handle
        // the RTO timer or a ping.
        if (err == 0) {
            if (ENET_TIME_LESS(peer->nextTimeout, client->serviceTime)) {
                // This can happen when we have no unacked reliable messages
                waitTimeMs = 10;
                noReliableDataInFlight = true;
            }
            else {
                // We add 1 ms just to ensure we're unlikely to undershoot the sleep() and have to
                // do a tiny sleep for another iteration before the timeout is ready to be serviced.
                waitTimeMs = ENET_TIME_DIFFERENCE(peer->nextTimeout, client->serviceTime) + 1;
            }

            // Ensure we don't sleep through a ping
            if (peer->lastReceiveTime && peer->lastSendTime) {
                enet_uint32 timeSinceLastRecv = ENET_TIME_DIFFERENCE(client->serviceTime, peer->lastReceiveTime);
                enet_uint32 timeSinceLastSend = ENET_TIME_DIFFERENCE(client->serviceTime, peer->lastSendTime);
                enet_uint32 timeSinceLastComm = MIN(timeSinceLastSend, timeSinceLastRecv);

                if (timeSinceLastComm >= peer->pingInterval) {
                    // Ping is due now for this peer
                    waitTimeMs = 0;
                } else {
                    waitTimeMs = MIN(waitTimeMs, peer->pingInterval - timeSinceLastComm);
                }
            }
            else {
                waitTimeMs = MIN(waitTimeMs, peer->pingInterval);
            }
        }

        PltUnlockMutex(&enetMutex);

        if (err == 0) {
            // Handle a pending disconnect after unsuccessfully polling
            // for new events to handle.
            if (atomic_load_explicit(&disconnectPending, memory_order_relaxed)) {
                PltLockMutex(&enetMutex);
                // Wait 100 ms for pending receives after a disconnect and
                // 1 second for the pending disconnect to be processed after
                // removing the intercept callback.
                err = serviceEnetHost(client, &event, client->intercept ? 100 : 1000);
                if (err == 0) {
                    if (client->intercept) {
                        // Now that no pending receive events remain, we can
                        // remove our intercept hook and allow the server's
                        // disconnect to be processed as expected. We will wait
                        // 1 second for this disconnect to be processed before
                        // we tear down the connection anyway.
                        client->intercept = NULL;
                        PltUnlockMutex(&enetMutex);
                        continue;
                    }
                    else {
                        // The 1 second timeout has expired with no disconnect event
                        // retransmission after the first notification. We can only
                        // assume the server died tragically, so go ahead and tear down.
                        PltUnlockMutex(&enetMutex);
                        Limelog("Disconnect event timeout expired\n");
                        ListenerCallbacks.connectionTerminated(-1);
                        return;
                    }
                }
                else {
                    PltUnlockMutex(&enetMutex);
                }
            }
            else {
                // Nothing wakes this thread when the input thread sends a packet. If nothing
                // reliable was in flight when we computed the wait time above, an input packet
                // sent during the 10 ms wait would have its retransmission timer serviced up
                // to 10 ms late if it's lost. While input is flowing (a packet sent in the last
                // 50 ms), wake up every millisecond instead. If something was already in flight,
                // its timeout is the earliest one, so the wait time computed above is correct.
                if (noReliableDataInFlight &&
                    (uint32_t)PltGetMillis() - atomic_load_explicit(&lastInputSendTimeMs, memory_order_relaxed) < 50) {
                    waitTimeMs = MIN(waitTimeMs, 1);
                }

                // No events ready - wait for readability or a local RTO timer to expire
                enet_uint32 condition = ENET_SOCKET_WAIT_RECEIVE;
                enet_socket_wait(client->socket, &condition, waitTimeMs);
                continue;
            }
        }

        if (err < 0) {
            // The error from serviceEnetHost() should be propagated via LastSocketError()
            LC_ASSERT(err == -1);

            err = LastSocketFail();
            Limelog("Control stream connection failed: %d\n", err);
            ListenerCallbacks.connectionTerminated(err);
            return;
        }

        if (event.type == ENET_EVENT_TYPE_RECEIVE) {
            const uint64_t captureClockReceivedUs = CaptureTimingEnabled ? LiGetMicroseconds() : 0;
            PNVCTL_ENET_PACKET_HEADER_V1 ctlHdr;
            int packetLength;

            if (event.packet->dataLength < sizeof(*ctlHdr)) {
                Limelog("Discarding runt control packet: %zu < %d\n", event.packet->dataLength, (int)sizeof(*ctlHdr));
                enet_packet_destroy(event.packet);
                continue;
            }

            ctlHdr = (PNVCTL_ENET_PACKET_HEADER_V1)event.packet->data;
            ctlHdr->type = LE16(ctlHdr->type);

            // V2 headers can be interpreted as V1 headers for the purpose of examining type,
            // so this check is safe.
            if (ctlHdr->type == 0x0001) {
                PNVCTL_ENCRYPTED_PACKET_HEADER encHdr;

                if (event.packet->dataLength < sizeof(NVCTL_ENCRYPTED_PACKET_HEADER)) {
                    Limelog("Discarding runt encrypted control packet: %zu < %d\n", event.packet->dataLength, (int)sizeof(NVCTL_ENCRYPTED_PACKET_HEADER));
                    enet_packet_destroy(event.packet);
                    continue;
                }

                // encryptedHeaderType is already byteswapped by aliasing through ctlHdr above
                encHdr = (PNVCTL_ENCRYPTED_PACKET_HEADER)event.packet->data;
                encHdr->length = LE16(encHdr->length);
                encHdr->seq = LE32(encHdr->seq);

                ctlHdr = NULL;
                packetLength = (int)event.packet->dataLength;
                if (!decryptControlMessageToV1(event.channelID, encHdr, packetLength, &ctlHdr, &packetLength)) {
                    Limelog("Failed to decrypt control packet of size %zu\n", event.packet->dataLength);
                    enet_packet_destroy(event.packet);
                    continue;
                }

                // We need to byteswap the unsealed header too
                ctlHdr->type = LE16(ctlHdr->type);
            }
            else if (ctlHdr->type == 0x0002) {
                PNVCTL_ENCRYPTED_PACKET_HEADER_JUMBO encHdr;

                if (event.packet->dataLength < sizeof(NVCTL_ENCRYPTED_PACKET_HEADER_JUMBO)) {
                    Limelog("Discarding runt jumbo encrypted control packet: %zu < %d\n", event.packet->dataLength, (int)sizeof(NVCTL_ENCRYPTED_PACKET_HEADER_JUMBO));
                    enet_packet_destroy(event.packet);
                    continue;
                }

                // encryptedHeaderType is already byteswapped by aliasing through ctlHdr above
                encHdr = (PNVCTL_ENCRYPTED_PACKET_HEADER_JUMBO)event.packet->data;
                encHdr->length = LE32(encHdr->length);
                encHdr->seq = LE32(encHdr->seq);

                ctlHdr = NULL;
                packetLength = (int)event.packet->dataLength;
                if (!decryptJumboControlMessageToV1(event.channelID, encHdr, packetLength, &ctlHdr, &packetLength)) {
                    Limelog("Failed to decrypt jumbo control packet of size %zu\n", event.packet->dataLength);
                    enet_packet_destroy(event.packet);
                    continue;
                }

                // We need to byteswap the unsealed header too
                ctlHdr->type = LE16(ctlHdr->type);
            }
            else {
                LC_ASSERT_VT(false);
                Limelog("Discarding unencrypted packet on encrypted control stream: %04x\n", ctlHdr->type);
                enet_packet_destroy(event.packet);
                continue;
            }

            // We're done with the packet struct
            enet_packet_destroy(event.packet);

            // All below codepaths must free ctlHdr!!!

            if (CaptureTimingEnabled && ctlHdr->type == CAPTURE_CLOCK_REPLY) {
                acceptCaptureClockReply((char*)(ctlHdr + 1), packetLength - sizeof(*ctlHdr), captureClockReceivedUs);
                free(ctlHdr);
                continue;
            }

            // Process HDR data immediately to update global HDR enabled state and HDR metadata.
            // The actual client callback will be invoked in the async callback thread.
            if (ctlHdr->type == PTYPE_HDR_INFO) {
                BYTE_BUFFER bb;
                uint8_t enableByte;

                BbInitializeWrappedBuffer(&bb, (char*)ctlHdr, sizeof(*ctlHdr), packetLength - sizeof(*ctlHdr), BYTE_ORDER_LITTLE);

                PltLockMutex(&hdrMutex);

                BbGet8(&bb, &enableByte);
                if (IS_SUNSHINE()) {
                    // Zero the metadata buffer to properly handle older servers if we have to add new fields
                    memset(&hdrMetadata, 0, sizeof(hdrMetadata));

                    // Sunshine sends HDR metadata in this message too
                    for (int i = 0; i < 3; i++) {
                        BbGet16(&bb, &hdrMetadata.displayPrimaries[i].x);
                        BbGet16(&bb, &hdrMetadata.displayPrimaries[i].y);
                    }
                    BbGet16(&bb, &hdrMetadata.whitePoint.x);
                    BbGet16(&bb, &hdrMetadata.whitePoint.y);
                    BbGet16(&bb, &hdrMetadata.maxDisplayLuminance);
                    BbGet16(&bb, &hdrMetadata.minDisplayLuminance);
                    BbGet16(&bb, &hdrMetadata.maxContentLightLevel);
                    BbGet16(&bb, &hdrMetadata.maxFrameAverageLightLevel);
                    BbGet16(&bb, &hdrMetadata.maxFullFrameLuminance);
                }

                atomic_store_explicit(&hdrEnabled, enableByte != 0, memory_order_release);

                PltUnlockMutex(&hdrMutex);
            }

            // Process client callbacks in a separate thread
            if (ctlHdr->type == ML_HAPTICS_PACKET_TYPE) {
                const uint8_t* payload = (const uint8_t*)(ctlHdr + 1);
                if (packetLength >= (int)sizeof(*ctlHdr) &&
                    MlHapticsValidate(payload, packetLength - sizeof(*ctlHdr)) &&
                    ListenerCallbacks.controllerHaptics) {
                    ListenerCallbacks.controllerHaptics(MlHapticsRead16(payload + 2),
                        MlHapticsRead32(payload + 4), payload + ML_HAPTICS_HEADER_SIZE,
                        MlHapticsRead16(payload + 8));
                }
            }
            else if (ctlHdr->type == ML_SPEAKER_PCM_PACKET_TYPE) {
                const uint8_t* payload = (const uint8_t*)(ctlHdr + 1);
                if (packetLength >= (int)sizeof(*ctlHdr) &&
                    MlSpeakerPcmValidate(payload, packetLength - sizeof(*ctlHdr)) &&
                    ControllerSpeakerPcmCallback) {
                    ControllerSpeakerPcmCallback(MlSpeakerRead16(payload + 2), MlSpeakerRead64(payload + 24),
                        MlSpeakerRead32(payload + 4), MlSpeakerRead32(payload + 8),
                        MlSpeakerRead64(payload + 12), MlSpeakerRead16(payload + 22),
                        payload + ML_SPEAKER_PCM_HEADER_SIZE, MlSpeakerRead16(payload + 20));
                }
            }
            else if (needsAsyncCallback(ctlHdr->type)) {
                queueAsyncCallback(ctlHdr, packetLength);
            }
            else if (ctlHdr->type == PTYPE_TERMINATION) {
                BYTE_BUFFER bb;


                uint32_t terminationErrorCode;

                if (packetLength >= 6) {
                    // This is the extended termination message which contains a full HRESULT
                    BbInitializeWrappedBuffer(&bb, (char*)ctlHdr, sizeof(*ctlHdr), packetLength - sizeof(*ctlHdr), BYTE_ORDER_BIG);
                    BbGet32(&bb, &terminationErrorCode);

                    Limelog("Server notified termination reason: 0x%08x\n", terminationErrorCode);

                    // Normalize the termination error codes for specific values we recognize
                    switch (terminationErrorCode) {
                    case 0x800e9403: // NVST_DISCONN_SERVER_VIDEO_ENCODER_CONVERT_INPUT_FRAME_FAILED
                        terminationErrorCode = ML_ERROR_FRAME_CONVERSION;
                        break;
                    case 0x800e9302: // NVST_DISCONN_SERVER_VFP_PROTECTED_CONTENT
                        terminationErrorCode = ML_ERROR_PROTECTED_CONTENT;
                        break;
                    case 0x80030023: // NVST_DISCONN_SERVER_TERMINATED_CLOSED
                        if (atomic_load_explicit(&lastSeenFrame, memory_order_relaxed) != 0) {
                            // Pass error code 0 to notify the client that this was not an error
                            terminationErrorCode = ML_ERROR_GRACEFUL_TERMINATION;
                        }
                        else {
                            // We never saw a frame, so this is probably an error that caused
                            // NvStreamer to terminate prior to sending any frames.
                            terminationErrorCode = ML_ERROR_UNEXPECTED_EARLY_TERMINATION;
                        }
                        break;
                    default:
                        break;
                    }
                }
                else {
                    uint16_t terminationReason;

                    // This is the short termination message
                    BbInitializeWrappedBuffer(&bb, (char*)ctlHdr, sizeof(*ctlHdr), packetLength - sizeof(*ctlHdr), BYTE_ORDER_LITTLE);
                    BbGet16(&bb, &terminationReason);

                    Limelog("Server notified termination reason: 0x%04x\n", terminationReason);

                    // SERVER_TERMINATED_INTENDED
                    if (terminationReason == 0x0100) {
                        if (atomic_load_explicit(&lastSeenFrame, memory_order_relaxed) != 0) {
                            // Pass error code 0 to notify the client that this was not an error
                            terminationErrorCode = ML_ERROR_GRACEFUL_TERMINATION;
                        }
                        else {
                            // We never saw a frame, so this is probably an error that caused
                            // NvStreamer to terminate prior to sending any frames.
                            terminationErrorCode = ML_ERROR_UNEXPECTED_EARLY_TERMINATION;
                        }
                    }
                    else {
                        // Otherwise pass the reason unmodified
                        terminationErrorCode = terminationReason;
                    }
                }

                // The server may delay or omit ENET_EVENT_TYPE_DISCONNECT after
                // sending this termination message. The termination message should be
                // reliable enough to end the stream now, rather than waiting for an
                // explicit disconnect. The server will also not acknowledge our
                // disconnect message once it sends this message, so we mark the peer
                // as fully disconnected now to avoid delays waiting for an ack that
                // will never arrive.
                PltLockMutex(&enetMutex);
                enet_peer_disconnect_now(peer, 0);
                PltUnlockMutex(&enetMutex);
                ListenerCallbacks.connectionTerminated((int)terminationErrorCode);
                free(ctlHdr);
                return;
            }

            free(ctlHdr);
        }
        else if (event.type == ENET_EVENT_TYPE_DISCONNECT) {
            Limelog("Control stream received unexpected disconnect event\n");
            ListenerCallbacks.connectionTerminated(-1);
            return;
        }
    }
}

static void sendCaptureClockProbe(void) {
    const uint64_t now = LiGetMicroseconds();
    PltLockMutex(&captureClockMutex);
    const bool send = captureClockBeginProbe(&captureClock, now);
    PltUnlockMutex(&captureClockMutex);
    if (!send) {
        return;
    }

    char payload[8];
    BYTE_BUFFER buffer;
    BbInitializeWrappedBuffer(&buffer, payload, 0, sizeof(payload), BYTE_ORDER_LITTLE);
    BbPut64(&buffer, now);
    sendMessageEnet(CAPTURE_CLOCK_REQUEST, sizeof(payload), payload, CTRL_CHANNEL_GENERIC,
                    ENET_PACKET_FLAG_UNSEQUENCED, false);
}

static void lossStatsThreadFunc(void* context) {
    BYTE_BUFFER byteBuffer;
    char periodicPingPayload[8];

    BbInitializeWrappedBuffer(&byteBuffer, periodicPingPayload, 0, sizeof(periodicPingPayload), BYTE_ORDER_LITTLE);
    BbPut32(&byteBuffer, 4); // Length of payload
    BbPut32(&byteBuffer, 0); // Timestamp?

    while (!PltIsThreadInterrupted(&lossStatsThread)) {
        if (CaptureTimingEnabled) {
            sendCaptureClockProbe();
        }
        // For Sunshine servers, send the more detailed per-frame FEC messages
        if (IS_SUNSHINE()) {
            PQUEUED_FRAME_FEC_STATUS queuedFrameStatus;

            // Sunshine should always use ENet for control messages
            LC_ASSERT(peer != NULL);

            while (LbqPollQueueElement(&frameFecStatusQueue, (void**)&queuedFrameStatus) == LBQ_SUCCESS) {
                // Send as an unreliable packet, since it's not a critical message
                if (!sendMessageEnet(SS_FRAME_FEC_PTYPE,
                                     sizeof(queuedFrameStatus->fecStatus),
                                     &queuedFrameStatus->fecStatus,
                                     CTRL_CHANNEL_GENERIC,
                                     ENET_PACKET_FLAG_UNSEQUENCED,
                                     LbqGetItemCount(&frameFecStatusQueue) > 0)) {
                    Limelog("Loss Stats: Sending frame FEC status message failed: %d\n", (int)LastSocketError());
                    ListenerCallbacks.connectionTerminated(LastSocketFail());
                    free(queuedFrameStatus);
                    return;
                }

                free(queuedFrameStatus);
            }
        }

        // Send the message (and don't expect a response)
        //
        // NB: We send this periodic message as reliable to ensure the RTT is recomputed
        // regularly. This only happens when an ACK is received to a reliable packet.
        // Since the other traffic on this channel is unsequenced, it doesn't really
        // cause any negative HOL blocking side-effects.
        if (!sendMessageEnet(PTYPE_PERIODIC_PING,
                              sizeof(periodicPingPayload),
                              periodicPingPayload,
                              CTRL_CHANNEL_GENERIC,
                              ENET_PACKET_FLAG_RELIABLE,
                              false)) {
            Limelog("Loss Stats: Transaction failed: %d\n", (int)LastSocketError());
            ListenerCallbacks.connectionTerminated(LastSocketFail());
            return;
        }

        // Wait a bit
        PltSleepMsInterruptible(&lossStatsThread, PERIODIC_PING_INTERVAL_MS);
    }
}

static void requestIdrFrame(void) {
    // Send IDR frame request
    if (!sendMessageEnet(PTYPE_REQUEST_IDR_FRAME,
                         PAYLOAD_LEN_REQUEST_IDR_FRAME,
                         PAYLOAD_REQUEST_IDR_FRAME,
                         CTRL_CHANNEL_URGENT,
                         ENET_PACKET_FLAG_RELIABLE,
                         false)) {
        Limelog("Request IDR Frame: Transaction failed: %d\n", (int)LastSocketError());
        ListenerCallbacks.connectionTerminated(LastSocketFail());
        return;
    }

    Limelog("IDR frame request sent\n");
}

static void requestInvalidateReferenceFrames(uint32_t startFrame, uint32_t endFrame) {
    LC_ASSERT(!isBefore32(endFrame, startFrame));
    LC_ASSERT(isReferenceFrameInvalidationEnabled());

    SS_RFI_REQUEST payload = {
        .firstFrameIndex = LE32(startFrame),
        .lastFrameIndex = LE32(endFrame),
    };

    // Send the reference frame invalidation request
    if (!sendMessageEnet(SS_RFI_REQUEST_PTYPE,
                         sizeof(payload),
                         &payload,
                         CTRL_CHANNEL_URGENT,
                         ENET_PACKET_FLAG_RELIABLE,
                         false)) {
        Limelog("Request Invalidate Reference Frames: Transaction failed: %d\n", (int)LastSocketError());
        ListenerCallbacks.connectionTerminated(LastSocketFail());
        return;
    }

    Limelog("Invalidate reference frame request sent (%d to %d)\n", startFrame, endFrame);
}

static void confirmLongtermReferenceFrame(uint32_t frameIndex) {
    LC_ASSERT(isReferenceFrameInvalidationEnabled());

    SS_LTR_FRAME_ACK payload = {
        .frameIndex = LE32(frameIndex),
    };

    // Send LTR frame ACK and don't wait for response
    if (!sendMessageEnet(SS_LTR_FRAME_ACK_PTYPE,
                         sizeof(payload),
                         &payload,
                         CTRL_CHANNEL_URGENT,
                         ENET_PACKET_FLAG_RELIABLE,
                         false)) {
        Limelog("LTR frame ACK: Transaction failed: %d\n", (int)LastSocketError());
        ListenerCallbacks.connectionTerminated(LastSocketFail());
        return;
    }
}

static void referenceFrameControlFunc(void* context) {
    LC_ASSERT(isReferenceFrameInvalidationEnabled());

    while (!PltIsThreadInterrupted(&invalidateRefFramesThread)) {
        PQUEUED_REFERENCE_FRAME_CONTROL qfit;
        uint32_t invalidateStartFrame = 0;
        uint32_t invalidateEndFrame = 0;
        bool invalidate = false;

        // Wait for a reference frame control message or a request to shutdown
        if (LbqWaitForQueueElement(&referenceFrameControlQueue, (void**)&qfit) != LBQ_SUCCESS) {
            // Bail if we're stopping
            return;
        }

        do {
            if (qfit->invalidate) {
                if (!invalidate) {
                    invalidateStartFrame = qfit->startFrame;
                    invalidateEndFrame = qfit->endFrame;
                    invalidate = true;
                }
                else {
                    // Aggregate all lost frames into one range
                    LC_ASSERT(!isBefore32(qfit->endFrame, invalidateEndFrame));
                    invalidateEndFrame = qfit->endFrame;
                }
            }
            else {
                // Send LTR frame ACK
                confirmLongtermReferenceFrame(qfit->startFrame);
            }
            free(qfit);
        } while (LbqPollQueueElement(&referenceFrameControlQueue, (void**)&qfit) == LBQ_SUCCESS);

        if (invalidate) {
            // Send the reference frame invalidation request
            requestInvalidateReferenceFrames(invalidateStartFrame, invalidateEndFrame);
        }
    }
}

static void requestIdrFrameFunc(void* context) {
    while (!PltIsThreadInterrupted(&requestIdrFrameThread)) {
        PltWaitForEvent(&idrFrameRequiredEvent);
        PltClearEvent(&idrFrameRequiredEvent);

        if (atomic_load_explicit(&stopping, memory_order_relaxed)) {
            // Bail if we're stopping
            return;
        }

        // Any pending RFI requests and LTR frame ACK messages are now redundant
        freeBasicLbqList(LbqFlushQueueItems(&referenceFrameControlQueue));

        // Request the IDR frame
        requestIdrFrame();
    }
}

// Stops the control stream
int stopControlStream(void) {
    atomic_store_explicit(&stopping, true, memory_order_relaxed);
    LbqSignalQueueShutdown(&referenceFrameControlQueue);
    LbqSignalQueueShutdown(&frameFecStatusQueue);
    LbqSignalQueueDrain(&asyncCallbackQueue);
    PltSetEvent(&idrFrameRequiredEvent);

    // This must be set to stop in a timely manner
    LC_ASSERT(ConnectionInterrupted);

    PltInterruptThread(&lossStatsThread);
    PltInterruptThread(&requestIdrFrameThread);
    PltInterruptThread(&controlReceiveThread);
    PltInterruptThread(&asyncCallbackThread);

    PltJoinThread(&lossStatsThread);
    PltJoinThread(&requestIdrFrameThread);
    PltJoinThread(&controlReceiveThread);
    PltJoinThread(&asyncCallbackThread);

    // We will only have an RFI thread if RFI is enabled
    if (isReferenceFrameInvalidationEnabled()) {
        PltInterruptThread(&invalidateRefFramesThread);
        PltJoinThread(&invalidateRefFramesThread);
    }

    if (peer != NULL) {
        // Gracefully disconnect to ensure the remote host receives all of our final
        // outbound traffic, including any key up events that might be sent.
        gracefullyDisconnectEnetPeer(client, peer, CONTROL_STREAM_LINGER_TIMEOUT_SEC * 1000);
        peer = NULL;
    }
    if (client != NULL) {
        enet_host_destroy(client);
        client = NULL;
    }

    return 0;
}

// Called by the input stream to send a packet
int sendInputPacketOnControlStream(unsigned char* data, unsigned int length, uint8_t channelId, uint32_t flags, bool moreData) {
    // Send the input data (no reply expected)
    if (!sendMessageEnet(PTYPE_INPUT_DATA, length, data, channelId, flags, moreData)) {
        return -1;
    }

    atomic_store_explicit(&lastInputSendTimeMs, (uint32_t)PltGetMillis(), memory_order_relaxed);

    return 0;
}

// Called by the input stream to flush queued packets before a batching wait
void flushInputOnControlStream(void) {
    PltLockMutex(&enetMutex);
    enet_host_flush(client);
    PltUnlockMutex(&enetMutex);
}

bool isControlDataInTransit(void) {
    bool ret = false;

    PltLockMutex(&enetMutex);
    if (peer != NULL && peer->state == ENET_PEER_STATE_CONNECTED) {
        if (peer->reliableDataInTransit != 0) {
            ret = true;
        }
    }
    PltUnlockMutex(&enetMutex);

    return ret;
}

bool LiGetEstimatedRttInfo(uint32_t* estimatedRtt, uint32_t* estimatedRttVariance) {
    // Opportunistically update the cached RTT stats if nobody is using ENet right now
    if (PltTryLockMutex(&enetMutex)) {
        if (peer != NULL && peer->state == ENET_PEER_STATE_CONNECTED) {
            atomic_store_explicit(&lastEnetRttVariance, peer->roundTripTimeVariance, memory_order_relaxed);
            atomic_store_explicit(&lastEnetRtt, peer->roundTripTime, memory_order_release);
        }
        else {
            atomic_store_explicit(&lastEnetRttVariance, 0, memory_order_relaxed);
            atomic_store_explicit(&lastEnetRtt, 0, memory_order_release);
        }

        PltUnlockMutex(&enetMutex);
    }

    // Return the cached values to the caller (if present)
    uint32_t lastRtt = atomic_load_explicit(&lastEnetRtt, memory_order_acquire);
    if (lastRtt == 0) {
        return false;
    }

    if (estimatedRtt != NULL) {
        *estimatedRtt = lastRtt;
    }
    if (estimatedRttVariance != NULL) {
        *estimatedRttVariance = atomic_load_explicit(&lastEnetRttVariance, memory_order_relaxed);
    }

    return true;
}

// Starts the control stream
int startControlStream(void) {
    int err;
    ENetAddress remoteAddress, localAddress;
    ENetEvent event;

    LC_ASSERT(ControlPortNumber != 0);

    enet_address_set_address(&localAddress, (struct sockaddr *)&LocalAddr, AddrLen);
#ifdef __3DS__
    // binding to wildcard port is broken on the 3DS, so we need to define a port manually
    enet_address_set_port(&localAddress, htons(n3ds_udp_port++));
#else
    enet_address_set_port(&localAddress, 0); // Wildcard port
#endif

    enet_address_set_address(&remoteAddress, (struct sockaddr *)&RemoteAddr, AddrLen);
    enet_address_set_port(&remoteAddress, ControlPortNumber);

    // Create a client
    client = enet_host_create(RemoteAddr.ss_family,
                              LocalAddr.ss_family != 0 ? &localAddress : NULL,
                              1, CTRL_CHANNEL_COUNT, 0, 0);
    if (client == NULL) {
        atomic_store_explicit(&stopping, true, memory_order_relaxed);
        return -1;
    }

    client->intercept = ignoreDisconnectIntercept;

    // Enable high priority QoS marking on control stream traffic
    //
    // NB: It is important to do this before connecting because there's logic in the connect
    // retransmission code to detect QoS-intolerant routes and disable QoS marking for those.
    enet_socket_set_option (client->socket, ENET_SOCKOPT_QOS, 1);

    // Connect to the host
    peer = enet_host_connect(client, &remoteAddress, CTRL_CHANNEL_COUNT, ControlConnectData);
    if (peer == NULL) {
        atomic_store_explicit(&stopping, true, memory_order_relaxed);
        enet_host_destroy(client);
        client = NULL;
        return -1;
    }

    // Wait for the connect to complete
    err = serviceEnetHost(client, &event, CONTROL_STREAM_TIMEOUT_SEC * 1000);
    if (err <= 0 || event.type != ENET_EVENT_TYPE_CONNECT) {
        if (err < 0) {
            Limelog("Failed to establish ENet connection on UDP port %u: error %d\n", ControlPortNumber, LastSocketFail());
        }
        else if (err == 0) {
            Limelog("Failed to establish ENet connection on UDP port %u: timed out\n", ControlPortNumber);
        }
        else {
            Limelog("Failed to establish ENet connection on UDP port %u: unexpected event %d (error: %d)\n", ControlPortNumber, (int)event.type, LastSocketError());
        }

        atomic_store_explicit(&stopping, true, memory_order_relaxed);
        enet_peer_reset(peer);
        peer = NULL;
        enet_host_destroy(client);
        client = NULL;

        if (err == 0) {
            return ETIMEDOUT;
        }
        else if (err > 0 && event.type != ENET_EVENT_TYPE_CONNECT && LastSocketError() == 0) {
            // If we got an unexpected event type and have no other error to return, return the event type
            LC_ASSERT(event.type != ENET_EVENT_TYPE_NONE);
            return event.type != ENET_EVENT_TYPE_NONE ? (int)event.type : LastSocketFail();
        }
        else {
            return LastSocketFail();
        }
    }

    // Ensure the connect verify ACK is sent immediately
    enet_host_flush(client);

#ifdef __3DS__
    // Set the peer timeout to 1 minute and limit backoff to 2x RTT
    // The 3DS can take a bit longer to set up when starting fresh
    enet_peer_timeout(peer, 2, 60000, 60000);
#else
    // Set the peer timeout to 10 seconds (or a longer network grace period) and limit backoff to 2x RTT
    setControlPeerTimeout(peer);
#endif

    // Don't let ENet drop our unreliable input packets
    disableEnetPacketThrottle(peer);

    err = PltCreateThread("ControlRecv", controlReceiveThreadFunc, NULL, &controlReceiveThread);
    if (err != 0) {
        atomic_store_explicit(&stopping, true, memory_order_relaxed);
        enet_peer_disconnect_now(peer, 0);
        peer = NULL;
        enet_host_destroy(client);
        client = NULL;
        return err;
    }

    // Send START A (which is an IDR frame request)
    if (!sendMessageEnet(PTYPE_REQUEST_IDR_FRAME,
                         PAYLOAD_LEN_REQUEST_IDR_FRAME,
                         PAYLOAD_REQUEST_IDR_FRAME,
                         CTRL_CHANNEL_GENERIC,
                         ENET_PACKET_FLAG_RELIABLE,
                         false)) {
        Limelog("Start A failed: %d\n", (int)LastSocketError());
        err = LastSocketFail();
        atomic_store_explicit(&stopping, true, memory_order_relaxed);
        ConnectionInterrupted = true;

        PltInterruptThread(&controlReceiveThread);
        PltJoinThread(&controlReceiveThread);

        enet_peer_disconnect_now(peer, 0);
        peer = NULL;
        enet_host_destroy(client);
        client = NULL;
        return err;
    }

    // Send START B
    if (!sendMessageEnet(PTYPE_START_B,
                         PAYLOAD_LEN_START_B,
                         PAYLOAD_START_B,
                         CTRL_CHANNEL_GENERIC,
                         ENET_PACKET_FLAG_RELIABLE,
                         false)) {
        Limelog("Start B failed: %d\n", (int)LastSocketError());
        err = LastSocketFail();
        atomic_store_explicit(&stopping, true, memory_order_relaxed);
        ConnectionInterrupted = true;

        PltInterruptThread(&controlReceiveThread);
        PltJoinThread(&controlReceiveThread);

        enet_peer_disconnect_now(peer, 0);
        peer = NULL;
        enet_host_destroy(client);
        client = NULL;
        return err;
    }

    err = PltCreateThread("LossStats", lossStatsThreadFunc, NULL, &lossStatsThread);
    if (err != 0) {
        atomic_store_explicit(&stopping, true, memory_order_relaxed);
        ConnectionInterrupted = true;

        PltInterruptThread(&controlReceiveThread);
        PltJoinThread(&controlReceiveThread);

        enet_peer_disconnect_now(peer, 0);
        peer = NULL;
        enet_host_destroy(client);
        client = NULL;
        return err;
    }

    err = PltCreateThread("ReqIdrFrame", requestIdrFrameFunc, NULL, &requestIdrFrameThread);
    if (err != 0) {
        atomic_store_explicit(&stopping, true, memory_order_relaxed);
        ConnectionInterrupted = true;

        PltInterruptThread(&lossStatsThread);
        PltJoinThread(&lossStatsThread);

        PltInterruptThread(&controlReceiveThread);
        PltJoinThread(&controlReceiveThread);

        enet_peer_disconnect_now(peer, 0);
        peer = NULL;
        enet_host_destroy(client);
        client = NULL;

        return err;
    }

    err = PltCreateThread("CtrlAsyncCb", asyncCallbackThreadFunc, NULL, &asyncCallbackThread);
    if (err != 0) {
        atomic_store_explicit(&stopping, true, memory_order_relaxed);
        PltSetEvent(&idrFrameRequiredEvent);
        ConnectionInterrupted = true;

        PltInterruptThread(&lossStatsThread);
        PltJoinThread(&lossStatsThread);

        PltInterruptThread(&controlReceiveThread);
        PltJoinThread(&controlReceiveThread);

        PltInterruptThread(&requestIdrFrameThread);
        PltJoinThread(&requestIdrFrameThread);

        enet_peer_disconnect_now(peer, 0);
        peer = NULL;
        enet_host_destroy(client);
        client = NULL;

        return err;
    }

    // Only create the reference frame invalidation thread if RFI is enabled
    if (isReferenceFrameInvalidationEnabled()) {
        err = PltCreateThread("InvRefFrames", referenceFrameControlFunc, NULL, &invalidateRefFramesThread);
        if (err != 0) {
            atomic_store_explicit(&stopping, true, memory_order_relaxed);
            PltSetEvent(&idrFrameRequiredEvent);
            LbqSignalQueueShutdown(&asyncCallbackQueue);
            ConnectionInterrupted = true;

            PltInterruptThread(&lossStatsThread);
            PltJoinThread(&lossStatsThread);

            PltInterruptThread(&controlReceiveThread);
            PltJoinThread(&controlReceiveThread);

            PltInterruptThread(&requestIdrFrameThread);
            PltJoinThread(&requestIdrFrameThread);

            PltInterruptThread(&asyncCallbackThread);
            PltJoinThread(&asyncCallbackThread);

            enet_peer_disconnect_now(peer, 0);
            peer = NULL;
            enet_host_destroy(client);
            client = NULL;

            return err;
        }
    }

    return 0;
}

bool LiGetCurrentHostDisplayHdrMode(void) {
    return atomic_load_explicit(&hdrEnabled, memory_order_acquire);
}

bool LiGetHdrMetadata(PSS_HDR_METADATA metadata) {
    if (metadata == NULL || !IS_SUNSHINE() || !atomic_load_explicit(&hdrEnabled, memory_order_acquire)) {
        return false;
    }

    PltLockMutex(&hdrMutex);

    // Check again inside the lock to make sure HDR is still enabled
    if (!atomic_load_explicit(&hdrEnabled, memory_order_relaxed)) {
        PltUnlockMutex(&hdrMutex);
        return false;
    }

    *metadata = hdrMetadata;
    PltUnlockMutex(&hdrMutex);

    return true;
}
