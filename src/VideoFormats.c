/**
 * @file VideoFormats.c
 * @brief Negotiate modern and legacy video codecs using shared protocol capabilities.
 */
#include "VideoFormats.h"

#include <string.h>

bool isPyroWaveOfferedBySdp(const char* sdpPayload) {
    return sdpPayload != NULL &&
        (strstr(sdpPayload, " PYROWAVE/90000") != NULL ||
         strstr(sdpPayload, "a=x-ss-pyrowave.bitstream:") != NULL);
}

// PyroWave revisions that emit the frozen v1 bitstream: 186f0393 and every
// later commit on upstream Themaister/pyrowave master
// (git rev-list --ancestry-path 186f0393..a32b05e0), oldest first. The v1 spec
// (bitstream/bitstream.md) froze on 2026-10-03; later commits change encoders,
// APIs and decoder fixes only, and a32b05e decodes 186f0393 streams bit-exactly.
// Append newer upstream ids here once the moonlight-pyrowave v1 corpus passes
// against them; never add ids from a bitstream change (that would be v2).
static const char* const pyroWaveV1BitstreamIds[] = {
    "186f0393", // 2026-09-23 Fix trivial warning.
    "7d2b4562", // 2026-09-25 Expose support for realtime encode queues.
    "89f7e47d", // 2026-09-25 Fix .def file
    "a62f3749", // 2026-10-03 Move towards freezing the bitstream spec.
    "5586e86e", // 2026-10-03 Fix pkgconfig install dir.
    "c786c869", // 2026-10-03 Freeze the stability of public API/ABI.
    "f2376199", // 2026-10-03 Include vulkan.h by default if not already included.
    "c0f1be24", // 2026-10-04 Register the thread index.
    "9ae4ea5b", // 2026-10-05 Overhaul the CPU encode/decode APIs a bit.
    "06883805", // 2026-10-05 Improve potential throughput of CPU buffer encoder.
    "7c60ef14", // 2026-10-05 Implemented pyrowave_device_report_performance_stats() for M
    "e24a1aac", // 2026-10-05 Merge pull request #22 from slouken/metal
    "7c52eeea", // 2026-10-05 Set CFBundleVersion in the Xcode framework
    "c0b997f8", // 2026-10-05 Merge pull request #23 from slouken/metal
    "1a9bd79f", // 2026-10-05 Add async encode API.
    "efb62300", // 2026-10-05 Fix a minor OOB in analyze RDO shader.
    "22c42a71", // 2026-10-05 Add async CPU buffer decode API.
    "9855e9e3", // 2026-10-06 Update Granite.
    "8c291419", // 2026-10-06 Add YCbCr range to the scaled encode API.
    "7b609ecf", // 2026-10-06 Revert Granite pin to upstream master.
    "9dd29574", // 2026-10-06 Fixup 10-bit rescaling.
    "721a07a9", // 2026-10-06 Fix plane size check.
    "a4084b94", // 2026-10-07 Remove the awkward *2() entry point.
    "16bd8c48", // 2026-10-07 Merge branch 'scaled-encode-ycbcr-range' of https://github.c
    "215d3f3c", // 2026-10-07 Call out MKV-style global headers.
    "671e4a7e", // 2026-10-07 Update Granite checkout.
    "14ac4ace", // 2026-10-07 Move magic into the PWV1Header.
    "36e3305a", // 2026-10-07 Remove some obsolete capture code.
    "03391df4", // 2026-10-07 Clarify global header format.
    "506dafda", // 2026-10-07 Merge pull request #26 from Themaister/freeze
    "03ab1fdc", // 2026-10-07 Update bitstream link
    "01ec4652", // 2026-10-07 Fix typo
    "7338dcd1", // 2026-10-07 Fix MSVC build.
    "e340a027", // 2026-10-07 Update the dll name.
    "25573faa", // 2026-10-07 Fix encode desktop example.
    "449864e4", // 2026-10-07 Fix error tolerance in ycbcr test.
    "3615e88d", // 2026-10-07 Updated Metal port to version 1.0.0
    "502a3b52", // 2026-10-08 Fix some LOGE messages
    "a0d2e71e", // 2026-10-13 Fix some bugs with Fragment iDWT and edge handling.
    "572bfad4", // 2026-10-17 Lower requirement to core VK 1.1 with some exts.
    "21f099d2", // 2026-10-17 Enable 1.3 in interop tests.
    "146d5a35", // 2026-10-22 Added Vulkan P010 support
    "79a3232a", // 2026-10-22 Added Metal P010 support
    "e79b2736", // 2026-10-26 Fix truncated prefix scan in rate control finalize
    "e87453a9", // 2026-10-26 Fix rate-control bugs that cause colour loss at low bitrates
    "819ba83c", // 2026-10-26 Update slangmosh.
    "d7a03df7", // 2026-10-26 Don't mess around with GRANITE_FFMPEG unless we're top level
    "7fe0e266", // 2026-10-27 Port shader quality fixes to Metal
    "a32b05e0", // 2026-11-11 Fix dequant plane offsets for subgroup sizes below 16 (#35)
};

#define PYROWAVE_BITSTREAM_ID_LEN 8

static char lowerHexDigit(char c) {
    if (c >= '0' && c <= '9') {
        return c;
    }
    if (c >= 'a' && c <= 'f') {
        return c;
    }
    if (c >= 'A' && c <= 'F') {
        return (char)(c - 'A' + 'a');
    }
    return 0;
}

bool LiIsPyroWaveBitstreamCompatible(const char* bitstreamId) {
    char prefix[PYROWAVE_BITSTREAM_ID_LEN + 1];
    size_t len;
    size_t i;

    if (bitstreamId == NULL) {
        return false;
    }

    // An abbreviated (8 digits, as Vibeshine sends) or full commit id; all hex.
    len = strlen(bitstreamId);
    if (len < PYROWAVE_BITSTREAM_ID_LEN || len > 40) {
        return false;
    }
    for (i = 0; i < len; i++) {
        char c = lowerHexDigit(bitstreamId[i]);
        if (c == 0) {
            return false;
        }
        if (i < PYROWAVE_BITSTREAM_ID_LEN) {
            prefix[i] = c;
        }
    }
    prefix[PYROWAVE_BITSTREAM_ID_LEN] = '\0';

    for (i = 0; i < sizeof(pyroWaveV1BitstreamIds) / sizeof(pyroWaveV1BitstreamIds[0]); i++) {
        if (strcmp(prefix, pyroWaveV1BitstreamIds[i]) == 0) {
            return true;
        }
    }
    return false;
}

// SDP attributes are in the form:
// a=x-nv-bwe.bwuSafeZoneLowLimit:70\r\n
// Copies a token-valued SDP attribute (up to whitespace) into val
bool parseSdpAttributeToToken(const char* payload, const char* name, char* val, size_t valSize) {
    if (payload == NULL || valSize == 0) {
        return false;
    }
    val[0] = '\0';

    const char* attribute = strstr(payload, name);
    if (!attribute) {
        return false;
    }

    const char* valst = strstr(attribute, ":");
    if (!valst) {
        return false;
    }
    valst++;

    size_t len = 0;
    while (valst[len] != '\0' && valst[len] != '\r' && valst[len] != '\n' &&
           valst[len] != ' ' && len + 1 < valSize) {
        val[len] = valst[len];
        len++;
    }
    val[len] = '\0';
    return len != 0;
}

void decidePyroWaveForDescribe(int supportedVideoFormats, int serverCodecModeSupport,
                               const char* sdpPayload, PPYROWAVE_DESCRIBE_DECISION decision) {
    memset(decision, 0, sizeof(*decision));
    decision->negotiableVideoFormats = supportedVideoFormats;
    if (sdpPayload == NULL) {
        decision->negotiableVideoFormats &= ~VIDEO_FORMAT_MASK_PYROWAVE;
        return;
    }

    parseSdpAttributeToToken(sdpPayload, "x-ss-pyrowave.bitstream",
                             decision->bitstreamId, sizeof(decision->bitstreamId));

    // SCM_PYROWAVE is SCM_MPEG2 on upstream Sunshine, so the host is only
    // PyroWave-capable when its DESCRIBE response carries the PyroWave markers.
    decision->hostPyroWaveCapable = (serverCodecModeSupport & SCM_PYROWAVE) &&
        isPyroWaveOfferedBySdp(sdpPayload);

    // Amaterasu probes the extension for each launch. Its SDP advertises
    // a bitstream revision only when this ticket can use PyroWave, and we
    // take it only when that revision is in our bitstream family (v1).
    decision->launchScoped = strstr(sdpPayload, "\r\ns=Amaterasu\r\n") != NULL;
    decision->bitstreamCompatible = LiIsPyroWaveBitstreamCompatible(decision->bitstreamId);
    decision->offered = decision->hostPyroWaveCapable &&
        (!decision->launchScoped || decision->bitstreamCompatible);
    decision->fallback = (supportedVideoFormats & VIDEO_FORMAT_MASK_PYROWAVE) != 0 &&
        decision->launchScoped && !decision->offered;

    if (!decision->offered) {
        decision->negotiableVideoFormats &= ~VIDEO_FORMAT_MASK_PYROWAVE;
    }
    if (decision->fallback) {
        decision->versionFallback = decision->bitstreamId[0] != '\0' && !decision->bitstreamCompatible;
        // The launch's HDR mode was chosen using this same client mask.
        // Only negotiate an HDR-capable substitute for an HDR launch.
        if (supportedVideoFormats & VIDEO_FORMAT_MASK_10BIT) {
            decision->negotiableVideoFormats &= VIDEO_FORMAT_AV1_MAIN10 | VIDEO_FORMAT_AV1_HIGH10_444 |
                                                VIDEO_FORMAT_H265_MAIN10 | VIDEO_FORMAT_H265_REXT10_444;
        }
    }
}

int chooseVideoFormat(int supportedVideoFormats, int serverCodecModeSupport, const char* sdpPayload) {
    if (sdpPayload == NULL) {
        return 0;
    }

    // PyroWave is an explicit client opt-in, so it takes precedence when offered.
    // Its SCM bits overlap upstream's MPEG-2/H.263+ bits, so the DESCRIBE markers
    // are required as well; without them SCM_PYROWAVE means SCM_MPEG2.
    if ((supportedVideoFormats & VIDEO_FORMAT_MASK_PYROWAVE) && (serverCodecModeSupport & SCM_PYROWAVE) &&
            isPyroWaveOfferedBySdp(sdpPayload)) {
        if ((supportedVideoFormats & VIDEO_FORMAT_PYROWAVE_HDR10_444) && (serverCodecModeSupport & SCM_PYROWAVE_HDR10_444)) {
            return VIDEO_FORMAT_PYROWAVE_HDR10_444;
        }
        if ((supportedVideoFormats & VIDEO_FORMAT_PYROWAVE_HDR10) && (serverCodecModeSupport & SCM_PYROWAVE_HDR10)) {
            return VIDEO_FORMAT_PYROWAVE_HDR10;
        }
        if ((supportedVideoFormats & VIDEO_FORMAT_PYROWAVE_444) && (serverCodecModeSupport & SCM_PYROWAVE_444)) {
            return VIDEO_FORMAT_PYROWAVE_444;
        }
        // As in Nonary/moonlight-common-c, any PyroWave opt-in implies 8-bit 4:2:0 support
        return VIDEO_FORMAT_PYROWAVE;
    }

    if (strstr(sdpPayload, "AV1/90000") != NULL) {
        if ((supportedVideoFormats & VIDEO_FORMAT_AV1_HIGH10_444) && (serverCodecModeSupport & SCM_AV1_HIGH10_444)) {
            return VIDEO_FORMAT_AV1_HIGH10_444;
        }
        if ((supportedVideoFormats & VIDEO_FORMAT_AV1_MAIN10) && (serverCodecModeSupport & SCM_AV1_MAIN10)) {
            return VIDEO_FORMAT_AV1_MAIN10;
        }
        if ((supportedVideoFormats & VIDEO_FORMAT_AV1_HIGH8_444) && (serverCodecModeSupport & SCM_AV1_HIGH8_444)) {
            return VIDEO_FORMAT_AV1_HIGH8_444;
        }
        if ((supportedVideoFormats & VIDEO_FORMAT_AV1_MAIN8) &&
                (serverCodecModeSupport == 0 || (serverCodecModeSupport & SCM_AV1_MAIN8))) {
            return VIDEO_FORMAT_AV1_MAIN8;
        }
    }

    // GameStream identifies HEVC support using the VPS prefix in this attribute.
    if (strstr(sdpPayload, "sprop-parameter-sets=AAAAAU") != NULL) {
        if ((supportedVideoFormats & VIDEO_FORMAT_H265_REXT10_444) && (serverCodecModeSupport & SCM_HEVC_REXT10_444)) {
            return VIDEO_FORMAT_H265_REXT10_444;
        }
        if ((supportedVideoFormats & VIDEO_FORMAT_H265_MAIN10) && (serverCodecModeSupport & SCM_HEVC_MAIN10)) {
            return VIDEO_FORMAT_H265_MAIN10;
        }
        if ((supportedVideoFormats & VIDEO_FORMAT_H265_REXT8_444) && (serverCodecModeSupport & SCM_HEVC_REXT8_444)) {
            return VIDEO_FORMAT_H265_REXT8_444;
        }
        if ((supportedVideoFormats & VIDEO_FORMAT_H265) &&
                (serverCodecModeSupport == 0 || (serverCodecModeSupport & SCM_HEVC))) {
            return VIDEO_FORMAT_H265;
        }
    }

    if ((supportedVideoFormats & VIDEO_FORMAT_H264_HIGH8_444) && (serverCodecModeSupport & SCM_H264_HIGH8_444)) {
        return VIDEO_FORMAT_H264_HIGH8_444;
    }
    if ((supportedVideoFormats & VIDEO_FORMAT_H264) &&
            (serverCodecModeSupport == 0 || (serverCodecModeSupport & SCM_H264))) {
        return VIDEO_FORMAT_H264;
    }

    // Legacy codecs are opt-in Sunshine protocol extensions, available to any client.
    if ((supportedVideoFormats & VIDEO_FORMAT_MPEG2) && (serverCodecModeSupport & SCM_MPEG2) &&
            (strstr(sdpPayload, "MPV/90000") != NULL || strstr(sdpPayload, "MPEG2/90000") != NULL ||
             strstr(sdpPayload, "MPEG-2/90000") != NULL)) {
        return VIDEO_FORMAT_MPEG2;
    }
    if ((supportedVideoFormats & VIDEO_FORMAT_H263P) && (serverCodecModeSupport & SCM_H263P) &&
            (strstr(sdpPayload, "H263-1998/90000") != NULL || strstr(sdpPayload, "H263-2000/90000") != NULL)) {
        return VIDEO_FORMAT_H263P;
    }

    return 0;
}

int getVideoBitStreamFormat(int videoFormat) {
    switch (videoFormat) {
        case VIDEO_FORMAT_H264:
        case VIDEO_FORMAT_H264_HIGH8_444:
            return 0;
        case VIDEO_FORMAT_H265:
        case VIDEO_FORMAT_H265_MAIN10:
        case VIDEO_FORMAT_H265_REXT8_444:
        case VIDEO_FORMAT_H265_REXT10_444:
            return 1;
        case VIDEO_FORMAT_AV1_MAIN8:
        case VIDEO_FORMAT_AV1_MAIN10:
        case VIDEO_FORMAT_AV1_HIGH8_444:
        case VIDEO_FORMAT_AV1_HIGH10_444:
            return 2;
        case VIDEO_FORMAT_MPEG2:
            return 3;
        case VIDEO_FORMAT_PYROWAVE:
        case VIDEO_FORMAT_PYROWAVE_444:
        case VIDEO_FORMAT_PYROWAVE_HDR10:
        case VIDEO_FORMAT_PYROWAVE_HDR10_444:
            // Vibeshine's PyroWave bitStreamFormat; only negotiated after the DESCRIBE markers
            return 3;
        case VIDEO_FORMAT_H263P:
            return 4;
        default:
            return -1;
    }
}

int choosePyroWaveFallbackBitrate(int supportedVideoFormats, int negotiatedVideoFormat,
                                  int bitrate, int fallbackBitrate) {
    if ((supportedVideoFormats & VIDEO_FORMAT_MASK_PYROWAVE) &&
            negotiatedVideoFormat != 0 &&
            !(negotiatedVideoFormat & VIDEO_FORMAT_MASK_PYROWAVE) &&
            fallbackBitrate > 0) {
        return fallbackBitrate;
    }
    return bitrate;
}

const char* getAudioCodecSdpName(int audioCodec) {
    switch (audioCodec) {
    case AUDIO_CODEC_AC3:
        return "AC3";
    case AUDIO_CODEC_EAC3:
        return "EAC3";
    default:
        return "Opus";
    }
}

int chooseAudioCodec(int supportedAudioCodecs, int channelCount, const char* sdpPayload) {
    static const char prefix[] = "a=x-ss-audio-codec-offer:";
    int offered = AUDIO_CODEC_OPUS;
    bool seen = false;

    if (sdpPayload == NULL || (supportedAudioCodecs & AUDIO_CODEC_MASK_DOLBY) == 0 ||
            (channelCount != 2 && channelCount != 6)) {
        return AUDIO_CODEC_OPUS;
    }

    for (const char* line = sdpPayload; line != NULL && *line != '\0';) {
        const char* newline = strchr(line, '\n');
        if (strncmp(line, prefix, sizeof(prefix) - 1) == 0) {
            const char* value = line + sizeof(prefix) - 1;
            size_t len = newline ? (size_t)(newline - value) : strlen(value);
            if (len > 0 && value[len - 1] == '\r') {
                len--;
            }

            if (seen) {
                // Ambiguous offer; stay on Opus
                return AUDIO_CODEC_OPUS;
            }
            seen = true;

            if (len == 3 && strncmp(value, "AC3", 3) == 0) {
                offered = AUDIO_CODEC_AC3;
            }
            else if (len == 4 && strncmp(value, "EAC3", 4) == 0) {
                offered = AUDIO_CODEC_EAC3;
            }
        }
        line = newline ? newline + 1 : NULL;
    }

    return (supportedAudioCodecs & offered) ? offered : AUDIO_CODEC_OPUS;
}

bool wantDolbyHighQuality(int supportedAudioCodecs, int negotiatedAudioCodec) {
    return (negotiatedAudioCodec & AUDIO_CODEC_MASK_DOLBY) != 0 &&
           (supportedAudioCodecs & negotiatedAudioCodec) != 0 &&
           (supportedAudioCodecs & AUDIO_CODEC_FLAG_DOLBY_HIGH_QUALITY) != 0;
}

int parseAudioQualityHeader(const char* value) {
    if (value == NULL) {
        return LI_AUDIO_QUALITY_UNKNOWN;
    }

    // Tolerate surrounding whitespace only
    while (*value == ' ' || *value == '\t') {
        value++;
    }
    if (*value != '0' && *value != '1') {
        return LI_AUDIO_QUALITY_UNKNOWN;
    }
    int quality = *value == '1' ? LI_AUDIO_QUALITY_HIGH : LI_AUDIO_QUALITY_STANDARD;
    for (value++; *value != '\0'; value++) {
        if (*value != ' ' && *value != '\t' && *value != '\r' && *value != '\n') {
            return LI_AUDIO_QUALITY_UNKNOWN;
        }
    }
    return quality;
}
