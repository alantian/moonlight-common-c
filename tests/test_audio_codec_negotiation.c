// AC-3/E-AC-3 (Vibeshine x-ss-audio-codec-offer) must only be accepted when the
// app opted in and the host offered exactly that codec; stock apps keep Opus.
#include "../src/VideoFormats.h"
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); return 1; } } while (0)

static const char* stockSdp =
    "v=0\r\ns=Sunshine\r\na=x-ss-general.featureFlags:3\r\n";
static const char* ac3Sdp =
    "v=0\ns=Sunshine\na=x-ss-audio-codec-offer:AC3\na=x-ss-general.featureFlags:3\n";
static const char* eac3Sdp =
    "v=0\r\ns=Sunshine\r\na=x-ss-audio-codec-offer:EAC3\r\n";
static const char* eac3LastLineSdp =
    "v=0\r\ns=Sunshine\r\na=x-ss-audio-codec-offer:EAC3";
static const char* unknownSdp =
    "v=0\r\na=x-ss-audio-codec-offer:TRUEHD\r\n";
static const char* prefixSdp =
    "v=0\r\na=x-ss-audio-codec-offer:AC3X\r\n";
static const char* duplicateSdp =
    "v=0\r\na=x-ss-audio-codec-offer:AC3\r\na=x-ss-audio-codec-offer:EAC3\r\n";
static const char* indentedSdp =
    "v=0\r\nb=a=x-ss-audio-codec-offer:AC3\r\n";

int main(void) {
    const int both = AUDIO_CODEC_AC3 | AUDIO_CODEC_EAC3;

    CHECK(AUDIO_CODEC_OPUS == 0);
    CHECK(strcmp(getAudioCodecSdpName(AUDIO_CODEC_AC3), "AC3") == 0);
    CHECK(strcmp(getAudioCodecSdpName(AUDIO_CODEC_EAC3), "EAC3") == 0);
    CHECK(strcmp(getAudioCodecSdpName(AUDIO_CODEC_OPUS), "Opus") == 0);

    // Stock apps (supportedAudioCodecs == 0) never accept anything.
    CHECK(chooseAudioCodec(0, 2, ac3Sdp) == AUDIO_CODEC_OPUS);
    CHECK(chooseAudioCodec(0, 6, eac3Sdp) == AUDIO_CODEC_OPUS);

    // No offer: Opus.
    CHECK(chooseAudioCodec(both, 2, stockSdp) == AUDIO_CODEC_OPUS);
    CHECK(chooseAudioCodec(both, 2, NULL) == AUDIO_CODEC_OPUS);

    // Exact offer accepted when opted in, LF or CRLF, last line without newline.
    CHECK(chooseAudioCodec(both, 2, ac3Sdp) == AUDIO_CODEC_AC3);
    CHECK(chooseAudioCodec(both, 6, ac3Sdp) == AUDIO_CODEC_AC3);
    CHECK(chooseAudioCodec(both, 6, eac3Sdp) == AUDIO_CODEC_EAC3);
    CHECK(chooseAudioCodec(both, 2, eac3LastLineSdp) == AUDIO_CODEC_EAC3);

    // Opted into the other codec only: Opus.
    CHECK(chooseAudioCodec(AUDIO_CODEC_EAC3, 2, ac3Sdp) == AUDIO_CODEC_OPUS);
    CHECK(chooseAudioCodec(AUDIO_CODEC_AC3, 6, eac3Sdp) == AUDIO_CODEC_OPUS);

    // The host only encodes 2 or 6 channels (and 400s otherwise): keep Opus for 7.1.
    CHECK(chooseAudioCodec(both, 8, ac3Sdp) == AUDIO_CODEC_OPUS);
    CHECK(chooseAudioCodec(both, 1, ac3Sdp) == AUDIO_CODEC_OPUS);

    // Unknown, malformed or ambiguous offers: Opus.
    CHECK(chooseAudioCodec(both, 2, unknownSdp) == AUDIO_CODEC_OPUS);
    CHECK(chooseAudioCodec(both, 2, prefixSdp) == AUDIO_CODEC_OPUS);
    CHECK(chooseAudioCodec(both, 2, duplicateSdp) == AUDIO_CODEC_OPUS);
    CHECK(chooseAudioCodec(both, 2, indentedSdp) == AUDIO_CODEC_OPUS);

    // High-quality Dolby (AUDIO_CODEC_FLAG_DOLBY_HIGH_QUALITY) is requested only
    // when the app opted in and a Dolby codec is being accepted; Opus keeps the
    // stock AudioQuality logic.
    const int hq = AUDIO_CODEC_FLAG_DOLBY_HIGH_QUALITY;
    CHECK((hq & AUDIO_CODEC_MASK_DOLBY) == 0);
    CHECK(chooseAudioCodec(both | hq, 2, ac3Sdp) == AUDIO_CODEC_AC3);
    CHECK(chooseAudioCodec(both | hq, 6, eac3Sdp) == AUDIO_CODEC_EAC3);
    CHECK(chooseAudioCodec(hq, 2, ac3Sdp) == AUDIO_CODEC_OPUS);
    CHECK(chooseAudioCodec(both | hq, 2, stockSdp) == AUDIO_CODEC_OPUS);
    CHECK(wantDolbyHighQuality(both | hq, AUDIO_CODEC_AC3));
    CHECK(wantDolbyHighQuality(AUDIO_CODEC_EAC3 | hq, AUDIO_CODEC_EAC3));
    CHECK(!wantDolbyHighQuality(both, AUDIO_CODEC_AC3));
    CHECK(!wantDolbyHighQuality(both | hq, AUDIO_CODEC_OPUS));
    CHECK(!wantDolbyHighQuality(hq, AUDIO_CODEC_OPUS));
    CHECK(!wantDolbyHighQuality(0, AUDIO_CODEC_OPUS));

    // Host confirmation header (sent by Vibeshine only for Dolby).
    CHECK(parseAudioQualityHeader(NULL) == LI_AUDIO_QUALITY_UNKNOWN);
    CHECK(parseAudioQualityHeader("0") == LI_AUDIO_QUALITY_STANDARD);
    CHECK(parseAudioQualityHeader("1") == LI_AUDIO_QUALITY_HIGH);
    CHECK(parseAudioQualityHeader(" 1\r\n") == LI_AUDIO_QUALITY_HIGH);
    CHECK(parseAudioQualityHeader("") == LI_AUDIO_QUALITY_UNKNOWN);
    CHECK(parseAudioQualityHeader("2") == LI_AUDIO_QUALITY_UNKNOWN);
    CHECK(parseAudioQualityHeader("10") == LI_AUDIO_QUALITY_UNKNOWN);
    CHECK(parseAudioQualityHeader("high") == LI_AUDIO_QUALITY_UNKNOWN);

    puts("audio codec negotiation ok");
    return 0;
}
