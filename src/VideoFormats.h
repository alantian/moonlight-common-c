/**
 * @file VideoFormats.h
 * @brief Internal codec negotiation and GameStream wire-format helpers.
 */
#pragma once

#include "Limelight.h"

#include <stdbool.h>
#include <stddef.h>

/**
 * @brief Check an RTSP DESCRIBE payload for the PyroWave offer markers.
 *
 * Vibeshine emits both "a=rtpmap:99 PYROWAVE/90000" and
 * "a=x-ss-pyrowave.bitstream:<id>" whenever PyroWave is enabled; either one is
 * accepted. SCM_PYROWAVE/SCM_PYROWAVE_HDR10 share their values with upstream's
 * SCM_MPEG2/SCM_H263P, so the SCM bits alone never imply PyroWave.
 *
 * @param sdpPayload RTSP DESCRIBE payload.
 * @return true when the host offers PyroWave in this DESCRIBE response.
 */
bool isPyroWaveOfferedBySdp(const char* sdpPayload);

/**
 * @brief Choose a mutually supported codec without giving legacy codecs precedence.
 *
 * @param supportedVideoFormats Client decoder capability mask.
 * @param serverCodecModeSupport Host codec capability mask; zero permits baseline profiles on older hosts.
 * @param sdpPayload RTSP DESCRIBE payload advertising the host codecs.
 * @return One VIDEO_FORMAT value, or zero when no supported codec is available.
 */
int chooseVideoFormat(int supportedVideoFormats, int serverCodecModeSupport, const char* sdpPayload);

/**
 * @brief Copy a token-valued SDP attribute ("a=<name>:<token>") into val.
 *
 * The token ends at whitespace or the end of the line and is truncated to
 * valSize - 1 bytes.
 *
 * @return true when the attribute is present with a non-empty token.
 */
bool parseSdpAttributeToToken(const char* payload, const char* name, char* val, size_t valSize);

/**
 * @brief PyroWave decision for one RTSP DESCRIBE response (rule PW-2).
 */
typedef struct _PYROWAVE_DESCRIBE_DECISION {
    /** a=x-ss-pyrowave.bitstream token, empty when absent. */
    char bitstreamId[32];
    /** SCM_PYROWAVE and a PyroWave DESCRIBE marker. */
    bool hostPyroWaveCapable;
    /** bitstreamId is in the v1 family (LiIsPyroWaveBitstreamCompatible()). */
    bool bitstreamCompatible;
    /** The host scopes its offer to this launch (s=Amaterasu). */
    bool launchScoped;
    /** PyroWave may be negotiated for this launch. */
    bool offered;
    /** The client wanted PyroWave but a launch-scoped host did not offer it. */
    bool fallback;
    /** fallback because the host advertised an incompatible bitstream id. */
    bool versionFallback;
    /** Client formats left to negotiate with chooseVideoFormat(). */
    int negotiableVideoFormats;
} PYROWAVE_DESCRIBE_DECISION, *PPYROWAVE_DESCRIBE_DECISION;

/**
 * @brief Decide whether PyroWave is negotiable for this DESCRIBE response.
 *
 * Launch-scoped hosts (s=Amaterasu) offer PyroWave only with a v1 bitstream id;
 * otherwise the client falls back to a standard codec (10-bit codecs only for
 * an HDR launch). Other hosts negotiate PyroWave whenever it is offered.
 *
 * @param supportedVideoFormats STREAM_CONFIGURATION.supportedVideoFormats.
 * @param serverCodecModeSupport Host SCM mask.
 * @param sdpPayload RTSP DESCRIBE payload.
 * @param decision Filled in.
 */
void decidePyroWaveForDescribe(int supportedVideoFormats, int serverCodecModeSupport,
                               const char* sdpPayload, PPYROWAVE_DESCRIBE_DECISION decision);

/**
 * @brief Map a negotiated codec to its GameStream bitStreamFormat value.
 *
 * @param videoFormat One negotiated VIDEO_FORMAT value.
 * @return Wire value from zero through four, or -1 for an invalid format.
 *         PyroWave also maps to 3 (Vibeshine), which upstream uses for MPEG-2.
 */
int getVideoBitStreamFormat(int videoFormat);

/**
 * @brief Pick the stream bitrate once the video codec is known.
 *
 * A client that offers PyroWave together with standard codecs passes its
 * PyroWave bitrate as the stream bitrate and its standard-codec bitrate as the
 * fallback. The fallback applies only when PyroWave was offered, a standard
 * codec was negotiated and the fallback is positive.
 *
 * @param supportedVideoFormats STREAM_CONFIGURATION.supportedVideoFormats.
 * @param negotiatedVideoFormat Negotiated VIDEO_FORMAT value (0 = none).
 * @param bitrate STREAM_CONFIGURATION.bitrate.
 * @param fallbackBitrate STREAM_CONFIGURATION.pyrowaveFallbackBitrate (0 = off).
 * @return The bitrate to use for the stream.
 */
int choosePyroWaveFallbackBitrate(int supportedVideoFormats, int negotiatedVideoFormat,
                                  int bitrate, int fallbackBitrate);

/**
 * @brief Choose the audio codec to accept from a Vibeshine DESCRIBE offer.
 *
 * The host offers at most one compressed codec with a single
 * "a=x-ss-audio-codec-offer:<AC3|EAC3>" line. It is accepted only when the
 * client opted into that codec and the stream has 2 or 6 channels (the host
 * rejects any other channel count with 400 once accepted). Anything else,
 * including a missing, unknown or repeated offer, keeps Opus.
 * (Kept in this file so the clients' explicit source lists need no change.)
 *
 * @param supportedAudioCodecs STREAM_CONFIGURATION.supportedAudioCodecs mask.
 * @param channelCount Configured audio channel count.
 * @param sdpPayload RTSP DESCRIBE payload.
 * @return AUDIO_CODEC_OPUS, AUDIO_CODEC_AC3 or AUDIO_CODEC_EAC3.
 */
int chooseAudioCodec(int supportedAudioCodecs, int channelCount, const char* sdpPayload);

/**
 * @brief Decide whether ANNOUNCE requests the high Dolby bitrate.
 *
 * True only when a Dolby codec is being accepted (x-ss-audio-codec-accept is
 * sent) and the app set AUDIO_CODEC_FLAG_DOLBY_HIGH_QUALITY. Opus sessions keep
 * the stock x-nv-audio.surround.AudioQuality logic.
 *
 * @param supportedAudioCodecs STREAM_CONFIGURATION.supportedAudioCodecs mask.
 * @param negotiatedAudioCodec Codec chosen by chooseAudioCodec().
 * @return true to send x-nv-audio.surround.AudioQuality=1 for Dolby.
 */
bool wantDolbyHighQuality(int supportedAudioCodecs, int negotiatedAudioCodec);

/**
 * @brief Parse the host's x-nv-audio.surround.AudioQuality reply header.
 *
 * @param value Header content, or NULL when the host did not send it.
 * @return LI_AUDIO_QUALITY_STANDARD, LI_AUDIO_QUALITY_HIGH, or
 *         LI_AUDIO_QUALITY_UNKNOWN for a missing or malformed value.
 */
int parseAudioQualityHeader(const char* value);

/**
 * @brief Wire token for an AUDIO_CODEC_* value ("AC3", "EAC3", "Opus").
 */
const char* getAudioCodecSdpName(int audioCodec);
