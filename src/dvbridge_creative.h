/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef DVBRIDGE_CREATIVE_H
#define DVBRIDGE_CREATIVE_H
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <libplacebo/colorspace.h>
#include "cb1_cmv40.h"
#include "dvbridge_policy.h"
#ifdef __cplusplus
extern "C" {
#endif

enum dvbridge_creative_status {
    DVBRIDGE_CREATIVE_INVALID, DVBRIDGE_CREATIVE_UNSUPPORTED,
    DVBRIDGE_CREATIVE_NEUTRAL, DVBRIDGE_CREATIVE_READY
};
enum dvbridge_creative_backend {
    DVBRIDGE_CREATIVE_NONE, DVBRIDGE_CREATIVE_CM29,
    DVBRIDGE_CREATIVE_CM29_COMPATIBILITY, DVBRIDGE_CREATIVE_PRESERVE_CM4,
    DVBRIDGE_CREATIVE_CM4 /* Independent scalar/spatial contract. */
};
enum dvbridge_creative_reason {
    DVBRIDGE_CREATIVE_OK, DVBRIDGE_CREATIVE_NO_ANCHOR,
    DVBRIDGE_CREATIVE_CM4_EDIT_UNQUALIFIED, DVBRIDGE_CREATIVE_CM4_RENDER_PARTIAL,
    DVBRIDGE_CREATIVE_SPATIAL_UNQUALIFIED, DVBRIDGE_CREATIVE_DETAIL_NO_COMPRESSION,
    DVBRIDGE_CREATIVE_EDIT_NOT_REPRESENTABLE, DVBRIDGE_CREATIVE_EDIT_TARGET_UNRESOLVED,
    DVBRIDGE_CREATIVE_MASTERING_UNSUPPORTED, DVBRIDGE_CREATIVE_MASTERING_INCONSISTENT,
    DVBRIDGE_CREATIVE_STATIC_MISSING_L1, DVBRIDGE_CREATIVE_STATIC_UNUSABLE_L1
};
enum dvbridge_cm4_target_origin {
    DVBRIDGE_CM4_PRESET, DVBRIDGE_CM4_CUSTOM, DVBRIDGE_CM4_MANUAL
};
enum dvbridge_cm4_target_status {
    DVBRIDGE_CM4_NO_CONTROLS, DVBRIDGE_CM4_TARGETS_RESOLVED,
    DVBRIDGE_CM4_UNKNOWN_TARGET, DVBRIDGE_CM4_INCOMPATIBLE_TARGETS
};
enum dvbridge_cm4_presence {
    DVBRIDGE_CM4_PRIMARY=1u, DVBRIDGE_CM4_MID_CONTRAST=2u,
    DVBRIDGE_CM4_CLIP_TRIM=4u, DVBRIDGE_CM4_SATURATION=8u,
    DVBRIDGE_CM4_HUE=16u
};
struct dvbridge_cm4_target {
    uint8_t display_index;
    uint16_t min_pq, max_pq;
    uint16_t preset_nits; /* Avoid a 12-bit PQ round trip for nominal grades. */
    struct pl_raw_primaries primaries;
    enum pl_color_transfer transfer;
    enum dvbridge_cm4_target_origin origin;
    bool min_pq_present; /* Preset/manual black level is not inferred. */
};
struct dvbridge_cm4_controls {
    uint16_t primary[6]; /* Slope, offset, power, chroma, saturation, ms. */
    uint16_t mid_contrast, clip_trim;
    uint8_t saturation[6], hue[6];
    uint32_t present_fields;
};
struct dvbridge_cm4_anchor {
    struct dvbridge_cm4_target target;
    struct dvbridge_cm4_controls controls;
    bool present;
};
#define DVBRIDGE_CM4_SCALAR_API 1
struct dvbridge_creative_coverage {
    uint32_t present, applied, preserved, edited, one_anchor;
};
#define DVBRIDGE_CM4_ALGORITHM "cb1-cm4-v1"
#define DVBRIDGE_DV_ENHANCED_ALGORITHM "cb1-dve-v7"
struct dvbridge_creative_edit_report {
    enum dvbridge_creative_status status;
    enum dvbridge_creative_reason reason;
    struct dvbridge_creative_coverage l2_coverage, l8_coverage;
    double maximum_pq_error, maximum_relative_chroma_error, maximum_hue_error;
    /* Worst normalized search score; acceptance also checks chroma/hue guards. */
    double reference_error_before, reference_error_after;
    uint32_t candidate_evaluations;
    uint64_t fit_ns;
    bool cache_hit;
};
/* Decoded multipliers, absolute-linear basis and bounded signed adjustments. */
struct dvbridge_cm4_coefficients {
    double peak_nits, sop[3], chroma_base, saturation_gain, mid_exponent;
    double saturation_radius, saturation_limit; /* Master Ct/Cp radius and display/master ratio. */
    double mid_bias; /* Signed scene-PQ derivative, interpolated before the tone LUT. */
    double clip_strength, detail_mix, secondary_gain[6], secondary_rotation[6];
    double luma[3], hue_centres[6], rgb_to_lms[9], lms_to_rgb[9];
    uint32_t present, one_anchor;
    bool player_led; /* Only LLDV applies the saturation-dependent colour trim. */
};
#define DVBRIDGE_L2_DETAIL_API 1
enum dvbridge_detail_state {
    DVBRIDGE_DETAIL_ABSENT, DVBRIDGE_DETAIL_SENTINEL,
    DVBRIDGE_DETAIL_NUMERIC, DVBRIDGE_DETAIL_UNRESOLVED
};
/* The resolver records the authored L2 words for both player-led outputs.
 * NUMERIC resolves a code, not a native strength; SENTINEL retains -1.
 * Endpoints are real selected anchors only, never a synthesized master. */
struct dvbridge_l2_detail {
    enum dvbridge_detail_state state;
    uint8_t level, num_anchors;
    int16_t codes[2];
    uint16_t target_pq[2];
    double upper_weight, code; /* Independent CB1 PQ interpolation, if NUMERIC. */
    bool executed; /* Set by the renderer only after the L2 detail pass succeeds. */
};
struct dvbridge_creative_plan {
    enum dvbridge_creative_status status;
    enum dvbridge_creative_backend backend;
    enum dvbridge_creative_reason reason;
    struct dvbridge_policy policy;
    float curve_mean_pq; /* Normalized L1 + L3 before bounding the L8 interval. */
    uint16_t analysis[3]; /* Effective L1 min,max,avg, with L3 applied once. */
    double target_pq, master_pq, codes[5]; /* SOP, chroma, saturation, 12-bit code domain. */
    struct pl_raw_primaries mastering_primaries;
    uint32_t applied_levels, preserved_levels;
    uint64_t source_hash;
    size_t source_bytes;
    bool cm4, l1_present, l3_present, anchor_present, mastering_primaries_present;
    bool analysis_valid; /* Effective L1 is usable, including an all-zero scene. */
    bool player_led; /* Display curve, distinct from offline CM4 and HDR10+ analysis. */
    bool authored_cm4_analysis; /* Excludes synthetic Auto 2 / Always carrier blocks. */
    struct dvbridge_cm4_anchor cm4_lower, cm4_upper;
    struct dvbridge_cm4_target cm4_output;
    enum dvbridge_cm4_target_status cm4_targets;
    double cm4_weight; /* Bounded PQ distance between matching target anchors. */
    double cm4_colour[2]; /* Signed L8 Chroma Weight and Saturation Gain, independent of SOP. */
    bool cm4_colour_resolved;
    struct dvbridge_creative_coverage l2_coverage, l8_coverage;
    struct dvbridge_l2_detail l2_detail; /* Expert only; other modes retain zero. */
    enum cb1_cmv40_status cmv40_status; /* Offline player-led metadata decision. */
    double cm4_scene_radius,cm4_scene_limit; /* Native CM4 scene, zero before tone planning. */
};
enum dvbridge_creative_status dvbridge_creative_resolve(struct dvbridge_creative_plan *out,
    const void *metadata, size_t bytes, const struct dvbridge_policy *policy);
/* A display curve can floor an adjusted scene minimum without dropping its mean and peak. */
enum dvbridge_creative_status dvbridge_creative_resolve_display_curve(struct dvbridge_creative_plan *out,
    const void *metadata, size_t bytes, const struct dvbridge_policy *policy,bool disable_l2);
/* Output is a new av_malloc buffer. Caller releases it with av_free. */
enum dvbridge_creative_status dvbridge_creative_edit(void **output, size_t *output_bytes,
    const void *metadata, size_t bytes, const struct dvbridge_creative_plan *plan,
    struct dvbridge_creative_edit_report *report);
double dvbridge_creative_scene_weight(const struct dvbridge_creative_plan *plan);
/* Trim-only scalar reference, absolute linear nits before output gamut mapping. */
bool dvbridge_creative_trim_rgb(const struct dvbridge_creative_plan *plan,
    const double input[3], double output[3]);
bool dvbridge_creative_cm4_coefficients(struct dvbridge_cm4_coefficients *out,
    const struct dvbridge_creative_plan *plan);
/* Internal decoded-coefficient sampler; coefficients come from the resolver. */
/* Linear nits, BT.2020 before mapping and display RGB after mapping. */
bool dvbridge_creative_cm4_apply_source(const struct dvbridge_cm4_coefficients *,
    const double source[3],const double input[3],double out[3]);
bool dvbridge_creative_cm4_apply(const struct dvbridge_cm4_coefficients *, const double[3], double[3]);
bool dvbridge_hdr10plus_trims_neutral(const void *metadata,size_t bytes);
bool dvbridge_creative_cm4_trim_rgb(const struct dvbridge_creative_plan *plan,
    const double input[3], double output[3]);
#ifdef __cplusplus
}
#endif
#endif
