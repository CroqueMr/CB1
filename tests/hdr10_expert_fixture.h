/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "dvbridge_policy.h"
#include <libavutil/dovi_meta.h>
#include <libavutil/mem.h>
#include <libplacebo/cb1_processing.h>
#include <assert.h>
#include <string.h>
static AVDOVIMetadata *expert_fixture(size_t *bytes,bool residual)
{
    AVDOVIMetadata *m=av_dovi_metadata_alloc(bytes);assert(m);
    AVDOVIRpuDataHeader *h=av_dovi_get_header(m);
    h->disable_residual_flag=!residual;h->bl_bit_depth=h->el_bit_depth=10;
    h->vdr_bit_depth=12;h->coef_log2_denom=12;
    AVDOVIColorMetadata *c=av_dovi_get_color(m);
    c->signal_eotf=65535;c->source_min_pq=7;c->source_max_pq=3696;
    for(unsigned row=0;row<3;row++){
        c->ycc_to_rgb_offset[row]=(AVRational){0,1};
        for(unsigned col=0;col<3;col++)c->ycc_to_rgb_matrix[3*row+col]=
            c->rgb_to_lms_matrix[3*row+col]=(AVRational){row==col,1};
        AVDOVIReshapingCurve *curve=&av_dovi_get_mapping(m)->curves[row];
        curve->num_pivots=2;curve->pivots[1]=1023;curve->poly_order[0]=1;
        curve->mapping_idc[0]=AV_DOVI_MAPPING_POLYNOMIAL;curve->poly_coef[0][1]=4096;
        av_dovi_get_mapping(m)->nlq[row].vdr_in_max=4096;
        av_dovi_get_mapping(m)->nlq[row].linear_deadzone_slope=residual?4096:0;
    }
    av_dovi_get_mapping(m)->nlq_method_idc=AV_DOVI_NLQ_LINEAR_DZ;
    *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={0,3079,1500}};
    *av_dovi_get_ext(m,1)=(AVDOVIDmData){.level=2,.l2={.target_max_pq=3079,
        .trim_slope=2048,.trim_offset=2048,.trim_power=2048,.trim_chroma_weight=2048,
        .trim_saturation_gain=2048,.ms_weight=-1}};
    m->num_ext_blocks=2;
    return m;
}

static inline AVDOVIDmData player_led_l3(void)
{
    return (AVDOVIDmData){.level=3,.l3={2048,2016,2080},
        .dvbridge_raw_magic=0x41424456,.dvbridge_original_length=5,
        .dvbridge_original_bytes={0x80,0x07,0xe0,0x82,0x00}};
}

static inline AVDOVIDmData player_led_l8(unsigned slope,unsigned offset)
{
    AVDOVIDmData block={.level=8,.l8={.target_display_index=49,
        .trim_slope=slope,.trim_offset=offset,.trim_power=2048,.trim_chroma_weight=2048,
        .trim_saturation_gain=2048,.ms_weight=3072,.target_mid_contrast=2048,.clip_trim=2048},
        .dvbridge_raw_magic=0x41424456,.dvbridge_original_length=25,
        .dvbridge_original_bytes={49,slope>>4,(slope&15)<<4|(offset>>8),offset,
            0x80,8,0,0x80,12,0,0x80,8,0}};
    memset(block.l8.saturation_vector_field,128,6);
    memset(block.l8.hue_vector_field,128,6);
    memset(block.dvbridge_original_bytes+13,128,12);
    return block;
}

static inline AVDOVIDmData l3_offsets(unsigned minimum, unsigned maximum, unsigned average)
{
    const uint64_t bits = (uint64_t)minimum << 28 | (uint64_t)maximum << 16 |
                          (uint64_t)average << 4;
    return (AVDOVIDmData){
        .level = 3,
        .l3 = {minimum, maximum, average},
        .dvbridge_raw_magic = 0x41424456,
        .dvbridge_original_length = 5,
        .dvbridge_original_bytes = {bits >> 32, bits >> 24, bits >> 16, bits >> 8, bits},
    };
}

static inline AVDOVIDmData player_led_colour_anchor(unsigned id,unsigned cw,unsigned sg)
{
    AVDOVIDmData e=player_led_l8(2048,2048);
    e.l8.target_display_index=e.dvbridge_original_bytes[0]=id;
    e.l8.trim_chroma_weight=cw;
    e.l8.trim_saturation_gain=sg;
    e.l8.ms_weight=2048;
    e.dvbridge_original_bytes[5]=cw>>8;
    e.dvbridge_original_bytes[6]=cw;
    e.dvbridge_original_bytes[7]=sg>>4;
    e.dvbridge_original_bytes[8]=((sg&15)<<4)|8;
    return e;
}


/* Two identical colour anchors keep the requested gain fixed as L1 changes. */
static inline AVDOVIMetadata *player_led_saturation_fixture(size_t *bytes)
{
    AVDOVIMetadata *m=expert_fixture(bytes,false);
    av_dovi_get_color(m)->source_max_pq=3696;
    av_dovi_get_color(m)->source_min_pq=0;
    *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={0,3696,2081}};
    *av_dovi_get_ext(m,1)=(AVDOVIDmData){.level=3,.l3={2048,2048,2048},
        .dvbridge_raw_magic=0x41424456,.dvbridge_original_length=5,
        .dvbridge_original_bytes={0x80,8,0,0x80,0}};
    *av_dovi_get_ext(m,2)=player_led_colour_anchor(1,2048,1792);
    *av_dovi_get_ext(m,3)=player_led_colour_anchor(49,2048,1792);
    *av_dovi_get_ext(m,4)=(AVDOVIDmData){.level=9,.l9={.source_primary_index=2},
        .dvbridge_raw_magic=0x41424456,.dvbridge_original_length=1,.dvbridge_original_bytes={2}};
    *av_dovi_get_ext(m,5)=(AVDOVIDmData){.level=254,.l254={0,2},
        .dvbridge_raw_magic=0x41424456,.dvbridge_original_length=2,.dvbridge_original_bytes={0,2}};
    m->num_ext_blocks=6;
    return m;
}

static inline void player_led_saturation_shape(AVDOVIMetadata *m,unsigned field)
{
    for(int k=2;k<4;k++){
        AVDOVIDmData *a=av_dovi_get_ext(m,k);
        if(field&1){a->l8.trim_slope=2304;a->dvbridge_original_bytes[1]=0x90;}
        if(field&2){a->l8.trim_offset=1792;a->dvbridge_original_bytes[2]=7;}
        if(field&4){a->l8.trim_power=2304;a->dvbridge_original_bytes[4]=0x90;}
        if(field&8){a->l8.target_mid_contrast=2560;a->dvbridge_original_bytes[10]=0xa0;}
    }
}

static inline struct dvbridge_policy player_led_saturation_target(bool dv)
{
    return (struct dvbridge_policy){.revision=1,.lldv_edid_generation=1,.lldv_edid_version=2,
        .mode=dv?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
        .tv={600,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020},
        .lldv_primaries={.70703125,.29296875,.171875,.796875,.1328125,.046875}};
}

/* Analytic test oracle in absolute nits, independent of the GPU LUT grid. */
static inline double quick_nits_reference(const struct pl_cb1_quick_tone *q, double nits)
{
    if (q->shadow_strength && nits > q->black_nits && nits < q->shadow_end_nits) {
        double span = q->shadow_end_nits - q->black_nits;
        double t = (nits - q->black_nits) / span;
        return nits + 4 * q->shadow_strength * span * t*t * (1-t)*(1-t);
    }
    if (q->highlight_strength && nits > q->highlight_start_nits && nits < q->peak_nits) {
        double span = q->peak_nits - q->highlight_start_nits;
        double t = (nits - q->highlight_start_nits) / span;
        return nits + q->highlight_strength * span * t*t * (1-t);
    }
    return nits;
}
