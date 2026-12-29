/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Split and hardware-decode the enhancement layer; pair surfaces by exact presentation time. */
#include "dvbridge_fel.h"
#include "dvbridge_hevc_packet.h"
#include "dvbridge_mel_packet.h"
#include <libavcodec/bsf.h>
#include <libavutil/common.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#define QUEUE_MAX 32
#define MEL_PACKET_MAX (2 * QUEUE_MAX)
#define PACKET_BYTES_MAX (64u * 1024u * 1024u)
#define MAP_MAX (QUEUE_MAX * 2)

enum unpaired_mel { MEL_UNVERIFIED, MEL_VERIFIED, MEL_REQUIRES_EL };

/* Independently coded layers can have different decode
 * order and IDR boundaries. Use FFmpeg's HEVC parser rather than assigning
 * the BL packet timestamp blindly to the encapsulated EL access unit. */
struct picture_order {
    AVCodecParserContext *parser;
    AVCodecContext *context;
    int64_t offset, maximum, contiguous;
    uint64_t pending;
    bool seen, prefix_proven;
};

static int vcl_type(const AVPacket *packet, const AVCodecContext *parameters)
{
    return picture_nal_type(packet, parameters, NULL);
}

static bool picture_identity(struct picture_order *order, const AVPacket *packet, int64_t *identity)
{
    uint8_t *output;
    int output_size;
    order->parser->output_picture_number = INT_MIN;
    int used = av_parser_parse2(order->parser, order->context, &output, &output_size,
                               packet->data, packet->size, packet->pts, packet->dts, packet->pos);
    int poc = order->parser->output_picture_number;
    if (used != packet->size || output_size <= 0 || poc == INT_MIN)
        return false;
    if (order->seen && poc == 0 && order->parser->key_frame == 1) {
        if (order->maximum == INT64_MAX)
            return false;
        order->offset = order->maximum + 1;
    }
    if (poc > 0 && order->offset > INT64_MAX - poc)
        return false;
    *identity = order->offset + poc;
    if (!order->seen || *identity > order->maximum)
        order->maximum = *identity;
    order->seen = true;
    return true;
}

/* Track a complete packed prefix from a shared IDR. A bounded reorder
 * window detects holes and duplicates without requiring equal decode order. */
static void track_picture(struct picture_order *order, int64_t identity)
{
    if (!order->prefix_proven)
        return;
    const uint64_t distance = (uint64_t)identity - (uint64_t)order->contiguous;
    if (identity <= order->contiguous || distance > 64) {
        order->prefix_proven = false;
        return;
    }
    const uint64_t bit = UINT64_C(1) << (distance - 1);
    if (order->pending & bit) {
        order->prefix_proven = false;
        return;
    }
    order->pending |= bit;
    while (order->pending & 1) {
        ++order->contiguous;
        order->pending >>= 1;
    }
}

static bool complete_paired_prefix(const struct picture_order *base,
                                   const struct picture_order *enhancement,
                                   int64_t previous_el_maximum)
{
    /* Both counters start at the same shared IDR. Count distinct BL
     * identities, including ones ahead of its display-order frontier. */
    return base->prefix_proven && enhancement->prefix_proven &&
        !enhancement->pending && enhancement->contiguous == previous_el_maximum &&
        base->contiguous <= enhancement->contiguous &&
        (uint64_t)enhancement->contiguous - (uint64_t)base->contiguous ==
            (uint64_t)av_popcount64(base->pending);
}

enum fel_packet_access { FEL_NONKEY, FEL_KEY, FEL_CONTINUOUS_KEY };

struct fel_packet {
    AVPacket *packet;
    int64_t order;
    enum fel_packet_access access;
};

struct dvbridge_fel {
    AVBSFContext *split;
    AVDOVIPacketParser *mel_parser;
    AVCodecContext *decoder;
    struct fel_packet packets[MEL_PACKET_MAX];
    AVFrame *frames[QUEUE_MAX];
    unsigned num_packets, num_frames;
    size_t packet_bytes;
    bool opened, failed, draining, sent_eof, eof, recovering, harvesting, epoch_uncertain;
    struct picture_order base_order, enhancement_order;
    struct { int64_t order, pts; bool key, presentable; } times[MAP_MAX];
    unsigned num_times;
    bool synchronizing;
    int64_t anchor_pts;
    unsigned preroll_packets;
    int64_t output_order;
    uint64_t source_epoch;
    AVRational source_clock;
    bool source_timed;
    bool source_no_rasl;
    int64_t source_taken;
    bool mel_deferred, el_started;
    enum { PACKED_OK, PACKED_AMBIGUOUS, PACKED_RETIRED } packed_loss;
    enum unpaired_mel unpaired_mel;
};

static bool self_contained_idr(const AVPacket *packet)
{
    unsigned parameter_sets = 0;
    for (int i = 0; i + 4 < packet->size; ++i) {
        if (packet->data[i] || packet->data[i + 1] || packet->data[i + 2] != 1)
            continue;
        int type = (packet->data[i + 3] >> 1) & 63;
        if (type < 32)
            return (type == 19 || type == 20) && parameter_sets == 7;
        if (type <= 34)
            parameter_sets |= 1u << (type - 32);
    }
    return false;
}

/* Keep the newest independently decodable suffix. Future FEL may still need
 * every earlier access unit in its GOP, even when no displayed frame did. */
static void prune_mel_history(struct dvbridge_fel *f)
{
    unsigned keep = 0;
    for (unsigned i = 1; i < f->num_packets; ++i) {
        if (f->packets[i - 1].order > f->source_taken)
            break;
        if (f->packets[i].order <= f->source_taken && f->packets[i].access &&
            self_contained_idr(f->packets[i].packet))
            keep = i;
    }
    if (!keep)
        return;
    for (unsigned i = 0; i < keep; ++i) {
        f->packet_bytes -= f->packets[i].packet->size;
        av_packet_free(&f->packets[i].packet);
    }
    f->num_packets -= keep;
    memmove(f->packets, f->packets + keep, f->num_packets * sizeof(*f->packets));
    f->anchor_pts = f->packets[0].order;
    f->source_no_rasl = true;
}

/* Keep exact discarded EL identities in the existing bounded map, including
 * an EL arriving before its BL. A decoder error without an identity is fatal. */
static bool discard_source(struct dvbridge_fel *f, int64_t source)
{
    if (source == AV_NOPTS_VALUE) return false;
    if (source <= f->source_taken) return true;
    unsigned i=0;
    while (i<f->num_times && f->times[i].order!=source) ++i;
    if (i==f->num_times) {
        if (i==MAP_MAX) return false;
        f->times[i].order=source;
        f->times[i].pts=AV_NOPTS_VALUE;
        f->times[i].key=false;
        ++f->num_times;
    }
    f->times[i].presentable=false;
    return true;
}

static enum AVPixelFormat hardware_format(AVCodecContext *ctx, const enum AVPixelFormat *formats)
{
    bool found = false;
    for (; *formats != AV_PIX_FMT_NONE; ++formats)
        found |= *formats == AV_PIX_FMT_VAAPI;
    if (!found || !ctx->hw_device_ctx)
        return AV_PIX_FMT_NONE;
    AVBufferRef *frames = NULL;
    if (avcodec_get_hw_frames_parameters(ctx, ctx->hw_device_ctx, AV_PIX_FMT_VAAPI, &frames) < 0)
        return AV_PIX_FMT_NONE;
    AVHWFramesContext *hw = (void *)frames->data;
    /* Zero selects FFmpeg's dynamic VAAPI pool; only extend a fixed pool. */
    if (hw->initial_pool_size)
        hw->initial_pool_size += QUEUE_MAX + 4;
    if (av_hwframe_ctx_init(frames) < 0) {
        av_buffer_unref(&frames);
        return AV_PIX_FMT_NONE;
    }
    av_buffer_unref(&ctx->hw_frames_ctx);
    ctx->hw_frames_ctx = frames;
    return AV_PIX_FMT_VAAPI;
}

static void clear_packets(struct dvbridge_fel *f)
{
    for (unsigned i = 0; i < f->num_packets; ++i)
        av_packet_free(&f->packets[i].packet);
    f->num_packets = 0;
    f->packet_bytes = 0;
}

static void clear_queues(struct dvbridge_fel *f)
{
    clear_packets(f);
    for (unsigned i = 0; i < f->num_frames; ++i)
        av_frame_free(&f->frames[i]);
    f->num_frames = 0;
    f->failed = f->draining = f->sent_eof = f->eof = f->recovering = f->harvesting = false;
    f->epoch_uncertain = false;
    f->num_times = 0;
    f->output_order = AV_NOPTS_VALUE;
    f->source_epoch = 0;
    f->source_timed = false;
    f->source_no_rasl = false;
    f->source_taken = AV_NOPTS_VALUE;
    f->mel_deferred = f->el_started = false;
    f->packed_loss = PACKED_OK;
    f->unpaired_mel = MEL_UNVERIFIED;
}

void dvbridge_fel_reset(struct dvbridge_fel *f)
{
    if (!f)
        return;
    av_hevc_packet_dovi_parser_free(&f->mel_parser);
    clear_queues(f);
    f->synchronizing = true;
    f->anchor_pts = AV_NOPTS_VALUE;
    f->preroll_packets = 0;
    struct picture_order *orders[] = {&f->base_order, &f->enhancement_order};
    for (unsigned i = 0; i < 2; ++i) {
        struct picture_order *order = orders[i];
        av_parser_close(order->parser);
        order->parser = av_parser_init(AV_CODEC_ID_HEVC);
        if (order->parser)
            order->parser->flags = PARSER_FLAG_COMPLETE_FRAMES;
        else
            f->failed = true;
        order->offset = order->maximum = 0;
        order->seen = order->prefix_proven = false;
        order->pending = 0;
    }
    if (f->split)
        av_bsf_flush(f->split);
    if (f->opened)
        avcodec_flush_buffers(f->decoder);
}

void dvbridge_fel_destroy(struct dvbridge_fel *f)
{
    if (!f)
        return;
    av_hevc_packet_dovi_parser_free(&f->mel_parser);
    clear_queues(f);
    av_parser_close(f->base_order.parser);
    av_parser_close(f->enhancement_order.parser);
    avcodec_free_context(&f->base_order.context);
    avcodec_free_context(&f->enhancement_order.context);
    avcodec_free_context(&f->decoder);
    av_bsf_free(&f->split);
    free(f);
}

struct dvbridge_fel *dvbridge_fel_create_layers(const AVCodecParameters *p,
                                               const AVCodecParameters *layer, AVRational time_base)
{
    if (!p || p->codec_id != AV_CODEC_ID_HEVC || time_base.num <= 0 || time_base.den <= 0)
        return NULL;
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_HEVC);
    if (!codec)
        return NULL;
    struct dvbridge_fel *f = calloc(1, sizeof(*f));
    if (!f)
        return NULL;
    f->synchronizing = true;
    f->anchor_pts = AV_NOPTS_VALUE;
    f->output_order = AV_NOPTS_VALUE;
    f->source_taken = AV_NOPTS_VALUE;
    if (!layer) {
        if (av_bsf_list_parse_str("dovi_split=mode=el", &f->split) < 0 ||
            avcodec_parameters_copy(f->split->par_in, p) < 0)
            goto fail;
        f->split->time_base_in = time_base;
        if (av_bsf_init(f->split) < 0)
            goto fail;
        layer = f->split->par_out;
    }
    f->decoder = avcodec_alloc_context3(codec);
    if (!f->decoder || avcodec_parameters_to_context(f->decoder, layer) < 0)
        goto fail;
    f->decoder->pkt_timebase = time_base;
    f->decoder->get_format = hardware_format;
    f->decoder->thread_count = 1;
    f->decoder->err_recognition |= AV_EF_EXPLODE;
    struct picture_order *orders[] = {&f->base_order, &f->enhancement_order};
    const AVCodecParameters *parameters[] = {p, layer};
    for (unsigned i = 0; i < 2; ++i) {
        orders[i]->parser = av_parser_init(AV_CODEC_ID_HEVC);
        orders[i]->context = avcodec_alloc_context3(NULL);
        if (!orders[i]->parser || !orders[i]->context ||
            avcodec_parameters_to_context(orders[i]->context, parameters[i]) < 0)
            goto fail;
        orders[i]->parser->flags = PARSER_FLAG_COMPLETE_FRAMES;
    }
    return f;
fail:
    dvbridge_fel_destroy(f);
    return NULL;
}

struct dvbridge_fel *dvbridge_fel_create(const AVCodecParameters *p, AVRational time_base)
{
    return dvbridge_fel_create_layers(p, NULL, time_base);
}

/* Continuous recovery preserves parser history and ready exact pairs. */
static void recover(struct dvbridge_fel *f)
{
    if (!f->recovering)
        av_log(f->decoder, AV_LOG_WARNING,
               "FEL decode: damaged enhancement data; waiting for a shared random-access picture\n");
    f->recovering = true;
    f->base_order.prefix_proven = f->enhancement_order.prefix_proven = false;
    f->anchor_pts = AV_NOPTS_VALUE;
    f->harvesting = true;
    f->sent_eof = false;
    f->eof = false;
}

static bool receive_frames(struct dvbridge_fel *f)
{
    while (f->num_frames < QUEUE_MAX) {
        AVFrame *frame = av_frame_alloc();
        if (!frame)
            return false;
        int result = avcodec_receive_frame(f->decoder, frame);
        if (result < 0) {
            av_frame_free(&frame);
            if (result == AVERROR_INVALIDDATA && !f->harvesting) {
                if (f->source_timed) return false; // No exact identity to discard.
                recover(f);
                return !f->failed;
            }
            if (result == AVERROR_EOF)
                f->eof = true;
            return result == AVERROR(EAGAIN) || result == AVERROR_EOF;
        }
        if ((frame->flags & AV_FRAME_FLAG_CORRUPT) || (f->source_timed && frame->decode_error_flags)) {
            const bool identified = !f->source_timed || discard_source(f, frame->pts);
            av_frame_free(&frame);
            if (!identified) return false;
            if (f->harvesting)
                continue;
            recover(f);
            return !f->failed;
        }
        /* The private decoder timestamp is the stable HEVC identity. Restore
         * the exact original BL time only after native POC reordering. */
        if (!f->source_timed && frame->pts == AV_NOPTS_VALUE)
            frame->pts = frame->best_effort_timestamp;
        if (frame->format != AV_PIX_FMT_VAAPI || frame->pts == AV_NOPTS_VALUE) {
            av_frame_free(&frame);
            return false;
        }
        unsigned match = 0;
        if (!f->source_timed)
            while (match < f->num_times && f->times[match].order != frame->pts)
                ++match;
        if ((!f->source_timed && match == f->num_times) ||
            (f->output_order != AV_NOPTS_VALUE && frame->pts <= f->output_order)) {
            av_frame_free(&frame);
            return false;
        }
        f->output_order = frame->pts;
        if (!f->source_timed) {
            frame->pts = f->times[match].pts;
            frame->best_effort_timestamp = frame->pts;
            --f->num_times;
            memmove(f->times + match, f->times + match + 1,
                    (f->num_times - match) * sizeof(*f->times));
        }
        for (unsigned i = 0; i < f->num_frames; ++i) {
            if (f->frames[i]->pts == frame->pts) {
                av_frame_free(&frame);
                return false;
            }
        }
        f->frames[f->num_frames++] = frame;
    }
    return true;
}

/* Preserve native DPB output through EAGAIN and a full ready array. Recovery
 * flushes only after decoder EOF, never merely after the queue has filled. */
static bool harvest(struct dvbridge_fel *f)
{
    while (f->harvesting && f->num_frames < QUEUE_MAX) {
        if (!f->sent_eof) {
            int result = avcodec_send_packet(f->decoder, NULL);
            if (result == AVERROR(EAGAIN)) {
                unsigned before = f->num_frames;
                if (!receive_frames(f) || f->num_frames == before)
                    return false; /* Native send/receive must make progress. */
                continue;
            }
            if (result < 0 && result != AVERROR_EOF)
                return false;
            f->sent_eof = true;
        }
        if (!receive_frames(f))
            return false;
        if (f->eof) {
            avcodec_flush_buffers(f->decoder);
            f->harvesting = f->sent_eof = f->eof = false;
        } else if (f->num_frames < QUEUE_MAX)
            return false; /* Accepted drain must end in EOF, not EAGAIN. */
    }
    return true;
}

/* Binding a display also happens for verified MEL with no usable EL.
 * Open the native decoder only once a parsed enhancement AU is queued. */
static bool open_queued_enhancement(struct dvbridge_fel *f)
{
    if (f->opened || !f->num_packets || !f->decoder->hw_device_ctx)
        return true;
    if (avcodec_open2(f->decoder, f->decoder->codec, NULL) < 0) {
        f->failed = true;
        return false;
    }
    f->opened = true;
    return true;
}

static bool pump_until(struct dvbridge_fel *f, int64_t target)
{
    if (f->failed || !open_queued_enhancement(f))
        return false;
    if (!f->opened)
        return true;
    if (f->packed_loss)
        goto lost;
    if (!receive_frames(f))
        goto fail;
    if (!harvest(f))
        goto fail;
    if (f->harvesting)
        return true;
    while (f->num_packets && f->num_frames < QUEUE_MAX) {
        /* A fresh BL decoder may have queued several future AUs. Returning the
         * exact EL now avoids blocking VA surface export on their submission. */
        if (target != AV_NOPTS_VALUE && !f->draining && !f->recovering) {
            for (unsigned i = 0; i < f->num_frames; ++i)
                if (f->frames[i]->pts == target)
                    return true;
        }
        AVPacket *packet = f->packets[0].packet;
        unsigned match = 0;
        while (match < f->num_times && f->times[match].order != f->packets[0].order)
            ++match;
        /* With reordered BL, an EL epoch starting on a nonkey BL is ambiguous:
         * a lost terminal EL AU can make its max+1 counter one picture early.
         * A continuous CRA or a proven complete prefix before an independent
         * IDR does not have this ambiguity.
         * Never decode an ambiguous IDR into a previous BL's exact-time slot. */
        if (!f->source_timed && f->packets[0].access == FEL_KEY && match < f->num_times &&
            !f->times[match].key && f->base_order.context->has_b_frames > 0) {
            av_log(f->decoder, AV_LOG_WARNING,
                   "FEL decode: ambiguous enhancement epoch at picture %lld (EL NAL type %d); residual identity unavailable\n",
                   (long long)f->packets[0].order, vcl_type(packet, f->enhancement_order.context));
            f->packed_loss = PACKED_AMBIGUOUS;
        } else if (!f->source_timed && !f->recovering && !f->synchronizing &&
                   !f->epoch_uncertain && f->anchor_pts != AV_NOPTS_VALUE &&
                   match == f->num_times && f->output_order != AV_NOPTS_VALUE &&
                   f->packets[0].order <= f->output_order) {
            /* Only decoded output proves this identity can no longer be paired.
             * Packet order alone cannot distinguish a duplicate from reordering. */
            av_log(f->decoder, AV_LOG_WARNING,
                   "FEL decode: retired enhancement picture %lld after output %lld\n",
                   (long long)f->packets[0].order, (long long)f->output_order);
            f->packed_loss = PACKED_RETIRED;
        }
        if (f->packed_loss) {
            /* Packed POC counters cannot re-establish absolute EL identity.
             * Drain only the previously admitted pictures until a seek resets it. */
            clear_packets(f);
            av_bsf_flush(f->split);
            f->harvesting = true;
            f->sent_eof = f->eof = false;
            goto lost;
        }
        const int type=f->source_timed ? vcl_type(packet, f->enhancement_order.context) : -1;
        if (f->recovering || (f->source_timed && f->source_no_rasl && (type==8 || type==9))) {
            if (!f->source_timed && f->packets[0].access && match == f->num_times && !f->draining)
                break; /* Independent EL IDR can precede the matching BL key. */
            if (!f->packets[0].access || (!f->source_timed &&
                (match == f->num_times || !f->times[match].key))) {
                if (f->source_timed) {
                    if (!discard_source(f, f->packets[0].order)) goto fail;
                } else if (match < f->num_times) {
                        --f->num_times;
                        memmove(f->times + match, f->times + match + 1,
                                (f->num_times - match) * sizeof(*f->times));
                }
                f->packet_bytes -= packet->size;
                av_packet_free(&packet);
                --f->num_packets;
                memmove(f->packets, f->packets + 1, f->num_packets * sizeof(*f->packets));
                continue;
            }
            f->anchor_pts = f->source_timed ? f->packets[0].order : f->times[match].pts;
            int64_t anchor_order = f->source_timed ? f->packets[0].order : f->times[match].order;
            for (unsigned i = 0; i < f->num_times;) {
                if (f->source_timed || f->times[i].order >= anchor_order) {
                    ++i;
                    continue;
                }
                --f->num_times;
                memmove(f->times + i, f->times + i + 1,
                        (f->num_times - i) * sizeof(*f->times));
            }
            match = 0;
            while (!f->source_timed && f->times[match].order != anchor_order)
                ++match;
            f->recovering = false;
            if (f->source_timed) f->source_no_rasl=true;
            av_log(f->decoder, AV_LOG_INFO,
                   "FEL decode: resumed exact pairing at picture %lld, source PTS %lld\n",
                   (long long)anchor_order, (long long)f->anchor_pts);
        }
        if (!f->source_timed && match == f->num_times) {
            if (!f->draining)
                break; /* A reference EL picture can precede its corresponding BL. */
            /* Drain closes this input epoch (submit rejects further BL). A cut
             * may retain an EL-only suffix; no queued dependent BL may need it.
             * Internal holes still fail, and native EOF releases the valid DPB. */
            if (!f->base_order.seen) goto fail;
            for (unsigned i=0;i<f->num_packets;++i)
                if (f->packets[i].order <= f->base_order.maximum) goto fail;
            av_log(f->decoder, AV_LOG_DEBUG,
                   "FEL decode: retiring %u terminal EL units beyond BL %lld\n",
                   f->num_packets, (long long)f->base_order.maximum);
            for (unsigned i=0;i<f->num_packets;++i) av_packet_free(&f->packets[i].packet);
            f->num_packets=0;
            f->packet_bytes=0;
            break;
        }
        packet->pts = f->packets[0].order;
        packet->dts = AV_NOPTS_VALUE;
        f->el_started = true;
        int result = avcodec_send_packet(f->decoder, packet);
        if (result == AVERROR(EAGAIN))
            break;
        if (result < 0 && result != AVERROR_INVALIDDATA)
            goto fail;
        if (result==0 && f->source_timed && type>=0 && type<16 && type!=6 && type!=7 &&
            type!=8 && type!=9)
            f->source_no_rasl=false;
        if (result == AVERROR_INVALIDDATA && f->source_timed &&
            !discard_source(f, f->packets[0].order))
            goto fail;
        f->packet_bytes -= packet->size;
        av_packet_free(&packet);
        --f->num_packets;
        memmove(f->packets, f->packets + 1, f->num_packets * sizeof(*f->packets));
        if (result == AVERROR_INVALIDDATA) {
            recover(f);
            if (!harvest(f))
                goto fail;
            if (f->harvesting)
                return true;
            continue;
        }
        if (!receive_frames(f))
            goto fail;
        if (!harvest(f))
            goto fail;
        if (f->harvesting)
            return true;
    }
    if (f->draining && !f->num_packets && !f->sent_eof && f->num_frames < QUEUE_MAX) {
        int result = avcodec_send_packet(f->decoder, NULL);
        if (result != AVERROR(EAGAIN)) {
            if (result < 0 && result != AVERROR_EOF)
                goto fail;
            f->sent_eof = true;
        }
        if (!receive_frames(f))
            goto fail;
    }
    return true;
lost:
    if (!harvest(f))
        goto fail;
    if (!f->harvesting && f->draining)
        f->eof = true;
    return true;
fail:
    f->failed = true;
    return false;
}

static bool pump(struct dvbridge_fel *f)
{
    return pump_until(f, AV_NOPTS_VALUE);
}

bool dvbridge_fel_device(struct dvbridge_fel *f, AVBufferRef *device)
{
    if (!f || f->failed || !device || ((AVHWDeviceContext *)device->data)->type != AV_HWDEVICE_TYPE_VAAPI)
        return false;
    if (f->decoder->hw_device_ctx) {
        const AVHWDeviceContext *bound = (void *)f->decoder->hw_device_ctx->data;
        const AVHWDeviceContext *current = (void *)device->data;
        const AVVAAPIDeviceContext *a = bound->hwctx, *b = current->hwctx;
        /* BL decoder renewal can replace the wrapper without changing the VA display. */
        if (!a || !b || !a->display || a->display != b->display)
            return false;
    } else {
        f->decoder->hw_device_ctx = av_buffer_ref(device);
        if (!f->decoder->hw_device_ctx) {
            f->failed = true;
            return false;
        }
    }
    return open_queued_enhancement(f);
}


static bool remember_base(struct dvbridge_fel *f, int64_t identity, int64_t pts,
                          bool presentable)
{
    unsigned match = f->num_times;
    for (unsigned i = 0; i < f->num_times; ++i) {
        if (f->source_timed && f->times[i].pts == pts)
            return false;
        if (f->times[i].order != identity)
            continue;
        if (!f->source_timed || f->times[i].pts != AV_NOPTS_VALUE)
            return false;
        match = i;
    }
    if (match == f->num_times) {
        if (f->num_times == MAP_MAX)
            return false;
        ++f->num_times;
        f->times[match].presentable = true;
    }
    f->times[match].order = identity;
    f->times[match].key = f->base_order.parser->key_frame == 1;
    f->times[match].presentable &= presentable;
    f->times[match].pts = pts;
    return true;
}

bool dvbridge_fel_submit_layers(struct dvbridge_fel *f, const AVPacket *enhancement,
                               const struct dvbridge_fel_source *source)
{
    if (!f || f->split || !source || f->failed || f->draining)
        return false;
    if ((source->base_pts == AV_NOPTS_VALUE && source->enhancement_pts == AV_NOPTS_VALUE) ||
        (!!enhancement != (source->enhancement_pts != AV_NOPTS_VALUE)) ||
        source->time_base.num <= 0 || source->time_base.den <= 0 || !source->epoch ||
        (!f->source_timed && f->base_order.seen) ||
        (source->base_pts != AV_NOPTS_VALUE && source->base_pts <= f->source_taken) ||
        (f->source_epoch && (source->epoch != f->source_epoch ||
                            av_cmp_q(source->time_base, f->source_clock))))
        goto fail;
    f->source_timed = true;
    f->source_epoch = source->epoch;
    f->source_clock = source->time_base;
    f->decoder->pkt_timebase = source->time_base;
    if (source->base_pts != AV_NOPTS_VALUE &&
        !remember_base(f, source->base_pts, source->base_pts, source->presentable))
        goto fail;
    if (!enhancement)
        return true;

    const unsigned limit = f->mel_deferred ? MEL_PACKET_MAX : QUEUE_MAX;
    if ((f->mel_deferred || f->el_started) &&
        (f->num_packets >= limit || (size_t)enhancement->size > PACKET_BYTES_MAX - f->packet_bytes) &&
        !pump(f))
        goto fail;
    int64_t picture;
    if (f->num_packets >= limit || enhancement->size <= 0 ||
        (size_t)enhancement->size > PACKET_BYTES_MAX - f->packet_bytes ||
        !picture_identity(&f->enhancement_order, enhancement, &picture))
        goto fail;
    const bool key = f->enhancement_order.parser->key_frame == 1;
    if (f->synchronizing) {
        if (!key) {
            if (!discard_source(f, source->enhancement_pts) || ++f->preroll_packets > 1024)
                goto fail;
            return true;
        }
        f->anchor_pts = source->enhancement_pts;
        f->source_no_rasl = true;
        f->synchronizing = false;
    }
    AVPacket *copy = av_packet_clone(enhancement);
    if (!copy)
        goto fail;
    f->packet_bytes += copy->size;
    f->packets[f->num_packets++] = (struct fel_packet){
        .packet = copy, .order = source->enhancement_pts, .access = key ? FEL_KEY : FEL_NONKEY,
    };
    return true;
fail:
    f->failed = true;
    return false;
}

static bool reject_packed(struct dvbridge_fel *f, const AVPacket *packet,
                          const char *reason, int error)
{
    f->failed = true;
    av_log(f->decoder, AV_LOG_ERROR,
           "FEL decode: packed rejection reason=%s pts=%lld error=%d "
           "bl_max=%lld el_max=%lld pending=%u packets=%u frames=%u sync=%d uncertain=%d\n",
           reason, (long long)packet->pts, error,
           (long long)(f->base_order.seen ? f->base_order.maximum : AV_NOPTS_VALUE),
           (long long)(f->enhancement_order.seen ? f->enhancement_order.maximum : AV_NOPTS_VALUE),
           f->num_times, f->num_packets, f->num_frames, f->synchronizing, f->epoch_uncertain);
    return false;
}

bool dvbridge_fel_submit(struct dvbridge_fel *f, const AVPacket *packet)
{
    int64_t base_identity;
    if (!f || !f->split || !packet || f->failed || f->draining || f->source_timed ||
        packet->size <= 0 || packet->pts == AV_NOPTS_VALUE)
        return false;
    const int64_t previous_base_maximum = f->base_order.maximum;
    if (!picture_identity(&f->base_order, packet, &base_identity))
        return reject_packed(f, packet, "bl-identity", 0);
    if (!remember_base(f, base_identity, packet->pts, true))
        return reject_packed(f, packet, "bl-map", 0);
    if (f->packed_loss)
        return true;
    const bool mel = f->synchronizing &&
        dvbridge_packet_no_residual(&f->mel_parser, f->split->par_in, packet);
    AVPacket *copy = av_packet_clone(packet);
    if (!copy)
        return reject_packed(f, packet, "clone", AVERROR(ENOMEM));
    int result = av_bsf_send_packet(f->split, copy);
    av_packet_free(&copy);
    if (result < 0)
        return reject_packed(f, packet, "split-send", result);
    bool received_enhancement = false;
    while (true) {
        copy = av_packet_alloc();
        if (!copy)
            return reject_packed(f, packet, "alloc", AVERROR(ENOMEM));
        result = av_bsf_receive_packet(f->split, copy);
        if (result < 0) {
            av_packet_free(&copy);
            if (result != AVERROR(EAGAIN))
                return reject_packed(f, packet, "split-receive", result);
            if (!received_enhancement) {
                f->epoch_uncertain = true;
                f->base_order.prefix_proven = f->enhancement_order.prefix_proven = false;
            }
            if (f->synchronizing) {
                f->num_times = 0;
                if (++f->preroll_packets > 1024) {
                    av_log(f->decoder, AV_LOG_ERROR,
                           "FEL decode: no usable enhancement anchor after %u preroll packets (EL received: %s)\n",
                           f->preroll_packets, f->enhancement_order.seen ? "yes" : "no");
                    f->failed = true;
                    return false;
                }
            }
            return true;
        }
        if (received_enhancement) {
            av_packet_free(&copy);
            return reject_packed(f, packet, "duplicate-el", 0);
        }
        if ((f->num_packets >= QUEUE_MAX || (size_t)copy->size > PACKET_BYTES_MAX - f->packet_bytes) &&
            !pump(f)) {
            av_packet_free(&copy);
            return reject_packed(f, packet, "pump", 0);
        }
        if (f->packed_loss) {
            av_packet_free(&copy);
            return true;
        }
        const int64_t previous_maximum = f->enhancement_order.maximum;
        if (f->num_packets >= QUEUE_MAX || copy->size <= 0 ||
            (size_t)copy->size > PACKET_BYTES_MAX - f->packet_bytes) {
            av_packet_free(&copy);
            return reject_packed(f, packet, "el-queue", 0);
        }
        if (!picture_identity(&f->enhancement_order, copy, &f->packets[f->num_packets].order)) {
            av_packet_free(&copy);
            // An unanchored MEL picture has no residual to reconstruct. Do
            // not certify an EL identity from this failure or skip a FEL AU.
            if (!f->synchronizing || !mel)
                return reject_packed(f, packet, "el-identity", 0);
            f->epoch_uncertain = true;
            f->base_order.prefix_proven = f->enhancement_order.prefix_proven = false;
            continue;
        }
        received_enhancement = true;
        /* Reordered layers cannot corroborate an epoch with independent
         * max+1 counters. A common key AU proves the new offset even if an
         * entire enhancement GOP was absent. Never bind it to a stale BL key. */
        const AVCodecParserContext *bp = f->base_order.parser;
        const AVCodecParserContext *ep = f->enhancement_order.parser;
        bool common_key = bp->key_frame == 1 && ep->key_frame == 1 &&
                          bp->output_picture_number == ep->output_picture_number;
        bool el_idr = ep->key_frame == 1 && ep->output_picture_number == 0 &&
                      f->base_order.context->has_b_frames == 0;
        /* Complete AU input preserves the earlier independent-key counter
         * proof. A real missing EL AU invalidates it until a verified anchor. */
        if (ep->key_frame == 1 && f->epoch_uncertain && !common_key && !el_idr) {
            av_log(f->decoder, AV_LOG_WARNING,
                   "FEL decode: missing enhancement AU makes this key ambiguous; waiting for a shared key\n");
            av_packet_free(&copy);
            recover(f);
            continue;
        }
        unsigned bl_pictures, el_pictures;
        const int el_type = picture_nal_type(copy, f->enhancement_order.context, &el_pictures);
        const int bl_type = picture_nal_type(packet, f->base_order.context, &bl_pictures);
        const bool single_pair = bl_type >= 0 && el_type >= 0 && bl_pictures == 1 && el_pictures == 1;
        const bool el_starts_idr = el_type == 19 || el_type == 20;
        const bool bl_starts_idr = bl_type == 19 || bl_type == 20;
        const bool independent_idr = !common_key && el_starts_idr && single_pair &&
            ep->output_picture_number == 0 && !f->epoch_uncertain &&
            complete_paired_prefix(&f->base_order, &f->enhancement_order, previous_maximum);
        if (common_key || el_idr) {
            if (f->epoch_uncertain || f->packets[f->num_packets].order != base_identity)
                f->base_order.prefix_proven = f->enhancement_order.prefix_proven = false;
            if (f->packets[f->num_packets].order != base_identity)
                av_log(f->decoder, AV_LOG_WARNING,
                       "FEL decode: verified key reanchors enhancement picture %lld to base %lld\n",
                       (long long)f->packets[f->num_packets].order, (long long)base_identity);
            f->enhancement_order.offset = base_identity - ep->output_picture_number;
            f->enhancement_order.maximum = base_identity;
            f->packets[f->num_packets].order = base_identity;
            f->epoch_uncertain = false;
        }
        if (f->synchronizing) {
            /* A non-reordered BL gives the IDR packet an unambiguous display
             * time. Never use this shortcut for a BL with reordered pictures. */
            if (!common_key && !el_idr) {
                av_packet_free(&copy);
                continue;
            }
            f->anchor_pts = packet->pts;
            f->synchronizing = false;
            av_hevc_packet_dovi_parser_free(&f->mel_parser);
        }
        if (single_pair && common_key && el_starts_idr && bl_starts_idr) {
            f->base_order.contiguous = f->enhancement_order.contiguous = base_identity;
            f->base_order.pending = f->enhancement_order.pending = 0;
            f->base_order.prefix_proven = f->enhancement_order.prefix_proven = true;
        } else {
            /* A closed IDR cannot supply a hole in the preceding GOP later. */
            if (!single_pair)
                f->base_order.prefix_proven = f->enhancement_order.prefix_proven = false;
            if (bl_starts_idr && f->base_order.contiguous != previous_base_maximum)
                f->base_order.prefix_proven = false;
            if (el_starts_idr && f->enhancement_order.contiguous != previous_maximum)
                f->enhancement_order.prefix_proven = false;
            track_picture(&f->base_order, base_identity);
            track_picture(&f->enhancement_order, f->packets[f->num_packets].order);
        }
        f->packets[f->num_packets].access = ep->key_frame == 1 ? FEL_KEY : FEL_NONKEY;
        if (independent_idr && f->base_order.prefix_proven && f->enhancement_order.prefix_proven)
            f->packets[f->num_packets].access = FEL_CONTINUOUS_KEY;
        /* Unlike IDR, CRA carries its POC. Accept the immediate successor of
         * the established EL sequence; the BL timestamp still comes from
         * the picture-order map, independently of this packet's decode order. */
        if (ep->key_frame == 1 && !common_key && ep->output_picture_number > 0 &&
            previous_maximum < INT64_MAX && f->packets[f->num_packets].order == previous_maximum + 1 &&
            el_type == 21 /* CRA_NUT */)
            f->packets[f->num_packets].access = FEL_CONTINUOUS_KEY;
        f->packet_bytes += copy->size;
        f->packets[f->num_packets++].packet = copy;
    }
}

bool dvbridge_fel_drain(struct dvbridge_fel *f, const char **reason)
{
    if (reason)
        *reason = NULL;
    if (!f)
        return false;
    if (f->synchronizing) {
        if (!f->failed && f->unpaired_mel == MEL_VERIFIED &&
            (!f->source_timed || !f->enhancement_order.seen)) {
            f->draining = f->eof = true;
            return true;
        }
        if (reason && !f->failed && f->base_order.seen && !f->enhancement_order.seen)
            *reason = "no enhancement video received before drain";
        f->failed = true;
        return false; /* EOF cannot supply the missing random-access picture. */
    }
    f->draining = true;
    // A later base picture can still request its residual during drain.
    if (f->mel_deferred && !f->el_started)
        return true;
    return pump(f);
}

static int take_ready(struct dvbridge_fel *f, int64_t pts, AVFrame **frame)
{
    for (unsigned i = 0; i < f->num_frames;) {
        AVFrame *candidate = f->frames[i];
        if (candidate->pts > pts) {
            ++i;
            continue;
        }
        --f->num_frames;
        memmove(f->frames + i, f->frames + i + 1,
                (f->num_frames - i) * sizeof(*f->frames));
        if (candidate->pts == pts) {
            *frame = candidate;
            return 1;
        }
        av_frame_free(&candidate);
    }
    return 0;
}

static int take_source(struct dvbridge_fel *f, int64_t pts, AVFrame **frame, bool no_residual)
{
    unsigned match = 0;
    while (match < f->num_times && f->times[match].pts != pts) ++match;
    if (match == f->num_times) return -1;
    const int64_t source = f->times[match].order;
    const bool presentable = f->times[match].presentable;
    for (unsigned i = 0; i < f->num_times;) {
        if (f->times[i].order >= source) {++i;continue;}
        --f->num_times;
        memmove(f->times+i, f->times+i+1, (f->num_times-i)*sizeof(*f->times));
    }
    bool metadata_only = false;
    if (presentable && f->synchronizing && !f->enhancement_order.seen && !f->failed) {
        if (no_residual && f->unpaired_mel != MEL_REQUIRES_EL) {
            f->unpaired_mel = MEL_VERIFIED;
            metadata_only = true;
        } else if (!no_residual) {
            f->unpaired_mel = MEL_REQUIRES_EL;
        }
    }
    if (no_residual && presentable && !f->failed && !f->el_started && !f->synchronizing &&
        source >= f->anchor_pts) {
        /* The current BL RPU proves that there is no residual. Keep every
         * compressed EL still needed by a later FEL picture in this GOP. */
        metadata_only = true;
        for (unsigned i = 0; i < f->num_packets; ++i)
            if (f->packets[i].order == source) {
                const int type = vcl_type(f->packets[i].packet, f->enhancement_order.context);
                metadata_only = !f->source_no_rasl || (type != 8 && type != 9);
                break;
            }
    }
    if (presentable && !metadata_only && !f->failed)
        pump_until(f, no_residual || f->mel_deferred ? AV_NOPTS_VALUE : source);
    int result = 0;
    if (!presentable)
        result = 2;
    else if (metadata_only) {
        f->mel_deferred = true;
        result = 3;
    }
    else if (take_ready(f, source, frame)) {
        (*frame)->pts = (*frame)->best_effort_timestamp = pts;
        result = 1;
    } else if (no_residual && f->el_started && !f->failed && !f->synchronizing &&
               f->anchor_pts != AV_NOPTS_VALUE && source >= f->anchor_pts) {
        /* Pump the enhancement decoder even when this particular BL needs
         * no residual, so the next FEL picture still has its references. */
        result = 3;
    } else if (f->failed || (f->eof && !f->recovering) ||
               (f->output_order != AV_NOPTS_VALUE && source < f->output_order))
    {
        result = !f->failed && f->anchor_pts != AV_NOPTS_VALUE && source < f->anchor_pts ? 2 : -1;
        av_log(f->decoder,result < 0 ? AV_LOG_ERROR : AV_LOG_DEBUG,
               "FEL source: absent source=%lld output=%lld anchor=%lld failed=%d eof=%d\n",
               (long long)source,(long long)f->output_order,(long long)f->anchor_pts,f->failed,f->eof);
    }
    if (result > 0) {
        f->source_taken = source;
        if (metadata_only)
            prune_mel_history(f);
        for (unsigned i = 0; i < f->num_times; ++i) if (f->times[i].order == source) {
            --f->num_times;
            memmove(f->times+i, f->times+i+1, (f->num_times-i)*sizeof(*f->times));
            break;
        }
    }
    return result;
}

static int take_lost(struct dvbridge_fel *f, int64_t pts, AVFrame **frame, bool no_residual)
{
    bool ok = pump(f);
    if (take_ready(f, pts, frame))
        return 1;
    if (!ok)
        return -1;
    if (f->anchor_pts != AV_NOPTS_VALUE && pts < f->anchor_pts)
        return 2;
    unsigned match = 0;
    while (match < f->num_times && f->times[match].pts != pts)
        ++match;
    if (match != f->num_times && f->harvesting && (f->output_order == AV_NOPTS_VALUE ||
        f->times[match].order >= f->output_order))
        return 0;
    if (!no_residual || match == f->num_times || !f->times[match].presentable) {
        f->failed = true;
        if (f->packed_loss == PACKED_RETIRED && match != f->num_times &&
            f->times[match].presentable && !no_residual)
            return DVBRIDGE_FEL_RETIRED;
        return -1;
    }
    /* Retire only BL identities that cannot still produce an exact EL. */
    for (unsigned i = 0; i < f->num_times;) {
        if (f->times[i].pts > pts || (f->harvesting && f->times[i].order >= f->output_order)) {
            ++i;
            continue;
        }
        --f->num_times;
        memmove(f->times + i, f->times + i + 1, (f->num_times - i) * sizeof(*f->times));
    }
    return 3;
}

static int take_packed(struct dvbridge_fel *f, int64_t pts, AVFrame **frame, bool no_residual)
{
    /* Return available work before submitting future enhancement pictures. */
    if (take_ready(f, pts, frame))
        return 1;
    if (f->failed)
        return -1;
    if (f->packed_loss)
        return take_lost(f, pts, frame, no_residual);
    if (f->eof && f->recovering)
        return -1;
    if (f->synchronizing && !no_residual)
        f->unpaired_mel = MEL_REQUIRES_EL;
    if (f->synchronizing || (f->anchor_pts != AV_NOPTS_VALUE && pts < f->anchor_pts))
        return 2; /* Preroll before a recoverable EL picture, not a substitute. */
    bool ok = pump(f);
    if (take_ready(f, pts, frame))
        return 1;
    if (!ok)
        return -1;
    if (f->packed_loss)
        return take_lost(f, pts, frame, no_residual);
    if (f->eof && f->recovering)
        return -1;
    if ((f->recovering && !f->harvesting) ||
        (f->anchor_pts != AV_NOPTS_VALUE && pts < f->anchor_pts)) {
        /* Retain possible independent common-key anchors, not discarded BL
         * nonkeys whose EL cannot be used during this recovery interval. */
        for (unsigned i = 0; i < f->num_times; ++i) {
            if (f->times[i].pts == pts && !f->times[i].key) {
                --f->num_times;
                memmove(f->times + i, f->times + i + 1,
                        (f->num_times - i) * sizeof(*f->times));
                break;
            }
        }
        return 2;
    }
    /* Native HEVC outputs in POC order. An absent identity behind that frontier
     * cannot become a later valid picture; a future *packet* proves nothing. */
    for (unsigned i = 0; i < f->num_times; ++i) {
        if (f->times[i].pts == pts && f->times[i].order < f->output_order) {
            av_log(f->decoder, AV_LOG_WARNING,
                   "FEL decode: absent enhancement picture %lld at source PTS %lld; no replacement\n",
                   (long long)f->times[i].order, (long long)pts);
            --f->num_times;
            memmove(f->times + i, f->times + i + 1,
                    (f->num_times - i) * sizeof(*f->times));
            return 2;
        }
    }
    /* Future packets alone cannot prove a missing picture or justify substitution. */
    return f->eof || f->num_frames == QUEUE_MAX ? -1 : 0;
}

int dvbridge_fel_take(struct dvbridge_fel *f, int64_t pts, AVFrame **frame)
{
    if (!f || !frame || *frame || pts == AV_NOPTS_VALUE)
        return -1;
    return f->source_timed ? take_source(f, pts, frame, false) : take_packed(f, pts, frame, false);
}

int dvbridge_fel_take_mel(struct dvbridge_fel *f, int64_t pts, AVFrame **frame,
                         const void *data, size_t size)
{
    if (!f || !frame || *frame || pts == AV_NOPTS_VALUE ||
        !dvbridge_metadata_bounds(data, size))
        return dvbridge_fel_take(f, pts, frame);
    const AVDOVIMetadata *metadata = data;
    const AVDOVIRpuDataHeader *header = av_dovi_get_header(metadata);
    const bool no_residual = header->disable_residual_flag == 1 || dvbridge_dv_is_mel(metadata);
    if (f->source_timed)
        return take_source(f, pts, frame, no_residual);
    if (no_residual && !f->failed && !f->draining &&
        (f->synchronizing || (f->anchor_pts != AV_NOPTS_VALUE && pts < f->anchor_pts)) &&
        f->base_order.seen && f->unpaired_mel != MEL_REQUIRES_EL) {
        /* Own RPU proves this decoded BL needs no EL. Retire only its
         * identity, without certifying any unsynchronised enhancement AU. */
        for (unsigned i = 0; i < f->num_times; ++i) {
            if (f->times[i].pts != pts) continue;
            --f->num_times;
            memmove(f->times + i, f->times + i + 1,
                    (f->num_times - i) * sizeof(*f->times));
            break;
        }
        f->preroll_packets = 0;
        f->unpaired_mel = MEL_VERIFIED;
        return 3;
    }
    return take_packed(f, pts, frame, no_residual);
}

bool dvbridge_fel_failed(const struct dvbridge_fel *f)
{
    return !f || f->failed;
}

bool dvbridge_fel_has_enhancement(const struct dvbridge_fel *f)
{
    return f && f->enhancement_order.seen;
}

bool dvbridge_fel_recovering(const struct dvbridge_fel *f)
{
    return f && f->recovering;
}

bool dvbridge_fel_exhausted(const struct dvbridge_fel *f)
{
    return f && !f->failed && f->eof && !f->num_frames && !f->num_packets;
}
