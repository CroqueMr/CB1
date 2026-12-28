/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef CB1_MASTER_REFERENCE_H
#define CB1_MASTER_REFERENCE_H
#include <stdbool.h>
#include <stddef.h>
#include <libplacebo/renderer.h>
#ifdef __cplusplus
extern "C" {
#endif
#define CB1_MASTER_REFERENCE_API 1
enum cb1_master_status {
    CB1_MASTER_READY, CB1_MASTER_INVALID, CB1_MASTER_UNSUPPORTED,
    CB1_MASTER_GPU_UNAVAILABLE, CB1_MASTER_FAILED
};
/* Copies validated raw coefficients; no float round trip or input mutation. */
enum cb1_master_status cb1_master_reference_map(struct pl_cb1_dovi_reference *out,
    const void *metadata,size_t bytes,bool enhancement_layer_paired);
bool cb1_master_reference_transport(const void *metadata,size_t bytes);
struct cb1_master_el_source {
    enum pl_cb1_dovi_el_filter filter;
    int native_width,native_height,native_phase;
};
int cb1_master_chroma_phase(const struct pl_frame *source);
bool cb1_master_reference_select_el(struct pl_cb1_dovi_reference *raw,
    const struct pl_frame *source,const void *metadata,const struct cb1_master_el_source *el);
/* Inspect source-domain codes on the original sampling grid before grading.
 * Only [first,end) is defined. The caller supplies timestamp-paired layers. */
bool cb1_master_probe_rows(pl_renderer renderer,const struct pl_frame *paired_source,
    const void *metadata,size_t bytes,pl_tex target,const struct cb1_master_el_source *el,
    int first,int end);
/* Native-size RGBA32F. RGB lanes carry reconstructed source-domain codes
 * divided by (2^vdr_bit_depth - 1). An optional output hook can consume the
 * codes in the same pass before they are written to the target. Active rows
 * are optional and require the hook to blank all other rows. */
enum cb1_master_status cb1_master_reconstruct(pl_renderer renderer,
    const struct pl_frame *source,const void *metadata,size_t bytes,
    double pts,double el_pts,pl_tex target,const struct pl_hook *finish,const int active_rows[2], pl_buf host);
enum cb1_master_status cb1_master_reconstruct_hooks(pl_renderer renderer,
    const struct pl_frame *source,const void *metadata,size_t bytes,
    double pts,double el_pts,pl_tex target,const struct pl_hook *const *hooks,
    int num_hooks,const int active_rows[2],pl_buf host);
/* Final normalized PQ after the regrade hook may use RGBA16 UNORM. */
enum cb1_master_status cb1_master_reconstruct_regrade_filtered(pl_renderer renderer,
    const struct pl_frame *source,const void *metadata,size_t bytes,
    double pts,double el_pts,pl_tex target,const struct pl_hook *finish,const int active_rows[2],
    const struct cb1_master_el_source *el_source);
enum cb1_master_status cb1_master_reconstruct_regrade(pl_renderer renderer,
    const struct pl_frame *source,const void *metadata,size_t bytes,
    double pts,double el_pts,pl_tex target,const struct pl_hook *finish,const int active_rows[2]);
#ifdef __cplusplus
}
#endif
#endif
