# Host-capability test vectors

Shared fixtures for the rules in the workspace's `docs/capability-spec.md`
(alantian/moonlight-workspace). Every client pins this repository as a submodule, so each
client's own test suite reads the same files:

| Consumer | Test | Reads |
|---|---|---|
| moonlight-common-c | `tests/test_capability_vectors.c` (ctest, `BUILD_ABI_REGRESSION_TESTS=ON`) | `describe/` |
| moonlight-qt | `app/backend/capabilityselftest.cpp`, run by the `MOONLIGHT_QML_SELFTEST=1` self-test | `serverinfo/`, `apps/` |
| moonlight-android | `app/src/test/.../CapabilityVectorsTest.java` (`testNonRootDebugUnitTest`) | `serverinfo/`, `apps/` |
| moonlight-ios | `MoonlightTests/CapabilityVectorsTests.m` (XCTest, iOS and tvOS) | `serverinfo/`, `apps/` |

All data is synthetic: documentation addresses (192.0.2.0/24), locally administered MACs and
placeholder unique ids. Never add a capture from a real host.

## Files

- `MANIFEST`: one vector per line (`<dir>/<name>`, no extension). Tests iterate the manifest
  instead of listing directories, and fail when a listed file is missing.
- `serverinfo/<name>.xml`: a `/serverinfo` response body.
- `describe/<name>.sdp`: an RTSP DESCRIBE payload (the SDP body only).
- `<dir>/<name>.expect`: the expected decisions.
- `apps/host-controls.expect`: app UUID → remote-session host control.

## `.expect` format

```
# comment
key=value
key@android=value     # known divergence: this client is expected to differ
```

Lines are `key=value`; the value is everything after the first `=`, with surrounding
whitespace removed (it may be empty). `key@<client>=value` (`qt`, `android`, `ios`) replaces
`key` for that client only. Use it only for divergences listed under "Findings" in the spec, so
the test keeps passing while the difference stays visible. Remove the override once the clients
agree.

### serverinfo keys

| Key | Meaning (rule id in the spec) |
|---|---|
| `paired` | `PairStatus` is 1 |
| `gfe` | `state` contains `MJOLNIR` (GFE: placeholder uniqueid, no fork endpoints) (ID-1) |
| `scm` | `ServerCodecModeSupport` as a decimal integer |
| `pyrowave.advertised` | pre-launch PyroWave hint (PW-1) |
| `pyrowave.calibration` | the host can run PyroWave link calibration (PW-3) |
| `virtual_display.capable` / `.driver_ready` / `.hdr` | VD-1 |
| `sleep` | the host may be put to sleep by this client (SL-1) |
| `hardware_metrics` | poll `/api/hardware-metrics` (HM-1) |
| `frame_limiter` | the host frame-limiter text, empty when not supported (FL-1) |
| `host_platform` | the host OS from `HostPlatform`: `windows`, `linux`, `macos` or `freebsd`, empty when absent or unrecognised (HP-1) |

### describe keys

| Key | Meaning |
|---|---|
| `scm` | the paired serverinfo's `ServerCodecModeSupport` used with this DESCRIBE |
| `pyrowave.offered` | `SCM_PYROWAVE` and a PyroWave DESCRIBE marker (PW-2) |
| `pyrowave.launch_scoped` | the DESCRIBE has `s=Amaterasu` (the offer is scoped to this launch) |
| `pyrowave.bitstream` | the `a=x-ss-pyrowave.bitstream:` id, empty when absent |
| `pyrowave.bitstream_compatible` | `LiIsPyroWaveBitstreamCompatible()` of that id |
| `pyrowave.fallback` | a PyroWave client falls back to a stock codec (launch-scoped host, id not v1) |
| `video.<formats>` | codec negotiated (PW-2 decision, then `chooseVideoFormat`) for a client offering those formats (`H264`, `MPEG2`, `PYROWAVE_HDR10`, ..., `NONE`) |
| `audio.ac3+eac3.2ch` | audio codec accepted by a 2-channel client that opted into AC-3 and E-AC-3 |
