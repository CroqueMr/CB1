/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef DVBRIDGE_METADATA_BOUNDS_H
#define DVBRIDGE_METADATA_BOUNDS_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#include <libavutil/dovi_meta.h>
#ifdef __cplusplus
}
#define DVBRIDGE_META_ALIGN(T) alignof(T)
#else
#define DVBRIDGE_META_ALIGN(T) _Alignof(T)
#endif

/* Validate the matched FFmpeg storage layout before using its offset accessors.
 * No pointed-to region is read here; transport eligibility is a separate check. */
static inline bool dvbridge_metadata_bounds(const void *metadata, size_t bytes)
{
    if (!metadata || bytes < sizeof(AVDOVIMetadata) ||
        (uintptr_t)metadata % DVBRIDGE_META_ALIGN(AVDOVIMetadata))
        return false;
    const AVDOVIMetadata *m = (const AVDOVIMetadata *)metadata;
    if (m->num_ext_blocks < 0 || m->num_ext_blocks > AV_DOVI_MAX_EXT_BLOCKS)
        return false;
    const size_t offsets[] = {
        m->header_offset, m->mapping_offset, m->color_offset, m->ext_block_offset
    };
    const size_t sizes[] = {
        sizeof(AVDOVIRpuDataHeader), sizeof(AVDOVIDataMapping),
        sizeof(AVDOVIColorMetadata), sizeof(AVDOVIDmData)
    };
    const size_t alignments[] = {
        DVBRIDGE_META_ALIGN(AVDOVIRpuDataHeader), DVBRIDGE_META_ALIGN(AVDOVIDataMapping),
        DVBRIDGE_META_ALIGN(AVDOVIColorMetadata), DVBRIDGE_META_ALIGN(AVDOVIDmData)
    };
    unsigned regions = m->num_ext_blocks ? 4 : 3;
    for (unsigned i = 0; i < regions; ++i) {
        size_t offset = offsets[i];
        if (offset < sizeof(*m) || offset > bytes || offset % alignments[i] ||
            sizes[i] > bytes - offset)
            return false;
    }
    if (!m->num_ext_blocks)
        return true;
    size_t stride = m->ext_block_size;
    return stride >= sizeof(AVDOVIDmData) && stride % DVBRIDGE_META_ALIGN(AVDOVIDmData) == 0 &&
           (size_t)m->num_ext_blocks <= (bytes - m->ext_block_offset) / stride;
}
#undef DVBRIDGE_META_ALIGN

/* An identical repeated analysis is usable. Conflicting readings have no
 * authoritative value. Storage must be validated by the caller. */
static inline const AVDOVIDmLevel1 *dvbridge_scene_l1(const AVDOVIMetadata *metadata)
{
    const AVDOVIDmLevel1 *scene=NULL;
    for(int i=0;i<metadata->num_ext_blocks;i++){
        const AVDOVIDmData *block=av_dovi_get_ext(metadata,i);
        if(block->level!=1)continue;
        if(scene && (scene->min_pq!=block->l1.min_pq || scene->max_pq!=block->l1.max_pq ||
                     scene->avg_pq!=block->l1.avg_pq))return NULL;
        scene=&block->l1;
    }
    return scene;
}

/* The caller validates the metadata storage before reading the level 6 block. */
static inline float dvbridge_authored_mastering_peak(const AVDOVIMetadata *metadata)
{
    unsigned peak=0, minimum=0;
    for(int i=0;i<metadata->num_ext_blocks;i++) {
        const AVDOVIDmData *block=av_dovi_get_ext(metadata,i);
        if(block->level!=6)continue;
        if(!block->l6.max_luminance && !block->l6.min_luminance)continue;
        if(!block->l6.max_luminance || block->l6.max_luminance>10000 ||
           block->l6.min_luminance/10000.0>=block->l6.max_luminance ||
           (peak && (peak!=block->l6.max_luminance || minimum!=block->l6.min_luminance)))
            return 0;
        peak=block->l6.max_luminance;
        minimum=block->l6.min_luminance;
    }
    return peak;
}

static inline bool dvbridge_dv_is_mel(const AVDOVIMetadata *metadata)
{
    if (!metadata) return false;
    const AVDOVIRpuDataHeader *header = av_dovi_get_header(metadata);
    const AVDOVIDataMapping *mapping = av_dovi_get_mapping(metadata);
    if (header->disable_residual_flag || header->coef_log2_denom > 32 ||
        mapping->nlq_method_idc != AV_DOVI_NLQ_LINEAR_DZ)
        return false;
    const uint64_t maximum = UINT64_C(1) << header->coef_log2_denom;
    for (unsigned channel = 0; channel < 3; ++channel) {
        const AVDOVINLQParams *nlq = &mapping->nlq[channel];
        if (nlq->nlq_offset || nlq->vdr_in_max != maximum ||
            nlq->linear_deadzone_slope || nlq->linear_deadzone_threshold)
            return false;
    }
    return true;
}
#endif
