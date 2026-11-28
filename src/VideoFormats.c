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
