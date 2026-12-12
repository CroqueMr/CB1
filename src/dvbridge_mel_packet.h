/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef DVBRIDGE_MEL_PACKET_H
#define DVBRIDGE_MEL_PACKET_H
#include "dvbridge_metadata_bounds.h"
#include <libavcodec/avcodec.h>
#include <libavcodec/codec_par.h>
#include <libavutil/mem.h>

enum dvbridge_mel_rpu_status {
    DVBRIDGE_MEL_RPU_NONE, DVBRIDGE_MEL_RPU_INVALID, DVBRIDGE_MEL_RPU_RESIDUAL, DVBRIDGE_MEL_RPU_VERIFIED
};

static inline enum dvbridge_mel_rpu_status dvbridge_probe_mel_rpu(
    AVDOVIPacketParser **parser, const AVCodecParameters *par, const AVPacket *packet)
{
    AVDOVIMetadata *metadata = NULL;
    int size = av_hevc_packet_dovi_metadata(parser, par, packet, &metadata);
    enum dvbridge_mel_rpu_status status = DVBRIDGE_MEL_RPU_NONE;
    if (size < 0 || (size > 0 && !dvbridge_metadata_bounds(metadata, (size_t)size)))
        status = DVBRIDGE_MEL_RPU_INVALID;
    else if (size > 0)
        status = av_dovi_get_header(metadata)->disable_residual_flag == 1 || dvbridge_dv_is_mel(metadata) ?
            DVBRIDGE_MEL_RPU_VERIFIED : DVBRIDGE_MEL_RPU_RESIDUAL;
    av_free(metadata);
    return status;
}

static inline bool dvbridge_packet_no_residual(AVDOVIPacketParser **parser,
                                               const AVCodecParameters *par, const AVPacket *packet)
{
    return dvbridge_probe_mel_rpu(parser, par, packet) == DVBRIDGE_MEL_RPU_VERIFIED;
}
#endif
