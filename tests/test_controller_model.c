// Controller model in the arrival type byte (SunshineStream/Sunshine#6251): the high nibble is
// sent only to a Sunshine host that advertised LI_FF_CONTROLLER_MODEL; every other host gets the
// plain LI_CTYPE_* family it has always compared against.
#include "../src/InputStream.c"

static int checks, failures;
static void check(int ok, const char* text) { ++checks; printf("%s %s\n", ok ? "PASS" : "FAIL", text); failures += !ok; }

static PPACKET_HOLDER takeArrival(void) {
    PPACKET_HOLDER holder = NULL, arrival = NULL;
    // Each call queues the arrival (Sunshine only) and a fallback MC event; drain both.
    while (LbqPollQueueElement(&packetQueue, (void**)&holder) == LBQ_SUCCESS) {
        if (LE32(holder->packet.header.magic) == SS_CONTROLLER_ARRIVAL_MAGIC && arrival == NULL) {
            arrival = holder;
        }
        else {
            if (holder->packet.header.magic == LE32(MULTI_CONTROLLER_MAGIC)) {
                for (int i = 0; i < MAX_GAMEPADS; i++) {
                    if (currentQueuedControllerPacket[i] == holder) currentQueuedControllerPacket[i] = NULL;
                }
            }
            freePacketHolder(holder);
        }
    }
    return arrival;
}

static int sentType(uint8_t type) {
    if (LiSendControllerArrivalEvent(1, 2, type, 0xFFFF, LI_CCAP_RUMBLE) != 0) return -1;
    PPACKET_HOLDER arrival = takeArrival();
    if (arrival == NULL) return -2;
    int result = arrival->packet.controllerArrival.type;
    freePacketHolder(arrival);
    return result;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    const uint8_t ds4 = LI_CTYPE_WITH_MODEL(LI_CTYPE_PS, LI_CMODEL_DUALSHOCK4);
    const uint8_t series = LI_CTYPE_WITH_MODEL(LI_CTYPE_XBOX, LI_CMODEL_XBOX_SERIES);

    check(ds4 == 0x42, "DualShock 4 packs as family 0x02 + model 0x4 << 4");
    check(LI_CTYPE_WITH_MODEL(LI_CTYPE_NINTENDO, LI_CMODEL_SWITCH_PRO) == 0x63, "Switch Pro packs as 0x63");
    check(LI_CTYPE_WITH_MODEL(LI_CTYPE_XBOX, LI_CMODEL_UNSPECIFIED) == LI_CTYPE_XBOX, "unspecified model is the plain family");
    check(LI_CTYPE_FAMILY(series) == LI_CTYPE_XBOX && LI_CTYPE_MODEL(series) == LI_CMODEL_XBOX_SERIES, "family/model unpack");
    check(LI_CTYPE_WITH_MODEL(0xF2, 0x15) == 0x52, "packing masks both inputs to a nibble");

    memcpy(AppVersionQuad, (int[]){7, 1, 431, -1}, sizeof(AppVersionQuad));
    if (initializeInputStream() != 0) return 2;
    initialized = true;

    SunshineFeatureFlags = LI_FF_PEN_TOUCH_EVENTS | LI_FF_CONTROLLER_TOUCH_EVENTS;
    check(sentType(ds4) == LI_CTYPE_PS, "Sunshine without LI_FF_CONTROLLER_MODEL (Vibeshine, older Sunshine): model stripped");
    check(sentType(series) == LI_CTYPE_XBOX, "Sunshine without the flag: Xbox Series becomes plain Xbox");
    check(sentType(LI_CTYPE_STEAM) == LI_CTYPE_STEAM, "Sunshine without the flag: Steam family unchanged");

    SunshineFeatureFlags = LI_FF_PEN_TOUCH_EVENTS | LI_FF_CONTROLLER_TOUCH_EVENTS | LI_FF_CONTROLLER_MODEL;
    check(sentType(ds4) == 0x42, "Sunshine with LI_FF_CONTROLLER_MODEL: model nibble sent");
    check(sentType(series) == 0x31, "Sunshine with the flag: Xbox Series sent as 0x31");
    check(sentType(LI_CTYPE_PS) == LI_CTYPE_PS, "Sunshine with the flag: unspecified model stays the family");

    // The speaker extension is type-scoped to the PS family: a packed DualSense must still be
    // recognised as PS so the alias bit is cleared when the speaker path is not usable (no callback).
    check(LiSendControllerSpeakerArrivalEvent(1, 2, LI_CTYPE_WITH_MODEL(LI_CTYPE_PS, LI_CMODEL_DUALSENSE),
                                              0xFFFF, LI_CCAP_PS_SPEAKER_PCM | LI_CCAP_RUMBLE, 77) == 0,
          "speaker arrival with a packed PS type is queued");
    PPACKET_HOLDER speaker = takeArrival();
    check(speaker != NULL && speaker->packet.controllerArrival.type == 0x52 &&
          speaker->packet.controllerArrival.capabilities == LE16(LI_CCAP_RUMBLE) && speaker->speakerOwner == 0,
          "packed PS type: speaker alias bit cleared, no owner binding");
    if (speaker) freePacketHolder(speaker);

    // GFE never gets an arrival packet; the flag value is irrelevant there.
    AppVersionQuad[3] = 0;
    check(sentType(ds4) == -2, "GFE: no arrival packet, only the MC fallback");

    initialized = false;
    LbqSignalQueueShutdown(&packetHolderFreeList);
    LbqSignalQueueShutdown(&packetQueue);
    destroyInputStream();
    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
