/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef DVBRIDGE_FEL_SEEK_H
#define DVBRIDGE_FEL_SEEK_H
#include <libavformat/avformat.h>
#include <libavcodec/bsf.h>
#include <libavcodec/avcodec.h>
#include <libavutil/time.h>
#include <limits.h>
#include <stdbool.h>
#include <string.h>
#include "dvbridge_hevc_packet.h"
#include "dvbridge_mel_packet.h"

struct dvbridge_seek_key { int64_t pts, position; };

static inline bool dvbridge_seek_idr(const AVPacket *packet, const AVCodecContext *codec,
                                     const AVCodecParserContext *parser)
{
    if (parser->key_frame != 1 || parser->output_picture_number != 0)
        return false;
    unsigned pictures;
    const int type = packet_picture_nal_type(packet, codec, &pictures, true);
    return pictures == 1 && (type == 19 || type == 20);
}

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
    const unsigned window_count = sizeof(windows) / sizeof(*windows);
    bool retry_mel[sizeof(windows) / sizeof(*windows)] = {0};
    int64_t deadline = av_gettime_relative() + 3000000;
    const size_t byte_limit = 256u * 1024u * 1024u;
    size_t bytes = 0;
    int64_t found = AV_NOPTS_VALUE;
    int64_t found_position = -1;
    int64_t prefix_anchor = AV_NOPTS_VALUE, prefix_position = -1;
    const AVRational seconds = {1,1};
    const bool packed_matroska = enhancement < 0 && format->iformat &&
        !strcmp(format->iformat->name, "matroska,webm");
    int64_t cue_cursor = target, cue_deadline = 0, indexed_anchor = AV_NOPTS_VALUE;
    size_t cue_byte_limit = 0;
    unsigned cues_checked = 0;
    bool residual_observed = false;
    // Give the normal shared-key search first use of the existing budget.
    // Retry an obstructed local window only if that search found no local anchor.
    for (unsigned step = 0; step < 2 * window_count;) {
        const bool recover_mel = step >= window_count;
        const unsigned attempt = step % window_count;
        if (recover_mel && !retry_mel[attempt]) {
            ++step;
            continue;
        }
        if (recover_mel && av_gettime_relative() >= deadline) break;
        const bool prefix = windows[attempt] < 0;
        int64_t start = prefix ? (stream->start_time == AV_NOPTS_VALUE ? 0 : stream->start_time) :
            target - av_rescale_q(windows[attempt], seconds, stream->time_base);
        if (stream->start_time != AV_NOPTS_VALUE && start < stream->start_time)
            start = stream->start_time;
        bool indexed = false;
        // A wide forward probe can spend its I/O budget before reaching a
        // nearby shared IDR. Verify cues before widening the forward scan.
        if (!recover_mel && windows[attempt] == 8 && packed_matroska && residual_observed &&
            indexed_anchor == AV_NOPTS_VALUE && cues_checked < 48) {
            const int64_t now = av_gettime_relative();
            if (!cue_deadline && bytes < byte_limit && now < deadline) {
                const int64_t time_share = (deadline - now) / 2;
                const size_t byte_share = (byte_limit - bytes) / 2;
                cue_deadline = now + (time_share < 300000 ? time_share : 300000);
                cue_byte_limit = bytes + (byte_share < 32u*1024u*1024u ? byte_share : 32u*1024u*1024u);
            }
            if (bytes < cue_byte_limit && now < cue_deadline && now < deadline) {
                const AVIndexEntry *cue =
                    avformat_index_get_entry_from_timestamp(stream, cue_cursor, AVSEEK_FLAG_BACKWARD);
                const int64_t cue_floor = target - av_rescale_q(32, seconds, stream->time_base);
                if (cue && cue->timestamp >= cue_floor && cue->timestamp <= cue_cursor &&
                    (stream->start_time == AV_NOPTS_VALUE || cue->timestamp >= stream->start_time) &&
                    cue->timestamp > INT64_MIN && (cue->flags & AVINDEX_KEYFRAME)) {
                    start = cue->timestamp;
                    cue_cursor = start - 1;
                    ++cues_checked;
                    indexed = true;
                }
            }
        }
        if (!indexed) {
            ++step;
            if (!recover_mel && indexed_anchor != AV_NOPTS_VALUE && start < indexed_anchor)
                start = indexed_anchor;
        }
        const int seek = av_seek_frame(format, video, start, AVSEEK_FLAG_BACKWARD);
        if (seek < 0) {
            av_log(format, AV_LOG_DEBUG, "DV seek probe: window=%d start=%lld seek-error=%d\n",
                   windows[attempt], (long long)start, seek);
            if (prefix || recover_mel || indexed) continue;
            break;
        }
        /* Preserve the fast local attempt. A short optional prefix proof supplies
         * sparse-key files without a cache, bigger queues or larger probe budget. */
        const size_t prefix_bytes = bytes + 32u*1024u*1024u;
        int64_t window_deadline = av_gettime_relative() + 375000;
        if (!prefix || window_deadline > deadline) window_deadline = deadline;
        if (indexed && cue_deadline < window_deadline) window_deadline = cue_deadline;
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
        const bool mel_probe = enhancement < 0 && !prefix && !indexed;
        AVDOVIPacketParser *mel_parser = NULL;
        const char *mel_rejection = "none", *stop = "probe-init-error";
        int64_t rejected_pts = AV_NOPTS_VALUE;
        // Independently interleaved tracks may deliver several keys ahead.
        enum { seek_key_history = 128 };
        struct dvbridge_seek_key keys[2][seek_key_history];
        unsigned key_count[2] = {0};
        unsigned passed = 0;
        const unsigned demux_limit = prefix || indexed ? 1500u : 120000u;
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
        stop = "limit";
        /* Dense audio and subtitle tracks consume I/O, but supply no layer keys.
         * Keep a separate demux ceiling for streams of very small packets. */
        for (unsigned count = 0, layer_packets = 0;
             count < demux_limit && layer_packets < 12000u && bytes < byte_limit &&
             (!prefix || bytes < prefix_bytes) && (!indexed || bytes < cue_byte_limit) &&
             av_gettime_relative() < window_deadline; ++count) {
            const int read = av_read_frame(format, packet);
            if (read < 0) {
                stop = read == AVERROR_EOF ? "end-of-input" : "read-error";
                break;
            }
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
            if (pts == AV_NOPTS_VALUE || (pts > target && mel_anchor == AV_NOPTS_VALUE)) {
                stop = pts == AV_NOPTS_VALUE ? "missing-pts" : "past-target";
                av_packet_unref(packet);
                break;
            }
            if (recover_mel && mel_anchor == AV_NOPTS_VALUE) {
                if (!(packet->flags & AV_PKT_FLAG_KEY)) {
                    av_packet_unref(packet);
                    continue;
                }
                // The final seek will start here. Earlier in-band parameter
                // sets must not help validate this candidate key.
                av_parser_close(bp);
                bp = av_parser_init(AV_CODEC_ID_HEVC);
                if (!bp) { stop = "bl-parser-reset-failed"; break; }
                bp->flags = PARSER_FLAG_COMPLETE_FRAMES;
            }
            if (indexed && (pts != start || !(packet->flags & AV_PKT_FLAG_KEY))) break;
            uint8_t *out; int size;
            bp->output_picture_number = INT_MIN;
            if (av_parser_parse2(bp,bc,&out,&size,packet->data,packet->size,
                                 pts,packet->dts,packet->pos) != packet->size) {
                stop = "bl-parse-error";
                break;
            }
            if (!size || bp->output_picture_number == INT_MIN) {
                stop = "no-bl-picture";
                if (!recover_mel) {
                    retry_mel[attempt] = mel_probe && found == AV_NOPTS_VALUE && pts <= target;
                    break;
                }
                // Continue looking for an independent MEL key, without carrying any
                // parser evidence or admitting a shared key across the gap.
                mel_anchor = AV_NOPTS_VALUE;
                av_hevc_packet_dovi_parser_free(&mel_parser);
                mel_rejection = stop;
                rejected_pts = pts;
                stop = "limit";
                av_packet_unref(packet);
                continue;
            }
            const bool bl_key = bp->key_frame == 1 && pts <= target;
            const bool starts_mel = bl_key && (packet->flags & AV_PKT_FLAG_KEY);
            if (mel_probe && bl_key && !starts_mel) {
                mel_rejection = "unindexed-bl-key";
                rejected_pts = pts;
            }
            if (mel_probe && (mel_anchor != AV_NOPTS_VALUE || starts_mel)) {
                // Start proof at a key the final timestamp seek can reach.
                // A missing or residual-bearing RPU invalidates this interval,
                // but a later key can start again without its RPU references.
                const enum dvbridge_mel_rpu_status rpu = dvbridge_probe_mel_rpu(&mel_parser, stream->codecpar, packet);
                residual_observed |= rpu == DVBRIDGE_MEL_RPU_RESIDUAL;
                if (rpu != DVBRIDGE_MEL_RPU_VERIFIED) {
                    mel_rejection = rpu == DVBRIDGE_MEL_RPU_NONE ? "missing-rpu" :
                        rpu == DVBRIDGE_MEL_RPU_INVALID ? "invalid-rpu" : "residual-rpu";
                    rejected_pts = pts;
                    mel_anchor = AV_NOPTS_VALUE;
                    av_hevc_packet_dovi_parser_free(&mel_parser);
                } else if (mel_anchor == AV_NOPTS_VALUE) {
                    mel_anchor = pts;
                } else if (bp->key_frame == 1 && pts > target) {
                    if (found == AV_NOPTS_VALUE || mel_anchor > found)
                        found = mel_anchor;
                    av_log(format, AV_LOG_DEBUG,
                           "DV MEL: RPU-verified local BL seek anchor %lld\n", (long long)found);
                    stop = "mel-verified";
                    av_packet_unref(packet);
                    break;
                }
            }
            if (pts > target) {
                av_packet_unref(packet);
                if (mel_anchor == AV_NOPTS_VALUE) { stop = "past-target"; break; }
                continue;
            }
            if (recover_mel) {
                av_packet_unref(packet);
                if (pts == target && mel_anchor == AV_NOPTS_VALUE) { stop = "target-unproved"; break; }
                continue;
            }
            if (indexed && (!dvbridge_seek_idr(packet, bc, bp) ||
                            dvbridge_probe_mel_rpu(&mel_parser, stream->codecpar, packet) !=
                                DVBRIDGE_MEL_RPU_RESIDUAL))
                break;
            if (bp->key_frame == 1) base_key = pts;
            if (av_bsf_send_packet(split, packet) < 0) { stop = "layer-split-error"; break; }
            while (av_bsf_receive_packet(split, el) >= 0) {
                ep->output_picture_number = INT_MIN;
                int used = av_parser_parse2(ep,ec,&out,&size,el->data,el->size,pts,el->dts,el->pos);
                if (indexed) {
                    if (used == el->size && size > 0 && dvbridge_seek_idr(el, ec, ep))
                        indexed_anchor = pts;
                    av_packet_unref(el);
                    break;
                }
                bool common = bp->key_frame == 1 && ep->key_frame == 1 &&
                              bp->output_picture_number == ep->output_picture_number;
                bool idr = stream->codecpar->video_delay == 0 && ep->key_frame == 1 &&
                           ep->output_picture_number == 0;
                if (used == el->size && size > 0 && base_key != AV_NOPTS_VALUE && (common || idr))
                    found = base_key;
                av_packet_unref(el);
            }
            av_packet_unref(packet);
            if (indexed) break;
            if ((windows[attempt] == 0 && (found != AV_NOPTS_VALUE || mel_anchor == AV_NOPTS_VALUE)) ||
                (pts == target && mel_anchor == AV_NOPTS_VALUE) ||
                (prefix && found != AV_NOPTS_VALUE)) {
                stop = found == AV_NOPTS_VALUE ? "target-unproved" : "shared-verified";
                break;
            }
        }
cleanup:
        if (mel_probe) {
            const int64_t now = av_gettime_relative();
            if (!strcmp(stop, "limit"))
                stop = now >= window_deadline ? "time-budget" :
                    bytes >= byte_limit ? "byte-budget" : "packet-budget";
            av_log(format, AV_LOG_DEBUG,
                   "DV MEL seek: window=%d retry=%d target=%lld start=%lld result=%lld stop=%s rejection=%s pts=%lld time-base=%d/%d\n",
                   windows[attempt], recover_mel, (long long)target, (long long)start, (long long)found,
                   stop, mel_rejection, (long long)rejected_pts, stream->time_base.num, stream->time_base.den);
        }
        av_hevc_packet_dovi_parser_free(&mel_parser);
        av_packet_free(&packet); av_packet_free(&el);
        av_parser_close(bp); av_parser_close(ep);
        avcodec_free_context(&bc); avcodec_free_context(&ec); av_bsf_free(&split); av_bsf_free(&base);
        if (indexed_anchor != AV_NOPTS_VALUE && indexed)
            av_log(format, AV_LOG_DEBUG, "DV FEL seek: verified paired IDR at indexed timestamp %lld\n",
                   (long long)indexed_anchor);
        if (prefix) {
            prefix_anchor = found;
            prefix_position = found_position;
            found = AV_NOPTS_VALUE;
            found_position = -1;
        }
        if (found != AV_NOPTS_VALUE || av_gettime_relative() >= deadline || bytes >= byte_limit)
            break;
    }
    if (indexed_anchor != AV_NOPTS_VALUE && (found == AV_NOPTS_VALUE || indexed_anchor > found)) {
        found = indexed_anchor;
        found_position = -1;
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
