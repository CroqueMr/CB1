/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef DVBRIDGE_HEVC_PACKET_H
#define DVBRIDGE_HEVC_PACKET_H

#include <stdbool.h>
#include <libavcodec/avcodec.h>

/* dovi_split preserves the EL configuration's NAL framing, independently
 * of the BL input. Optionally verify exactly one picture in the packet. */
static inline int packet_picture_nal_type(const AVPacket *packet, const AVCodecContext *parameters,
                                          unsigned *pictures, bool require_idr)
{
    int first = -1;
    if (pictures)
        *pictures = 0;
    if (parameters->extradata_size >= 23 && parameters->extradata[0] == 1) {
        const int length_size = (parameters->extradata[21] & 3) + 1;
        int i = 0;
        for (; i <= packet->size - length_size;) {
            uint32_t length = 0;
            for (int j = 0; j < length_size; ++j)
                length = (length << 8) | packet->data[i++];
            if (length < 2 || length > (uint32_t)(packet->size - i))
                return -1;
            int type = (packet->data[i] >> 1) & 63;
            if (type < 32) {
                if (!pictures)
                    return type;
                if (length < 3)
                    return -1;
                const bool starts_picture = packet->data[i+2] >> 7;
                if (require_idr && ((type != 19 && type != 20) ||
                                    (first < 0) != starts_picture || (first >= 0 && type != first)))
                    return -1;
                if (first < 0)
                    first = type;
                *pictures += starts_picture;
            }
            i += length;
        }
        return i == packet->size ? first : -1;
    }
    for (int i=0;i+4<packet->size;++i)
        if (!packet->data[i] && !packet->data[i+1] && packet->data[i+2]==1) {
            int type=(packet->data[i+3]>>1)&63;
            if (type < 32) {
                if (!pictures)
                    return type;
                if (i+5 >= packet->size)
                    return -1;
                const bool starts_picture = packet->data[i+5] >> 7;
                if (require_idr && ((type != 19 && type != 20) ||
                                    (first < 0) != starts_picture || (first >= 0 && type != first)))
                    return -1;
                if (first < 0)
                    first = type;
                *pictures += starts_picture;
            }
        }
    return first;
}

static inline int picture_nal_type(const AVPacket *packet, const AVCodecContext *parameters,
                                   unsigned *pictures)
{
    return packet_picture_nal_type(packet, parameters, pictures, false);
}
#endif
