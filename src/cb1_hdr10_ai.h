/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef CB1_HDR10_AI_H
#define CB1_HDR10_AI_H
#include <libplacebo/renderer.h>
#include "cb1_l1l3_model.h"
#ifdef __cplusplus
extern "C" {
#endif
struct cb1_hdr10_ai;
struct dvbridge_curve_config;
struct cb1_hdr10_ai_curve;
/* Single scratch on the caller's GL stream. Submit consumers before the next
 * correction. The caller fences source imports and drains users before destroy.
 * None/identity returns source and allocates nothing. NULL means refusal. */
bool cb1_hdr10_ai_curve_identity(const struct dvbridge_curve_config *curve);
const struct pl_frame *cb1_hdr10_ai_curve_render(struct cb1_hdr10_ai_curve **scratch,
    pl_gpu gpu,const struct pl_frame *source,enum pl_chroma_location chroma,
    const struct dvbridge_curve_config *curve);
struct cb1_hdr10_ai_scene {
    float peak, average, mastering_peak;
    struct pl_cb1_adaptive_curve adaptive;
};
/* Analysis initializes the frame snapshot. Presentation reuses it without
 * sampling again. The caller retains the snapshot with the source identity. */
const struct pl_frame *cb1_hdr10_ai_curve_render_frame(struct cb1_hdr10_ai_curve **scratch,
    pl_gpu gpu,const struct pl_frame *source,enum pl_chroma_location chroma,
    const struct dvbridge_curve_config *curve,struct cb1_hdr10_ai_scene *scene,uint64_t stream,bool analyse,
    double pts_seconds);
void cb1_hdr10_ai_curve_destroy(struct cb1_hdr10_ai_curve **scratch);
enum cb1_source_description_flags {
    CB1_SOURCE_HDR10PLUS=1, CB1_SOURCE_SCENE_REFRESH=2, CB1_SOURCE_STATISTICS=4,
    CB1_SOURCE_SDR_EXPANDED=8
};
/* Zero preserves the AI authoring contract. HDR10+ describes its original source. */
struct cb1_ai_result {
    struct cb1_ai_identity id;struct cb1_l1l3 raw;double pts;unsigned source_flags;
    /* Accepted model input, min/avg/max PQ codes; not authored Dolby Vision trims.
     * model is static storage, NULL for metadata-only descriptions. */
    uint16_t base[3];const char *model;
};
/* Submission wall time and asynchronous completion latency, not GPU utilization. */
struct cb1_hdr10_ai_metrics {
    uint64_t pictures,readback_bytes,inferences;
    uint64_t analysis_submit_ns,readback_latency_ns,inference_ns;
    /* Monotonic dispatch generation, including partially failed GPU batches. */
    uint64_t gpu_submissions;
};
/* Caller-confined GLES context. Source planes are queued only in submit;
 * retain them until the accepted job completes or its GPU batch is retired. */
enum cb1_ai_status cb1_hdr10_ai_create(pl_gpu gpu,const char *bundle_dir,struct cb1_hdr10_ai **out);
void cb1_hdr10_ai_destroy(struct cb1_hdr10_ai **ctx);
void cb1_hdr10_ai_reset(struct cb1_hdr10_ai *ctx,uint64_t stream,uint64_t revision);
bool cb1_hdr10_ai_set_coalesced_bounds(struct cb1_hdr10_ai *ctx,bool enabled);
/* Pending means retry the same identity; a NULL frame advances that accepted job. */
enum cb1_ai_status cb1_hdr10_ai_submit(struct cb1_hdr10_ai *ctx,const struct pl_frame *frame,
    struct cb1_ai_identity id,double pts);
/* Corrected generated-DV canonical raster only. The caller validates the source
 * snapshot for this picture and compares it to the adjacent submitted snapshot.
 * scene_start begins a calibrated span. The first guided picture starts one.
 * Poll or use the ordinary NULL retry to collect an already accepted job. */
enum cb1_ai_status cb1_hdr10_ai_submit_guided(struct cb1_hdr10_ai *ctx,const struct pl_frame *frame,
    struct cb1_ai_identity id,double pts,bool scene_start);
/* The player seals timestamp coverage only after submitting all preceding pictures. */
enum cb1_ai_status cb1_hdr10_ai_advance(struct cb1_hdr10_ai *ctx,double pts);
void cb1_hdr10_ai_end(struct cb1_hdr10_ai *ctx);
enum cb1_ai_status cb1_hdr10_ai_poll(struct cb1_hdr10_ai *ctx,struct cb1_ai_identity id,
    struct cb1_ai_result *out);
void cb1_hdr10_ai_metrics(const struct cb1_hdr10_ai *ctx,struct cb1_hdr10_ai_metrics *out);
#ifdef __cplusplus
}
#endif
#endif
