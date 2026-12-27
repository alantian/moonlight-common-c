# Moonlight Streaming Core Library — `vibe` fork

This is **alantian's personal fork** of [moonlight-stream/moonlight-common-c](https://github.com/moonlight-stream/moonlight-common-c),
used by [alantian/moonlight-qt](https://github.com/alantian/moonlight-qt) and
[alantian/moonlight-android](https://github.com/alantian/moonlight-android).

[![CI (vibe)](https://github.com/alantian/moonlight-common-c/actions/workflows/ci.yml/badge.svg?branch=vibe)](https://github.com/alantian/moonlight-common-c/actions/workflows/ci.yml?query=branch%3Avibe)


## What this fork adds over upstream

- Video FEC reuses the Reed–Solomon codec while both shard counts match ([upstream PR #186](https://github.com/moonlight-stream/moonlight-common-c/pull/186)).

- Controller state updates preserve the order of queued touch events on the same controller ([jlobue10](https://github.com/jlobue10/moonlight-common-c/commit/362c6f54)).
- PyroWave negotiation, DualSense haptic/speaker PCM, Steam Controller (2026) and capture-timing protocol support — merged from [Nonary/moonlight-common-c](https://github.com/Nonary/moonlight-common-c)
- PyroWave moved off upstream's MPEG-2/H.263+ wire values and negotiated only when the host's RTSP DESCRIBE advertises it
- PyroWave host bitstream ids accepted by family (`LiIsPyroWaveBitstreamCompatible()`: 186f0393 and later upstream v1 commits) instead of one exact id, so client and host codec pins can move independently within v1
- Opt-in AC-3 / E-AC-3 audio negotiation (`STREAM_CONFIGURATION.supportedAudioCodecs`)
- Opt-in high-quality Dolby audio (`AUDIO_CODEC_FLAG_DOLBY_HIGH_QUALITY`: requests Vibeshine's high AC-3/E-AC-3 bitrate via `x-nv-audio.surround.AudioQuality`; host-confirmed tier via `LiGetNegotiatedAudioQuality()`) — for Vibeshine ([Nonary/vibeshine](https://github.com/Nonary/vibeshine)@d6c7144)
- FEC recovery for hosts that cap the packet size; capture-timing tests built from Vibeshine's packetizer; `MOONLIGHT_CAPTURE_TIMING=0` opt-out
- PyroWave partial-frame grace: a frame with at least 97% of its data packets in when its on-time reassembly deadline expires gets 200 us more, once, before it is delivered with holes (`LiSetPartialFrameGrace()`, active only with a `LiSetVideoReassemblyDeadlineCallback()`) — from [MoreOrLessSoftware/moonlight-common-c](https://github.com/MoreOrLessSoftware/moonlight-common-c)@330e8031
- Touch, pen and controller motion/touchpad packets are no longer dropped by ENet's packet throttle on links with jitter (Wi-Fi, VPN) — from [jlobue10/moonlight-common-c](https://github.com/jlobue10/moonlight-common-c)@bad7f99, kept upstream-ready on `upstream-fix/enet-input-throttle`
- Lower gamepad input latency: a controller packet no longer waits behind the 1 ms mouse/pen batching sleep, a lost input packet is resent on time (the control thread wakes every 1 ms for 50 ms after an input send instead of sleeping 10 ms), and on macOS/iOS/tvOS the input send and control receive threads run at user-interactive QoS — from [anyosag/LuzLunar](https://github.com/anyosag/LuzLunar)@94658dd0 (its common-c patch 0006), kept upstream-ready on `upstream-fix/input-send-latency`; client-side scheduling only, nothing changes on the wire
- Controller model in the arrival event (`LI_CTYPE_WITH_MODEL()`, `LI_CMODEL_*`): the model nibble is sent only when the host advertises `LI_FF_CONTROLLER_MODEL`, so Sunshine's automatic mode emulates the matching Xbox 360 / One / Series, DualShock 4, DualSense or Switch Pro — for [SunshineStream/Sunshine](https://github.com/SunshineStream/Sunshine)@6537135 (#6251)
- Audio under packet reordering (Wi-Fi, multipath): once the host has sent out-of-order audio, the audio RTP queue waits up to 20 ms for reordered packets measured from when each 20 ms FEC block should be complete, also when a packet of the next block overtook a whole block, and an in-order packet that completes a block no longer bypasses FEC recovery (netem reordering test: 214-253 of ~600 blocks concealed or skipped → 5-9) — kept upstream-ready on `upstream-fix/audio-reorder-tolerance`; hosts that send audio in order are unaffected
- Optional network grace period (`LiSetNetworkGracePeriodMs()`): raises the control stream's 10 s peer timeout so a stream can wait out a Wi-Fi roam, dropout or VPN path change; 0 (default) keeps upstream behaviour — from [RamazanKara/nightjar](https://github.com/RamazanKara/nightjar)@1daaa7254 (its common-c patch)

Stock Sunshine/GFE sessions behave exactly like upstream.

## Branches

- **Branches:** `vibe` = this fork (default). `master` = exact mirror of upstream. Upstream and Nonary are
  merged into `vibe` (never rebased).
- **Workspace:** this fork is maintained together with its sibling forks (Qt, Android, iOS, common-c) from
  [alantian/moonlight-workspace](https://github.com/alantian/moonlight-workspace) — the public, agent-driven control
  plane: repo manifest, sync / port / build / release tools, backlog and fork surveys. Use it to build these clients
  yourself, or to run the same workflow on your own forks.

Everything below is the original upstream README.

---

# Moonlight Streaming Core Library

Moonlight-common-c contains the core GameStream client code shared between [Moonlight](https://moonlight-stream.org) clients, including [Moonlight PC](https://github.com/moonlight-stream/moonlight-qt), [Moonlight Android](https://github.com/moonlight-stream/moonlight-android), [Moonlight iOS](https://github.com/moonlight-stream/moonlight-ios), and [Moonlight Embedded](https://github.com/moonlight-stream/moonlight-embedded).

If you are implementing your own Moonlight game streaming client that can use a C library, you probably want the code here.

## Note to Developers

Moonlight-common-c requires the _specific_ version of ENet that is bundled as a submodule. This version has changes required for IPv6 compatibility and retransmission reliability, among other things. These are breaking API/ABI changes which make Moonlight-common-c incompatible with other versions of the ENet library. Attempting to runtime link to another libenet library will cause your client to crash when connecting to recent versions of GeForce Experience.
