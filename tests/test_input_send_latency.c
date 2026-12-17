// The input thread's 1 ms mouse/pen batching wait must not hold up a controller
// packet queued behind the motion packet, while still batching motion on its own.
// The batching wait is observed through flushInputOnControlStream(), which the input
// thread calls right before every batching sleep; time is frozen so the wait is due.
#include "../src/Limelight-internal.h"
static int hookSend(unsigned char*, int, uint8_t, uint32_t, bool);
static void hookFlush(void);
static uint64_t fakeMillis(void);
#define sendInputPacketOnControlStream hookSend
#define flushInputOnControlStream hookFlush
#define PltGetMillis fakeMillis
#include "../src/InputStream.c"
#undef sendInputPacketOnControlStream
#undef flushInputOnControlStream
#undef PltGetMillis
#include <stdio.h>

enum { FOLLOW_NONE, FOLLOW_MOUSE, FOLLOW_MOUSE_AND_CONTROLLER, FOLLOW_PEN_AND_CONTROLLER };
static int follow;
static uint32_t sentMagic[16];
static int sends, flushes, checks, failures;

static uint64_t fakeMillis(void) {
    return 1000;
}
static void hookFlush(void) {
    ++flushes;
}
static void sendPen(void) {
    LiSendPenEvent(LI_TOUCH_EVENT_HOVER, LI_TOOL_TYPE_PEN, 0, 0.5f, 0.5f, 0.0f, 0.0f, 0.0f,
                   LI_ROT_UNKNOWN, LI_TILT_UNKNOWN);
}
// The first motion packet is being sent: queue the next one (and maybe gamepad input)
// behind it from "another thread", then let the sender finish what is queued.
static int hookSend(unsigned char* data, int length, uint8_t channel, uint32_t flags, bool more) {
    (void)length; (void)channel; (void)flags; (void)more;
    if (sends < 16) {
        sentMagic[sends] = ((NV_INPUT_HEADER*)data)->magic;
    }
    if (sends++ == 0) {
        if (follow == FOLLOW_PEN_AND_CONTROLLER) {
            sendPen();
        }
        else {
            LiSendMousePositionEvent(20, 20, 100, 100);
        }
        if (follow != FOLLOW_MOUSE) {
            LiSendMultiControllerEvent(0, 1, A_FLAG, 0, 0, 0, 0, 0, 0);
        }
        LbqSignalQueueDrain(&packetQueue);
    }
    return 0;
}
static void check(bool ok, const char* message) {
    ++checks;
    failures += !ok;
    printf("%s %s\n", ok ? "PASS" : "FAIL", message);
}
static void run(int scenario, bool pen) {
    follow = scenario;
    sends = flushes = 0;
    memset(sentMagic, 0, sizeof(sentMagic));
    if (pen) {
        sendPen();
    }
    else {
        LiSendMousePositionEvent(10, 10, 100, 100);
    }
    inputSendThreadProc(NULL);
    LbqDestroyLinkedBlockingQueue(&packetQueue);
    LbqInitializeLinkedBlockingQueue(&packetQueue, MAX_QUEUED_INPUT_PACKETS);
}
int main(void) {
    memcpy(AppVersionQuad, (int[]){7, 1, 431, -1}, sizeof(AppVersionQuad));
    SunshineFeatureFlags |= LI_FF_PEN_TOUCH_EVENTS;
    if (initializeInputStream() != 0) return 2;
    initialized = true;

    run(FOLLOW_MOUSE, false);
    check(sends == 2 && flushes == 1, "mouse motion alone still waits for the batching interval");

    run(FOLLOW_MOUSE_AND_CONTROLLER, false);
    check(sends == 3 && flushes == 0, "no mouse batching wait with a controller packet queued behind");
    check(sentMagic[1] == LE32(MOUSE_MOVE_ABS_MAGIC) && sentMagic[2] == LE32(MULTI_CONTROLLER_MAGIC),
          "queue order is kept: mouse motion, then the controller packet");

    run(FOLLOW_PEN_AND_CONTROLLER, true);
    check(sends == 3 && flushes == 0, "no pen batching wait with a controller packet queued behind");
    check(sentMagic[2] == LE32(MULTI_CONTROLLER_MAGIC), "the controller packet is sent after the pen packet");

    printf("%d/%d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
