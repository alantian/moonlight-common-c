// LiSetNetworkGracePeriodMs() raises the control peer timeout, which is what ends a stream when
// the network goes silent (a Wi-Fi roam or dropout, a VPN moving to another path).
//
// Applies the timeout the way startControlStream does to a peer and reads back the values ENet's
// timeout check (enet_protocol_check_timeouts) uses: a peer is dropped once its oldest
// unacknowledged packet is timeoutMaximum old, or timeoutMinimum old after timeoutLimit backoffs.
#include "../src/ControlStream.c"

static int check(bool ok, const char* name) {
    printf("%s %s\n", ok ? "PASS" : "FAIL", name);
    return ok ? 0 : 1;
}

static bool peerTimeoutIs(enet_uint32 expectedMs) {
    ENetPeer enetPeer;
    memset(&enetPeer, 0, sizeof(enetPeer));
    setControlPeerTimeout(&enetPeer);
    return enetPeer.timeoutLimit == 2 && enetPeer.timeoutMinimum == expectedMs && enetPeer.timeoutMaximum == expectedMs;
}

int main(void) {
    int failures = 0;

    failures += check(peerTimeoutIs(10000), "without a grace period the control peer keeps the 10 s timeout");

    LiSetNetworkGracePeriodMs(30000);
    failures += check(peerTimeoutIs(30000), "a 30 s grace period becomes the control peer timeout");

    LiSetNetworkGracePeriodMs(60000);
    failures += check(peerTimeoutIs(60000), "a 60 s grace period becomes the control peer timeout");

    LiSetNetworkGracePeriodMs(5000);
    failures += check(peerTimeoutIs(10000), "a grace period shorter than 10 s never shortens the timeout");

    LiSetNetworkGracePeriodMs(10000);
    failures += check(peerTimeoutIs(10000), "a 10 s grace period changes nothing");

    LiSetNetworkGracePeriodMs(-1);
    failures += check(peerTimeoutIs(10000), "a negative value is off");

    LiSetNetworkGracePeriodMs(24 * 3600 * 1000);
    failures += check(peerTimeoutIs(600000), "a huge value is capped at 10 minutes");

    LiSetNetworkGracePeriodMs(20000);
    LiSetNetworkGracePeriodMs(0);
    failures += check(peerTimeoutIs(10000), "0 turns a previous grace period off again");

    return failures ? 1 : 0;
}
