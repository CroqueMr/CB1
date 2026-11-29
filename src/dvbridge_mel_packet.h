/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef DVBRIDGE_MEL_PACKET_H
#define DVBRIDGE_MEL_PACKET_H
#include "dvbridge_metadata_bounds.h"
#include <libavcodec/avcodec.h>
#include <libavcodec/codec_par.h>
#include <libavutil/mem.h>

static inline bool dvbridge_packet_no_residual(AVDOVIPacketParser **parser,
                                                const AVCodecParameters *par, const AVPacket *packet)
{
    AVDOVIMetadata *metadata = NULL;
    int size = av_hevc_packet_dovi_metadata(parser, par, packet, &metadata);
    bool mel = size > 0 && dvbridge_metadata_bounds(metadata, (size_t)size) &&
        (av_dovi_get_header(metadata)->disable_residual_flag == 1 || dvbridge_dv_is_mel(metadata));
    av_free(metadata);
    return mel;
}
#endif
