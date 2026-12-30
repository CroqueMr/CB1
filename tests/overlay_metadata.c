/* SPDX-License-Identifier: GPL-3.0-or-later */
/* GUI/subtitle overlays clear only the transmitted L5; masking keeps the source area. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <libavutil/mem.h>
#include "dvbridge_metadata.h"
#include "dvbridge_core.h"

static const struct dvbridge_geometry full = {3840, 2160, 0, 0, 3840, 2160};

/* Letterboxed 2.40:1 picture: L1, an unrelated L2 trim and L5. */
static AVDOVIMetadata *fixture(size_t *bytes, unsigned top, unsigned bottom)
{
    AVDOVIMetadata *m = av_dovi_metadata_alloc(bytes);
    assert(m);
    av_dovi_get_header(m)->disable_residual_flag = 1;
    AVDOVIColorMetadata *c = av_dovi_get_color(m);
    c->signal_eotf = 65535;
    c->source_max_pq = 3079;
    m->num_ext_blocks = 3;
    AVDOVIDmData *l1 = av_dovi_get_ext(m, 0), *l2 = av_dovi_get_ext(m, 1), *l5 = av_dovi_get_ext(m, 2);
    l1->level = 1;
    l1->l1.max_pq = 3079;
    l1->l1.avg_pq = 1800;
    l2->level = 2;
    l2->l2.target_max_pq = 2081;
    l2->l2.trim_slope = 2100;
    l2->l2.trim_offset = 2000;
    l2->l2.trim_power = 1990;
    l2->l2.trim_chroma_weight = 2048;
    l2->l2.trim_saturation_gain = 2050;
    l2->l2.ms_weight = 2048;
    l5->level = 5;
    l5->l5.top_offset = top;
    l5->l5.bottom_offset = bottom;
    return m;
}

/* Reassemble the transmitted payload, checking every packet CRC on the way. */
static unsigned payload(const struct dvbridge_candidate *candidate, uint8_t out[512])
{
    unsigned count, size = 0, off = 0;
    const uint32_t *packets = dvbridge_packets(candidate, &count);
    assert(packets && count >= 1 && count <= 5);
    for (unsigned i = 0; i < count; ++i) {
        uint8_t p[128];
        for (unsigned j = 0; j < 128; ++j) p[j] = (uint8_t)packets[i * 128 + j];
        assert(dvbridge_dv_crc(p, sizeof(p)) == 0);
        if (!i) size = (unsigned)p[3] << 8 | p[4];
        assert(size <= 512);
        unsigned start = i ? 3 : 5, room = i ? 121 : 119, take = size - off;
        if (take > room) take = room;
        memcpy(out + off, p + start, take);
        off += take;
    }
    assert(off == size && size > 71);
    return size;
}

/* Offset of the single L5 body, or 0 without one. */
static unsigned find_l5(const uint8_t *p, unsigned size)
{
    unsigned at = 71, found = 0;
    for (unsigned i = 0; i < p[70]; ++i) {
        assert(at + 5 <= size);
        unsigned n = (unsigned)p[at] << 24 | (unsigned)p[at + 1] << 16 | (unsigned)p[at + 2] << 8 | p[at + 3];
        if (p[at + 4] == 5) { assert(!found && n == 8); found = at + 5; }
        at += 5 + n;
    }
    assert(at == size);
    return found;
}

static const uint8_t zero[8];

/* Present one picture on both contexts; return the overlay picture's payload. */
static unsigned present(struct dvbridge_context *context, struct dvbridge_context *plain,
                        const AVDOVIMetadata *m, size_t bytes, double pts,
                        struct dvbridge_geometry geometry, bool overlay, uint8_t out[512], uint8_t ref[512])
{
    dvbridge_set_overlay_visible(context, overlay);
    struct dvbridge_candidate *a = dvbridge_prepare(context, m, bytes, pts, geometry, false);
    struct dvbridge_candidate *b = dvbridge_prepare(plain, m, bytes, pts, geometry, false);
    assert(a && b);
    unsigned size = payload(a, out), plain_size = payload(b, ref);
    assert(size == plain_size);
    assert(dvbridge_candidate_has_l5(a) == (find_l5(out, size) != 0));
    assert(dvbridge_candidate_has_l5(b) == (find_l5(ref, plain_size) != 0));
    unsigned area[4], plain_area[4];
    assert(dvbridge_active_area(a, area) && dvbridge_active_area(b, plain_area));
    assert(!memcmp(area, plain_area, sizeof(area)));
    assert(dvbridge_commit(context, a) && dvbridge_commit(plain, b));
    dvbridge_candidate_destroy(a);
    dvbridge_candidate_destroy(b);
    return size;
}

/* Everything except the refresh flag and the L5 body must equal the plain output. */
static void check(const uint8_t *p, const uint8_t *ref, unsigned size, bool overlay, bool refresh)
{
    unsigned l5 = find_l5(p, size);
    assert(l5 && l5 == find_l5(ref, size));
    assert(p[1] == (refresh ? 1 : ref[1]));
    assert(!memcmp(p + 2, ref + 2, l5 - 2));
    assert(!memcmp(p + l5, overlay ? zero : ref + l5, 8));
    assert(!memcmp(p + l5 + 8, ref + l5 + 8, size - l5 - 8));
}

static void transitions(void)
{
    size_t bytes;
    AVDOVIMetadata *m = fixture(&bytes, 276, 276);
    void *original = av_memdup(m, bytes);
    struct dvbridge_context *context = dvbridge_create(), *plain = dvbridge_create();
    assert(context && plain && original);
    uint8_t p[512], ref[512];
    const bool states[] = {false, true, true, false, false, true, false};
    bool previous = false;
    double pts = 0;
    for (unsigned i = 0; i < sizeof(states) / sizeof(*states); ++i) {
        pts = i * (1001.0 / 24000);
        unsigned size = present(context, plain, m, bytes, pts, full, states[i], p, ref);
        unsigned l5 = find_l5(ref, size);
        assert(memcmp(ref + l5, zero, 8));
        check(p, ref, size, states[i], !i || states[i] != previous);
        if (i && states[i] == previous) assert(p[1] == 0);
        previous = states[i];
    }
    /* A paused picture repeats its PTS; overlay edges still refresh. */
    for (int overlay = 1; overlay >= 0; --overlay) {
        unsigned size = present(context, plain, m, bytes, pts, full, overlay, p, ref);
        check(p, ref, size, overlay, true);
    }
    assert(!memcmp(m, original, bytes));
    av_free(original);
    av_free(m);
    dvbridge_destroy(context);
    dvbridge_destroy(plain);
}

static void missing_and_zero(void)
{
    size_t bytes;
    AVDOVIMetadata *m = fixture(&bytes, 0, 0);
    struct dvbridge_context *context = dvbridge_create(), *plain = dvbridge_create();
    assert(context && plain);
    uint8_t p[512], ref[512];
    /* Zero L5: the overlay output is byte-identical apart from the edge refresh. */
    unsigned size = present(context, plain, m, bytes, 0., full, true, p, ref);
    assert(!memcmp(p, ref, size));
    size = present(context, plain, m, bytes, .04, full, true, p, ref);
    assert(!memcmp(p, ref, size) && !p[1]);
    size = present(context, plain, m, bytes, .08, full, false, p, ref);
    check(p, ref, size, false, true);
    assert(!ref[1]);
    /* Missing L5 states no active area and none is invented: neither output
     * carries L5 on a full raster, and the overlay edge only refreshes. */
    m->num_ext_blocks = 2;
    size = present(context, plain, m, bytes, .12, full, true, p, ref);
    assert(!find_l5(p, size) && !find_l5(ref, size));
    assert(p[1] == 1 && !memcmp(p + 2, ref + 2, size - 2));
    /* Missing L5 with player letterboxing: the player's own borders are described,
     * and an overlay clears them as it clears an authored L5. */
    struct dvbridge_geometry letterbox = {3840, 1600, 0, 280, 3840, 1600};
    dvbridge_reset(context);
    dvbridge_reset(plain);
    dvbridge_set_overlay_visible(context, true);
    struct dvbridge_candidate *a = dvbridge_prepare(context, m, bytes, 3., letterbox, false);
    struct dvbridge_candidate *b = dvbridge_prepare(plain, m, bytes, 3., letterbox, false);
    assert(a && b);
    unsigned with = payload(a, p), without = payload(b, ref), l5 = find_l5(ref, without);
    static const uint8_t borders[8] = {0, 0, 0, 0, 0x01, 0x18, 0x01, 0x18}; /* top and bottom 280 */
    assert(!find_l5(p, with) && l5 == with + 5 && without == with + 13);
    assert(!dvbridge_candidate_has_l5(a) && dvbridge_candidate_has_l5(b));
    assert(!memcmp(ref + l5, borders, 8) && p[70] + 1 == ref[70]);
    assert(!memcmp(p + 2, ref + 2, 68) && !memcmp(p + 71, ref + 71, with - 71));
    dvbridge_candidate_destroy(a);
    dvbridge_candidate_destroy(b);
    av_free(m);
    dvbridge_destroy(context);
    dvbridge_destroy(plain);
}

static void disabled(void)
{
    size_t bytes;
    AVDOVIMetadata *m = fixture(&bytes, 80, 120);
    struct dvbridge_context *ctx = dvbridge_create();
    struct dvbridge_geometry g = {3840, 1600, 0, 280, 3840, 1600};
    uint8_t p[512], original[512];
    unsigned size = 0;
    for (unsigned i = 0; i < 4; ++i) {
        g.ignore_l5 = i == 1 || i == 2;
        struct dvbridge_candidate *a = dvbridge_prepare(ctx, m, bytes, i * .04, g, false);
        assert(a);
        unsigned len = payload(a, p);
        if (!i) {
            size = len;
            memcpy(original, p, size);
            assert(memcmp(p + find_l5(p, len), zero, 8));
        }
        assert(len == size);
        if (i == 2) original[1] = 0;
        check(p, original, len, g.ignore_l5, i != 2);
        assert(dvbridge_commit(ctx, a));
        dvbridge_candidate_destroy(a);
    }
    assert(av_dovi_get_ext(m, 2)->l5.top_offset == 80);
    m->num_ext_blocks = 2;
    g.ignore_l5 = true;
    struct dvbridge_candidate *a = dvbridge_prepare(ctx, m, bytes, .1, g, false);
    assert(a && !find_l5(p, payload(a, p)));
    dvbridge_candidate_destroy(a);
    dvbridge_destroy(ctx);
    av_free(m);
}

static void malformed(void)
{
    size_t bytes;
    AVDOVIMetadata *m = fixture(&bytes, 276, 276);
    struct dvbridge_context *context = dvbridge_create(), *plain = dvbridge_create();
    assert(context && plain);
    uint8_t p[512], ref[512];
    present(context, plain, m, bytes, 0., full, false, p, ref);
    dvbridge_set_overlay_visible(context, true);
    /* Truncated, duplicate and out-of-range L5 are rejected before any output. */
    for (size_t n = 0; n < m->ext_block_offset + 3 * m->ext_block_size; ++n)
        assert(!dvbridge_prepare(context, m, n, 1., full, false));
    m->num_ext_blocks = 4;
    *av_dovi_get_ext(m, 3) = *av_dovi_get_ext(m, 2);
    void *saved = av_memdup(m, bytes);
    assert(saved && !dvbridge_prepare(context, m, bytes, 1., full, false));
    assert(!memcmp(m, saved, bytes));
    av_free(saved);
    m->num_ext_blocks = 3;
    av_dovi_get_ext(m, 2)->l5.top_offset = 1100;
    av_dovi_get_ext(m, 2)->l5.bottom_offset = 1100;
    assert(!dvbridge_prepare(context, m, bytes, 1., full, false));
    av_dovi_get_ext(m, 2)->l5.top_offset = 276;
    av_dovi_get_ext(m, 2)->l5.bottom_offset = 276;
    /* Rejection left the presented state alone: the next edge still refreshes. */
    unsigned size = present(context, plain, m, bytes, 1001.0 / 24000, full, true, p, ref);
    check(p, ref, size, true, true);
    av_free(m);
    dvbridge_destroy(context);
    dvbridge_destroy(plain);
}

static AVDOVIDmData *add_cm4(AVDOVIMetadata *m, unsigned level, unsigned length)
{
    assert(m->num_ext_blocks < AV_DOVI_MAX_EXT_BLOCKS);
    AVDOVIDmData *e = av_dovi_get_ext(m, m->num_ext_blocks);
    m->num_ext_blocks++;
    memset(e, 0, sizeof(*e));
    e->level = level;
    e->dvbridge_raw_magic = 0x41424456;
    e->dvbridge_original_length = length;
    return e;
}

/* Compare every transmitted field with the original, including any explicit zero. */
static void check_l8(AVDOVIMetadata *m, size_t bytes, struct dvbridge_geometry geometry,
                     bool overlay, unsigned width, unsigned expected_size)
{
    static const uint8_t neutral[] = {
        8, 0, 8, 0, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128
    };
    void *saved = av_memdup(m, bytes);
    struct dvbridge_context *ctx = dvbridge_create();
    assert(ctx && saved);
    dvbridge_set_overlay_visible(ctx, overlay);
    struct dvbridge_candidate *a = dvbridge_prepare(ctx, m, bytes, 0., geometry, false);
    assert(a && !memcmp(saved, m, bytes));
    uint8_t p[512];
    unsigned size = payload(a, p), found = 0;
    assert(size == expected_size);
    for (unsigned i = 71; i < size; ) {
        assert(i + 5 <= size);
        unsigned len = AV_RB32(p + i);
        assert(len <= size - i - 5);
        if (p[i + 4] == 8) {
            assert(found < 2);
            const AVDOVIDmData *e = av_dovi_get_ext(m, m->num_ext_blocks - 2 + found);
            found++;
            uint8_t original[32];
            int n = dvbridge_cm4_wire(8, e->dvbridge_original_bytes, e->dvbridge_original_length, original);
            assert(n >= 13 && len == (width ? width : (unsigned)n) && len >= (unsigned)n);
            assert(!memcmp(p + i + 5, original, n));
            assert(!memcmp(p + i + 5 + n, neutral + (n - 13), len - n));
        }
        i += len + 5;
    }
    assert(found == 2);
    dvbridge_candidate_destroy(a);
    dvbridge_destroy(ctx);
    av_free(saved);
}

static void mixed_l8(void)
{
    static const unsigned raw[] = {10, 12, 13, 19, 25}, wire[] = {13, 15, 17, 23, 29};
    size_t bytes;
    AVDOVIMetadata *m = fixture(&bytes, 276, 276);
    AVDOVIDmData *a = add_cm4(m, 8, 19), *b = add_cm4(m, 8, 10);
    a->dvbridge_original_bytes[0] = 1;
    b->dvbridge_original_bytes[0] = 2;
    a->dvbridge_original_bytes[3] = 0x71;
    b->dvbridge_original_bytes[7] = 0x5a;
    /* L1 + L2 + L5 and two trims, with either target first. */
    for (unsigned i = 0; i < 5; ++i) {
        for (unsigned j = 0; j < 5; ++j) {
            a->dvbridge_original_length = raw[i];
            b->dvbridge_original_length = raw[j];
            unsigned width = wire[i > j ? i : j];
            check_l8(m, bytes, full, false, width, 124 + 2 * width);
        }
    }
    a->dvbridge_original_length = 19;
    b->dvbridge_original_length = 10;
    a->dvbridge_original_bytes[18] = 39;
    check_l8(m, bytes, full, true, 23, 170);
    /* Remove authored L5. Only player-added borders trigger alignment now. */
    *av_dovi_get_ext(m, 2) = *a;
    *a = *b;
    m->num_ext_blocks--;
    check_l8(m, bytes, full, false, 0, 147);
    const struct dvbridge_geometry bars = {3840, 1600, 0, 280, 3840, 1600};
    check_l8(m, bytes, bars, false, 23, 170);
    struct dvbridge_context *ctx = dvbridge_create();
    a->dvbridge_original_length = 11;
    assert(ctx && !dvbridge_prepare(ctx, m, bytes, 0., bars, false));
    dvbridge_destroy(ctx);
    av_free(m);

    /* A late L5 must fit too. At 503 bytes the ten-byte growth is all or nothing. */
    for (unsigned over = 0; over <= 1; ++over) {
        m = fixture(&bytes, 0, 0);
        m->num_ext_blocks = 1;
        for (unsigned n = 0; n < 19 - over; ++n) {
            AVDOVIDmData *e = av_dovi_get_ext(m, m->num_ext_blocks);
            m->num_ext_blocks++;
            e->level = 2;
            e->l2.target_max_pq = 1500 + n;
        }
        if (over) {
            add_cm4(m, 3, 5);
            add_cm4(m, 4, 3);
        }
        add_cm4(m, 8, 19)->dvbridge_original_bytes[0] = 1;
        add_cm4(m, 8, 10)->dvbridge_original_bytes[0] = 2;
        check_l8(m, bytes, bars, false, over ? 0 : 23, over ? 503 : 512);
        av_free(m);
    }
}

int main(void)
{
    mixed_l8();
    transitions();
    missing_and_zero();
    disabled();
    malformed();
    puts("PASS: overlay L5 enter/hold/leave, paused edges, missing/zero L5, malformed rejection, "
         "packet CRC, unrelated extensions and active area preserved");
    return 0;
}
