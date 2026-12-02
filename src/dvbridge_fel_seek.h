/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef DVBRIDGE_FEL_SEEK_H
#define DVBRIDGE_FEL_SEEK_H
#include <libavformat/avformat.h>
#include <libavcodec/bsf.h>
#include <libavcodec/avcodec.h>
#include <libavutil/time.h>
#include <limits.h>
#include <stdbool.h>
#include "dvbridge_mel_packet.h"

struct dvbridge_seek_key { int64_t pts, position; };

/* Header-only bounded random-access probe. The caller must perform its final
 * av_seek_frame after this probe, including on failure. No pixels are decoded.
 * Target and result use the selected video stream's time base. */
static int64_t dvbridge_fel_seek_point_at(AVFormatContext *format, int video, int64_t target,
                                        int64_t *position, const AVCodecParameters *original_base)
{
    if (position) *position = -1;
    AVStream *stream = format->streams[video];
    int enhancement = -1;
    for (unsigned i = 0; i < format->nb_stream_groups; ++i) {
        const AVStreamGroup *group = format->stream_groups[i];
        if (group->type != AV_STREAM_GROUP_PARAMS_DOLBY_VISION || group->nb_streams != 2 ||
            !group->params.layered_video || group->params.layered_video->el_index > 1)
            continue;
        unsigned el = group->params.layered_video->el_index;
        if (group->streams[1-el] == stream &&
            group->streams[el]->codecpar->codec_id == AV_CODEC_ID_HEVC)
            enhancement = group->streams[el]->index;
    }
    const int windows[] = {0, -1, 2, 8, 32, 128};
    int64_t deadline = av_gettime_relative() + 3000000;
    size_t bytes = 0;
    int64_t found = AV_NOPTS_VALUE;
    int64_t found_position = -1;
    int64_t prefix_anchor = AV_NOPTS_VALUE, prefix_position = -1;
    const AVRational seconds = {1,1};
    for (unsigned attempt = 0; attempt < sizeof(windows)/sizeof(*windows); ++attempt) {
        const bool prefix = windows[attempt] < 0;
        int64_t start = prefix ? (stream->start_time == AV_NOPTS_VALUE ? 0 : stream->start_time) :
            target - av_rescale_q(windows[attempt], seconds, stream->time_base);
        if (stream->start_time != AV_NOPTS_VALUE && start < stream->start_time)
            start = stream->start_time;
        if (av_seek_frame(format, video, start, AVSEEK_FLAG_BACKWARD) < 0) {
            if (prefix) continue;
            break;
        }
        /* Preserve the fast local attempt. A short optional prefix proof supplies
         * sparse-key files without a cache, bigger queues or larger probe budget. */
        const size_t prefix_bytes = bytes + 32u*1024u*1024u;
        int64_t window_deadline = av_gettime_relative() + 375000;
        if (!prefix || window_deadline > deadline) window_deadline = deadline;
        AVBSFContext *split = NULL, *base = NULL;
        AVCodecParserContext *bp = av_parser_init(AV_CODEC_ID_HEVC);
        AVCodecParserContext *ep = av_parser_init(AV_CODEC_ID_HEVC);
        AVCodecContext *bc = avcodec_alloc_context3(NULL), *ec = avcodec_alloc_context3(NULL);
        AVPacket *packet = av_packet_alloc(), *el = av_packet_alloc();
        int64_t base_key = AV_NOPTS_VALUE;
        /* Any bounded local packed-stream probe may prove a MEL-only
         * random-access interval. Never use the prefix or container flag
         * to infer local residual-free admission. */
        int64_t mel_anchor = AV_NOPTS_VALUE;
        const bool mel_probe = enhancement < 0 && !prefix;
        AVDOVIPacketParser *mel_parser = NULL;
        // Independently interleaved tracks may deliver several keys ahead.
        enum { seek_key_history = 128 };
        struct dvbridge_seek_key keys[2][seek_key_history];
        unsigned key_count[2] = {0};
        unsigned passed = 0;
        const unsigned demux_limit = prefix ? 1500u : 120000u;
        if (!bp || !ep || !bc || !ec || !packet || !el ||
            av_bsf_list_parse_str(enhancement < 0 ? "dovi_split=mode=el" : "hevc_mp4toannexb", &split) < 0 ||
            avcodec_parameters_copy(split->par_in, enhancement < 0 ? stream->codecpar :
                format->streams[enhancement]->codecpar) < 0)
            goto cleanup;
        split->time_base_in = enhancement < 0 ? stream->time_base : format->streams[enhancement]->time_base;
        if (av_bsf_init(split) < 0 ||
            avcodec_parameters_to_context(ec, split->par_out) < 0)
            goto cleanup;
        if (enhancement >= 0) {
            if (av_bsf_list_parse_str("hevc_mp4toannexb", &base) < 0 ||
                avcodec_parameters_copy(base->par_in, original_base ? original_base : stream->codecpar) < 0)
                goto cleanup;
            base->time_base_in = stream->time_base;
            if (av_bsf_init(base) < 0) goto cleanup;
        }
        if (avcodec_parameters_to_context(bc, base ? base->par_out : stream->codecpar) < 0)
            goto cleanup;
        bp->flags = ep->flags = PARSER_FLAG_COMPLETE_FRAMES;
        /* Dense audio and subtitle tracks consume I/O, but supply no layer keys.
         * Keep a separate demux ceiling for streams of very small packets. */
        for (unsigned count = 0, layer_packets = 0;
             count < demux_limit && layer_packets < 12000u && bytes < 256u*1024u*1024u &&
             (!prefix || bytes < prefix_bytes) && av_gettime_relative() < window_deadline; ++count) {
            if (av_read_frame(format, packet) < 0)
                break;
            bytes += packet->size > 0 ? packet->size : 0;
            const bool is_el = enhancement >= 0 && packet->stream_index == enhancement;
            if (packet->stream_index != video && !is_el) {
                av_packet_unref(packet);
                continue;
            }
            ++layer_packets;
            if (enhancement >= 0) {
                AVBSFContext *filter = is_el ? split : base;
                AVCodecParserContext *parser = is_el ? ep : bp;
                AVCodecContext *codec = is_el ? ec : bc;
                if (av_bsf_send_packet(filter, packet) < 0) break;
                while (av_bsf_receive_packet(filter, el) >= 0) {
                    if (el->pts == AV_NOPTS_VALUE) {
                        av_packet_unref(el);
                        continue;
                    }
                    const int at_target = av_compare_ts(el->pts, filter->time_base_out,
                                                        target, stream->time_base);
                    uint8_t *out; int size;
                    if (at_target > 0) passed |= is_el ? 2 : 1;
                    if (at_target <= 0 &&
                        av_parser_parse2(parser,codec,&out,&size,el->data,el->size,
                            el->pts,el->dts,el->pos) == el->size && size > 0 && parser->key_frame == 1) {
                        const AVRational other_clock = is_el ? base->time_base_out : split->time_base_out;
                        const unsigned other_count = key_count[!is_el] < seek_key_history ?
                            key_count[!is_el] : seek_key_history;
                        for (unsigned i = 0; i < other_count; ++i) {
                            const struct dvbridge_seek_key other = keys[!is_el][i];
                            if (av_compare_ts(el->pts, filter->time_base_out, other.pts, other_clock))
                                continue;
                            const int64_t common = av_rescale_q(el->pts, filter->time_base_out, stream->time_base);
                            if (found == AV_NOPTS_VALUE || common > found) {
                                found = common;
                                found_position = el->pos >= 0 && other.position >= 0 ?
                                    (el->pos < other.position ? el->pos : other.position) : -1;
                            }
                            break;
                        }
                        keys[is_el][key_count[is_el]++ % seek_key_history] =
                            (struct dvbridge_seek_key){el->pts, el->pos};
                    }
                    av_packet_unref(el);
                }
                if (passed == 3 || (prefix && found != AV_NOPTS_VALUE)) break;
                continue;
            }
            int64_t pts = packet->pts;
            if (pts == AV_NOPTS_VALUE) { av_packet_unref(packet); break; }
            if (pts > target && mel_anchor == AV_NOPTS_VALUE) { av_packet_unref(packet); break; }
            uint8_t *out; int size;
            bp->output_picture_number = INT_MIN;
            if (av_parser_parse2(bp,bc,&out,&size,packet->data,packet->size,
                                 pts,packet->dts,packet->pos) != packet->size ||
                !size || bp->output_picture_number == INT_MIN)
                break;
            const bool starts_mel = bp->key_frame == 1 && (packet->flags & AV_PKT_FLAG_KEY) &&
                                    pts <= target;
            if (mel_probe && (mel_anchor != AV_NOPTS_VALUE || starts_mel)) {
                // Start proof at a key the final timestamp seek can reach.
                // A missing or residual-bearing RPU invalidates this interval,
                // but a later key can start again without its RPU references.
                if (!dvbridge_packet_no_residual(&mel_parser, stream->codecpar, packet)) {
                    mel_anchor = AV_NOPTS_VALUE;
                    av_hevc_packet_dovi_parser_free(&mel_parser);
                } else if (mel_anchor == AV_NOPTS_VALUE) {
                    mel_anchor = pts;
                } else if (bp->key_frame == 1 && pts > target) {
                    if (found == AV_NOPTS_VALUE || mel_anchor > found)
                        found = mel_anchor;
                    av_log(format, AV_LOG_DEBUG,
                           "DV MEL: RPU-verified local BL seek anchor %lld\n", (long long)found);
                    av_packet_unref(packet);
                    break;
                }
            }
            if (pts > target) {
                av_packet_unref(packet);
                if (mel_anchor == AV_NOPTS_VALUE) break;
                continue;
            }
            if (bp->key_frame == 1) base_key = pts;
            if (av_bsf_send_packet(split, packet) < 0) break;
            while (av_bsf_receive_packet(split, el) >= 0) {
                ep->output_picture_number = INT_MIN;
                int used = av_parser_parse2(ep,ec,&out,&size,el->data,el->size,pts,el->dts,el->pos);
                bool common = bp->key_frame == 1 && ep->key_frame == 1 &&
                              bp->output_picture_number == ep->output_picture_number;
                bool idr = stream->codecpar->video_delay == 0 && ep->key_frame == 1 &&
                           ep->output_picture_number == 0;
                if (used == el->size && size > 0 && base_key != AV_NOPTS_VALUE && (common || idr))
                    found = base_key;
                av_packet_unref(el);
            }
            av_packet_unref(packet);
            if ((windows[attempt] == 0 && (found != AV_NOPTS_VALUE || mel_anchor == AV_NOPTS_VALUE)) ||
                (pts == target && mel_anchor == AV_NOPTS_VALUE) ||
                (prefix && found != AV_NOPTS_VALUE)) break;
        }
cleanup:
        av_hevc_packet_dovi_parser_free(&mel_parser);
        av_packet_free(&packet); av_packet_free(&el);
        av_parser_close(bp); av_parser_close(ep);
        avcodec_free_context(&bc); avcodec_free_context(&ec); av_bsf_free(&split); av_bsf_free(&base);
        if (prefix) {
            prefix_anchor = found;
            prefix_position = found_position;
            found = AV_NOPTS_VALUE;
            found_position = -1;
        }
        if (found != AV_NOPTS_VALUE || av_gettime_relative() >= deadline || bytes >= 256u*1024u*1024u)
            break;
    }
    if (found == AV_NOPTS_VALUE) {
        found = prefix_anchor;
        found_position = prefix_position;
    }
    if (position) *position = found_position;
    return found;
}
static int64_t dvbridge_fel_seek_point(AVFormatContext *format, int video, int64_t target)
{ return dvbridge_fel_seek_point_at(format, video, target, NULL, NULL); }
#endif
