/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdbool.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/dovi_meta.h>
#include "synthetic_idr.h"

static enum {
    MEL, FEL, MIXED, UNKNOWN, SHARED, UNPROVED_END, RPU_CONTEXT,
    LEADING_NONKEY, BROKEN_INITIAL_RPU, MISSING_AFTER_KEY, RESIDUAL_AFTER_KEY,
    REFERENCE_BEFORE_KEY, UNINDEXED_KEY, REORDERED_PTS,
    NO_BL_PICTURE, NO_BL_REFERENCE, NO_BL_RESIDUAL, NO_BL_UNINDEXED, NO_BL_PPS_HISTORY, WIDER_FEL_ANCHOR, INDEXED_FEL
} scenario;
static int calls, reads;
static int64_t start, current_pts;
static bool prior_parameters;
static AVCodecParserContext *base_parser;
static char metadata_context;

static bool is_base_key(void)
{
    if (scenario >= NO_BL_PICTURE && start)
        return reads == 1 || current_pts == 1199000 || current_pts == 1202000;
    if (scenario < LEADING_NONKEY || !start)
        return reads == 1 || reads == 4 || (scenario == RPU_CONTEXT && reads == 5);
    return (reads == 1 && scenario != LEADING_NONKEY) ||
           (reads == 3 && start == 1197000) || reads == 6;
}

static int test_seek(AVFormatContext *format, int stream, int64_t pts, int flags)
{
    (void)format; (void)stream; (void)flags;
    ++calls;
    reads = 0;
    start = scenario == INDEXED_FEL ? pts : pts > 1000 ? pts - 1000 : 0;
    if (scenario >= LEADING_NONKEY && scenario != INDEXED_FEL && pts >= 1198000)
        start = 1197000; // Both seeks may land early with a sparse index.
    base_parser = NULL;
    prior_parameters = false;
    return 0;
}

static int test_read(AVFormatContext *format, AVPacket *packet)
{
    (void)format;
    if (scenario == INDEXED_FEL) {
        if (reads) return AVERROR_EOF;
        if (start == 1192000) {
            // Demuxing the audio in the wide window would exhaust the budget.
            ++reads;
            packet->stream_index = 1;
            packet->size = 256 * 1024 * 1024;
            return 0;
        }
    }
    if (scenario < NO_BL_PICTURE &&
        reads == (scenario == UNPROVED_END && start ? 2 : scenario >= LEADING_NONKEY ? 6 : 5))
        return AVERROR_EOF;
    int64_t pts = start + 1000 * reads++;
    if (scenario == NO_BL_PPS_HISTORY && start && pts >= 1199000)
        pts = pts == 1199000 ? 1198500 : pts - 1000;
    if (pts > 1202000) return AVERROR_EOF;
    if (scenario == REORDERED_PTS && start == 1197000) {
        if (reads == 4) pts = 1200500;
        if (reads == 5) pts = 1199500;
    }
    current_pts = pts;
    assert(av_new_packet(packet, sizeof(synthetic_paired)) == 0);
    memcpy(packet->data, synthetic_paired, sizeof(synthetic_paired));
    packet->stream_index = 0;
    packet->pts = packet->dts = pts;
    if (is_base_key() && !(scenario == UNINDEXED_KEY && reads == 3) &&
        !(scenario == NO_BL_UNINDEXED && current_pts == 1199000))
        packet->flags |= AV_PKT_FLAG_KEY;
    return 0;
}

static int test_parse(AVCodecParserContext *parser, AVCodecContext *codec,
                      uint8_t **out, int *size, const uint8_t *data,
                      int bytes, int64_t pts, int64_t dts, int64_t pos)
{
    (void)codec; (void)pts; (void)dts; (void)pos;
    if (!base_parser)
        base_parser = parser;
    parser->key_frame = parser == base_parser ? is_base_key() :
        (start == 0 || scenario == SHARED || (scenario == NO_BL_RESIDUAL && current_pts == 1199000) ||
         (scenario == WIDER_FEL_ANCHOR && start == 1191000 && reads == 1));
    parser->output_picture_number = 0;
    if (scenario == INDEXED_FEL && parser != base_parser)
        parser->key_frame = start == 0 || current_pts == 1190000;
    if (scenario >= NO_BL_PICTURE && scenario != INDEXED_FEL && start &&
        current_pts == 1198000 && parser == base_parser)
        parser->output_picture_number = INT_MIN; // HEVC parser consumed a non-picture block.
    if (scenario == NO_BL_PPS_HISTORY && start && parser == base_parser) {
        if (current_pts == 1198500) prior_parameters = true;
        if (current_pts == 1199000 && !prior_parameters)
            parser->output_picture_number = INT_MIN;
    }
    *out = (uint8_t *)data;
    *size = bytes;
    return bytes;
}

static void test_parser_close(AVCodecParserContext *parser)
{
    if (parser == base_parser) {
        base_parser = NULL;
        prior_parameters = false;
    }
    av_parser_close(parser);
}

/* Replace only metadata input, not the production anchor-selection code. */
static int test_metadata(AVDOVIPacketParser **parser, const AVCodecParameters *par,
                         const AVPacket *packet, AVDOVIMetadata **metadata)
{
    (void)par; (void)packet;
    size_t size;
    const bool has_reference = *parser != NULL;
    *parser = (AVDOVIPacketParser *)&metadata_context;
    *metadata = NULL;
    if ((scenario == UNKNOWN && reads > 1) ||
        (scenario == RPU_CONTEXT && start == 1199000) ||
        (scenario == BROKEN_INITIAL_RPU && start && reads == 1) ||
        ((scenario == MISSING_AFTER_KEY || scenario == UNINDEXED_KEY || scenario == REORDERED_PTS) &&
         start && reads == 2) ||
        (((scenario == REFERENCE_BEFORE_KEY && start && reads == 3) ||
          (scenario == NO_BL_REFERENCE && start && current_pts == 1199000)) && !has_reference))
        return AVERROR_INVALIDDATA;
    *metadata = av_dovi_metadata_alloc(&size);
    assert(*metadata);
    av_dovi_get_header(*metadata)->disable_residual_flag =
        scenario == MEL || scenario == UNKNOWN || scenario == UNPROVED_END || scenario == RPU_CONTEXT ||
        (scenario == MIXED && reads == 1) ||
        (scenario >= LEADING_NONKEY &&
         !(((scenario == RESIDUAL_AFTER_KEY || scenario == REFERENCE_BEFORE_KEY) && reads == 2) ||
           (scenario == NO_BL_RESIDUAL && current_pts == 1199000) || scenario == WIDER_FEL_ANCHOR || scenario == INDEXED_FEL));
    return (int)size;
}

static void test_metadata_free(AVDOVIPacketParser **parser)
{
    *parser = NULL;
}

static void test_native_missing_and_malformed_rpu(void)
{
    AVCodecParameters *par = avcodec_parameters_alloc();
    AVPacket *packet = av_packet_alloc();
    AVDOVIPacketParser *parser = NULL;
    AVDOVIMetadata *metadata = NULL;
    assert(par && packet);
    par->codec_id = AV_CODEC_ID_HEVC;
    assert(av_new_packet(packet, sizeof(synthetic_paired)) == 0);
    memcpy(packet->data, synthetic_paired, sizeof(synthetic_paired));
    assert(av_hevc_packet_dovi_metadata(&parser, par, packet, &metadata) == 0);
    assert(parser && !metadata);
    const uint8_t malformed[] = {0, 0, 1, 0x7c, 1, 0x19, 0x80};
    av_packet_unref(packet);
    assert(av_new_packet(packet, sizeof(malformed)) == 0);
    memcpy(packet->data, malformed, sizeof(malformed));
    assert(av_hevc_packet_dovi_metadata(&parser, par, packet, &metadata) < 0 && !metadata);
    av_hevc_packet_dovi_parser_free(&parser);
    assert(!parser);
    av_hevc_packet_dovi_parser_free(&parser);
    av_packet_free(&packet);
    avcodec_parameters_free(&par);
}

#define av_seek_frame test_seek
#define av_read_frame test_read
#define av_parser_parse2 test_parse
#define av_parser_close test_parser_close
#define av_hevc_packet_dovi_metadata test_metadata
#define av_hevc_packet_dovi_parser_free test_metadata_free
#include "dvbridge_fel_seek.h"

int main(void)
{
    test_native_missing_and_malformed_rpu();
    AVFormatContext *format = avformat_alloc_context();
    AVStream *stream = avformat_new_stream(format, NULL);
    assert(stream);
    stream->time_base = (AVRational){1, 1000};
    stream->start_time = 0;
    stream->codecpar->codec_id = AV_CODEC_ID_HEVC;
    stream->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    stream->codecpar->video_delay = 2;

    // Seek to twenty minutes: prove a local MEL interval, but never invent a
    // shared key for FEL, mixed, incomplete or corrupt RPU evidence.
    for (scenario = MEL; scenario <= RPU_CONTEXT; ++scenario) {
        calls = 0;
        int64_t position = -1;
        int64_t anchor = dvbridge_fel_seek_point_at(format, 0, 1200000, &position, NULL);
        const bool local = scenario == MEL || scenario == SHARED;
        assert(anchor == (local ? 1199000 : scenario == RPU_CONTEXT ? 1197000 : 0));
        if (scenario == RPU_CONTEXT)
            assert(calls == 3);
        if (local)
            assert(calls == 1);
    }

    // At 20 minutes, only the marked 1199s key can start an independent
    // local proof after the earlier packets fail. Never reuse their RPU state.
    for (scenario = LEADING_NONKEY; scenario <= REORDERED_PTS; ++scenario) {
        calls = 0;
        int64_t anchor = dvbridge_fel_seek_point(format, 0, 1200000);
        const bool proved = scenario != REFERENCE_BEFORE_KEY && scenario != UNINDEXED_KEY;
        assert(anchor == (proved ? 1199000 : 0));
        if (proved)
            assert(calls == 3);
    }
    // A non-picture block must end the current proof, while a later independently
    // seekable MEL key can start its own proof in the same window.
    for (scenario = NO_BL_PICTURE; scenario <= NO_BL_PPS_HISTORY; ++scenario) {
        calls = 0;
        int64_t anchor = dvbridge_fel_seek_point(format, 0, 1200000);
        fprintf(stderr, "MEL interrupted probe case=%d anchor=%lld attempts=%d\n", scenario, (long long)anchor, calls);
        assert(anchor == (scenario == NO_BL_PICTURE ? 1199000 : 0));
        if (scenario == NO_BL_PICTURE)
            assert(calls == 7); // Preserve all ordinary probes, then retry the closest window.
    }
    // A verified shared key from an ordinary lookback wins over any MEL retry.
    scenario = WIDER_FEL_ANCHOR;
    calls = 0;
    assert(dvbridge_fel_seek_point(format, 0, 1200000) == 1191000);
    assert(calls == 4);
    // A real Matroska index can locate an independent pair before the audio
    // in the wide window burns through I/O. A newer BL-only cue must not win.
    format->iformat = av_find_input_format("matroska");
    assert(format->iformat);
    assert(av_add_index_entry(stream, 100, 1190000, 0, 0, AVINDEX_KEYFRAME) >= 0);
    assert(av_add_index_entry(stream, 200, 1195000, 0, 0, AVINDEX_KEYFRAME) >= 0);
    scenario = INDEXED_FEL;
    assert(dvbridge_fel_seek_point(format, 0, 1200000) == 1190000);
    avformat_free_context(format);
}
