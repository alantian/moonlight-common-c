// PyroWave shares SCM bits and bitStreamFormat 3 with upstream MPEG-2/H.263+.
// Check that codec selection only picks PyroWave when the DESCRIBE markers exist.
#include "../src/VideoFormats.h"
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); return 1; } } while (0)

static const char* stockMpeg2Sdp =
    "v=0\r\ns=Sunshine\r\na=rtpmap:98 MPV/90000\r\n";
static const char* vibeshineSdp =
    "v=0\r\ns=Sunshine\r\na=rtpmap:99 PYROWAVE/90000\r\na=x-ss-pyrowave.bitstream:186f0393\r\n";
static const char* bitstreamOnlySdp =
    "v=0\r\ns=Amaterasu\r\na=x-ss-pyrowave.bitstream:186f0393\r\n";

int main(void) {
    const int pyrowaveScm = SCM_H264 | SCM_MASK_PYROWAVE;
    const int pyrowaveClient = VIDEO_FORMAT_H264 | VIDEO_FORMAT_PYROWAVE | VIDEO_FORMAT_PYROWAVE_HDR10;

    // Local format bits no longer overlap upstream's MPEG-2/H.263+ bits.
    CHECK((VIDEO_FORMAT_MASK_PYROWAVE & (VIDEO_FORMAT_MASK_MPEG2 | VIDEO_FORMAT_MASK_H263P |
                                         VIDEO_FORMAT_MASK_H264 | VIDEO_FORMAT_MASK_H265 |
                                         VIDEO_FORMAT_MASK_AV1)) == 0);
    CHECK((SCM_MASK_10BIT & SCM_H263P) == 0);

    CHECK(!isPyroWaveOfferedBySdp(stockMpeg2Sdp));
    CHECK(isPyroWaveOfferedBySdp(vibeshineSdp));
    CHECK(isPyroWaveOfferedBySdp(bitstreamOnlySdp));

    // Stock Sunshine with mpeg2_mode=2 advertises 0x00800000: never PyroWave.
    CHECK(chooseVideoFormat(pyrowaveClient, SCM_H264 | SCM_MPEG2, stockMpeg2Sdp) == VIDEO_FORMAT_H264);
    CHECK(chooseVideoFormat(VIDEO_FORMAT_MPEG2, SCM_H264 | SCM_MPEG2, stockMpeg2Sdp) == VIDEO_FORMAT_MPEG2);
    CHECK(getVideoBitStreamFormat(VIDEO_FORMAT_MPEG2) == 3);

    // Vibeshine with PyroWave enabled.
    CHECK(chooseVideoFormat(pyrowaveClient, pyrowaveScm, vibeshineSdp) == VIDEO_FORMAT_PYROWAVE_HDR10);
    CHECK(chooseVideoFormat(VIDEO_FORMAT_H264 | VIDEO_FORMAT_PYROWAVE, pyrowaveScm, vibeshineSdp) == VIDEO_FORMAT_PYROWAVE);
    CHECK(chooseVideoFormat(VIDEO_FORMAT_H264 | VIDEO_FORMAT_PYROWAVE_444, pyrowaveScm, vibeshineSdp) == VIDEO_FORMAT_PYROWAVE_444);
    CHECK(getVideoBitStreamFormat(VIDEO_FORMAT_PYROWAVE_HDR10_444) == 3);

    // An MPEG-2 client never gets MPEG-2 from Vibeshine's PyroWave bits (no MPV rtpmap).
    CHECK(chooseVideoFormat(VIDEO_FORMAT_H264 | VIDEO_FORMAT_MPEG2, pyrowaveScm, vibeshineSdp) == VIDEO_FORMAT_H264);

    // Stock clients are unaffected.
    CHECK(chooseVideoFormat(VIDEO_FORMAT_H264, pyrowaveScm, vibeshineSdp) == VIDEO_FORMAT_H264);

    // Host bitstream ids: the v1 family (186f0393 + later upstream commits) only.
    CHECK(LiIsPyroWaveBitstreamCompatible(PYROWAVE_BITSTREAM_ID));
    CHECK(LiIsPyroWaveBitstreamCompatible("186f0393"));
    CHECK(LiIsPyroWaveBitstreamCompatible("a62f3749")); // spec freeze
    CHECK(LiIsPyroWaveBitstreamCompatible("a32b05e0")); // client codec pin
    CHECK(LiIsPyroWaveBitstreamCompatible("A32B05E0"));
    CHECK(LiIsPyroWaveBitstreamCompatible("186f0393b77f7755953b5ecde994bb1cec2e4155"));
    CHECK(!LiIsPyroWaveBitstreamCompatible(NULL));
    CHECK(!LiIsPyroWaveBitstreamCompatible(""));
    CHECK(!LiIsPyroWaveBitstreamCompatible("186f039"));    // too short
    CHECK(!LiIsPyroWaveBitstreamCompatible("186f0393 "));  // not a hex token
    CHECK(!LiIsPyroWaveBitstreamCompatible("186f0393zz"));
    CHECK(!LiIsPyroWaveBitstreamCompatible("00000000"));   // unknown revision
    CHECK(!LiIsPyroWaveBitstreamCompatible("deadbeef"));
    CHECK(!LiIsPyroWaveBitstreamCompatible("0x186f0393"));

    // Standard-codec bitrate when PyroWave was offered but not negotiated.
    {
        const int pyrowaveAndStock = VIDEO_FORMAT_H264 | VIDEO_FORMAT_H265 | VIDEO_FORMAT_PYROWAVE;
        const int pyroBitrate = 300000, stockBitrate = 40000;

        // Vibeshine advertising PyroWave in serverinfo but without the DESCRIBE markers
        // (advertised_video.pyrowave_mode set, active_pyrowave_mode not).
        static const char* noMarkersSdp =
            "v=0\r\ns=Sunshine\r\na=fmtp:97 sprop-parameter-sets=AAAAAU\r\n";
        const int fmt = chooseVideoFormat(pyrowaveAndStock, pyrowaveScm | SCM_HEVC, noMarkersSdp);
        CHECK(fmt == VIDEO_FORMAT_H265);
        CHECK(choosePyroWaveFallbackBitrate(pyrowaveAndStock, fmt, pyroBitrate, stockBitrate) == stockBitrate);

        // PyroWave negotiated: keep the PyroWave bitrate.
        CHECK(chooseVideoFormat(pyrowaveAndStock, pyrowaveScm, vibeshineSdp) == VIDEO_FORMAT_PYROWAVE);
        CHECK(choosePyroWaveFallbackBitrate(pyrowaveAndStock, VIDEO_FORMAT_PYROWAVE, pyroBitrate, stockBitrate) == pyroBitrate);
        CHECK(choosePyroWaveFallbackBitrate(pyrowaveAndStock, VIDEO_FORMAT_PYROWAVE_HDR10_444, pyroBitrate, stockBitrate) == pyroBitrate);

        // Fallback off (0, the LiInitializeStreamConfiguration() default) or invalid: stock behaviour.
        CHECK(choosePyroWaveFallbackBitrate(pyrowaveAndStock, VIDEO_FORMAT_H265, pyroBitrate, 0) == pyroBitrate);
        CHECK(choosePyroWaveFallbackBitrate(pyrowaveAndStock, VIDEO_FORMAT_H265, pyroBitrate, -1) == pyroBitrate);

        // Client never offered PyroWave: the fallback field is ignored.
        CHECK(choosePyroWaveFallbackBitrate(VIDEO_FORMAT_H264 | VIDEO_FORMAT_H265, VIDEO_FORMAT_H265,
                                            stockBitrate, 12345) == stockBitrate);

        // Nothing negotiated yet: unchanged.
        CHECK(choosePyroWaveFallbackBitrate(pyrowaveAndStock, 0, pyroBitrate, stockBitrate) == pyroBitrate);
    }

    puts("pyrowave negotiation ok");
    // The production SDP token parser used for the bitstream id.
    {
        char id[9];
        CHECK(parseSdpAttributeToToken(vibeshineSdp, "x-ss-pyrowave.bitstream", id, sizeof(id)));
        CHECK(strcmp(id, "186f0393") == 0);
        CHECK(!parseSdpAttributeToToken(stockMpeg2Sdp, "x-ss-pyrowave.bitstream", id, sizeof(id)));
        CHECK(id[0] == '\0');
        CHECK(parseSdpAttributeToToken("a=x-ss-pyrowave.bitstream:186f0393abcd\r\n", "x-ss-pyrowave.bitstream", id, 5));
        CHECK(strcmp(id, "186f") == 0);
    }

    // Launch-scoped (Amaterasu) offers need a v1 id; otherwise fall back to a stock codec.
    {
        PYROWAVE_DESCRIBE_DECISION d;
        decidePyroWaveForDescribe(pyrowaveClient, pyrowaveScm, bitstreamOnlySdp, &d);
        CHECK(d.launchScoped && d.offered && !d.fallback);
        CHECK(chooseVideoFormat(d.negotiableVideoFormats, pyrowaveScm, bitstreamOnlySdp) == VIDEO_FORMAT_PYROWAVE_HDR10);
        decidePyroWaveForDescribe(VIDEO_FORMAT_H264 | VIDEO_FORMAT_PYROWAVE, pyrowaveScm,
                                  "v=0\r\ns=Amaterasu\r\na=x-ss-pyrowave.bitstream:deadbeef\r\n", &d);
        CHECK(d.launchScoped && !d.offered && d.fallback && d.versionFallback);
        CHECK(d.negotiableVideoFormats == VIDEO_FORMAT_H264);
        decidePyroWaveForDescribe(VIDEO_FORMAT_H264 | VIDEO_FORMAT_PYROWAVE, pyrowaveScm, "v=0\r\ns=Amaterasu\r\n", &d);
        CHECK(d.fallback && !d.versionFallback);
        decidePyroWaveForDescribe(VIDEO_FORMAT_H264, pyrowaveScm, "v=0\r\ns=Amaterasu\r\n", &d);
        CHECK(!d.fallback);
    }

    return 0;
}
