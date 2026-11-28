/**
 * @file VideoFormats.h
 * @brief Internal codec negotiation and GameStream wire-format helpers.
 */
#pragma once

#include "Limelight.h"

#include <stdbool.h>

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
 * @brief Map a negotiated codec to its GameStream bitStreamFormat value.
 *
 * @param videoFormat One negotiated VIDEO_FORMAT value.
 * @return Wire value from zero through four, or -1 for an invalid format.
 *         PyroWave also maps to 3 (Vibeshine), which upstream uses for MPEG-2.
 */
int getVideoBitStreamFormat(int videoFormat);
