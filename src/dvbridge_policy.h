/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef DVBRIDGE_POLICY_H
#define DVBRIDGE_POLICY_H
#include <stdbool.h>
#include <stdint.h>
#include <libplacebo/cb1_processing.h>
#ifdef __cplusplus
extern "C" {
#endif

enum dvbridge_mode {
    DVBRIDGE_MODE_DISABLED, DVBRIDGE_MODE_STANDARD, DVBRIDGE_MODE_HDR10_BASIC,
    DVBRIDGE_MODE_HDR10_EXPERT, DVBRIDGE_MODE_ENHANCED_DV,
    DVBRIDGE_MODE_MASTER_REFERENCE = 5, DVBRIDGE_MODE_HDR10PLUS = 6,
    DVBRIDGE_MODE_SDR = 7, DVBRIDGE_MODE_PLAYER_LED = 8,
    DVBRIDGE_MODE_REFERENCE_COMPACT = 9, DVBRIDGE_MODE_COUNT
};
static inline bool dvbridge_mode_native_reference(int mode)
{
    return mode==DVBRIDGE_MODE_MASTER_REFERENCE || mode==DVBRIDGE_MODE_REFERENCE_COMPACT;
}
enum dvbridge_panel { DVBRIDGE_PANEL_UNSET, DVBRIDGE_PANEL_OLED, DVBRIDGE_PANEL_LCD };
enum dvbridge_gamut {
    DVBRIDGE_GAMUT_UNSET, DVBRIDGE_GAMUT_BT709, DVBRIDGE_GAMUT_P3_D65, DVBRIDGE_GAMUT_BT2020
};
struct dvbridge_tv_profile {
    double peak_nits;
    enum dvbridge_panel panel;
    enum dvbridge_gamut gamut;
};
#define DVBRIDGE_SDR_POLICY_API 1
enum dvbridge_sdr_preset { DVBRIDGE_SDR_REFERENCE, DVBRIDGE_SDR_BRIGHT, DVBRIDGE_SDR_CUSTOM };
struct dvbridge_sdr_profile {
    enum dvbridge_sdr_preset preset;
    double peak_nits, gamma, black_nits; /* Custom only; presets have fixed values. */
    enum dvbridge_gamut gamut; /* Unset retains BT.709 for existing callers. */
};
/* Dolby EDID v1/v2 report RGB chromaticities in steps of 1/256.
 * The rows are the rounded standard Display P3 and BT.2020 primaries. */
static inline enum dvbridge_gamut dvbridge_lldv_trim_gamut(const double reported_xy[6])
{
    static const uint8_t rgb[][6] = {
        {174, 82, 68, 177, 38, 15},
        {181, 75, 44, 204, 34, 12},
    };
    static const enum dvbridge_gamut gamuts[] = {DVBRIDGE_GAMUT_P3_D65, DVBRIDGE_GAMUT_BT2020};

    for (unsigned i = 0; i < sizeof(rgb) / sizeof(rgb[0]); ++i) {
        bool matches = true;
        for (unsigned j = 0; j < 6; ++j)
            matches &= reported_xy[j] == rgb[i][j] / 256.0;
        if (matches)
            return gamuts[i];
    }
    return DVBRIDGE_GAMUT_UNSET;
}
bool dvbridge_sdr_target(const struct dvbridge_sdr_profile *profile,
    double *peak_nits, double *gamma, double *black_nits);
enum dvbridge_adaptive_variant {
    DVBRIDGE_ADAPTIVE_A, DVBRIDGE_ADAPTIVE_B_FP32, DVBRIDGE_ADAPTIVE_B_FP16
};
/* Plain value snapshots. Validation neither mutates them nor enables rendering. */
struct dvbridge_policy {
    uint64_t revision;
    enum dvbridge_mode mode;
    struct dvbridge_tv_profile tv;
    enum dvbridge_adaptive_variant adaptive;
    bool master_ipt;
    /* Expert only; other modes do not consume display-black calibration. */
    double expert_black_nits;
    /* Known scanout grid reserves the film ceiling before GUI composition.
     * Zero requests a floating PQ intermediate, with no transport-grid claim. */
    unsigned expert_output_bits;
    bool expert_output_limited;
    struct dvbridge_sdr_profile sdr;
    /* Player-led only. RGB xy after EDID quantization correction, with D65. */
    uint64_t lldv_edid_generation;
    unsigned lldv_edid_version;
    enum dvbridge_gamut lldv_trim_gamut; /* Exact standard match on the reported EDID grid. */
    double lldv_primaries[6];
    double lldv_reported_primaries[6]; /* Unfitted Dolby EDID RGB xy, for trim matching. */
};
/* Immutable original source -> display luminance in cd/m2. SDR source
 * coordinates use 100 nits for white. An empty curve selects circuit default. */
#define DVBRIDGE_CURVE_MAX_POINTS 16
struct dvbridge_curve_point { float source_nits, output_nits; };
struct dvbridge_curve_config {
    uint64_t revision;
    bool source_hdr, output_hdr10;
    float target_nits, sdr_white_nits;
    unsigned num_points;
    struct dvbridge_curve_point points[DVBRIDGE_CURVE_MAX_POINTS];
    float sdr_gamma, black_nits; /* Zero gamma selects 2.4. */
    enum dvbridge_gamut gamut; /* Unset follows the selected circuit. */
    uint64_t profile_id, profile_revision; /* Opaque presentation receipt; not used in rendering. */
    struct pl_cb1_processing processing;
    float processing_target_nits; /* Explicit creative mastering target; zero follows output target. */
    bool conversion_preset; /* Owner of the conversion and its output target. */
    struct pl_cb1_compressor compressor; /* Optional replacement for the HDR-to-SDR mapper. */
    struct pl_cb1_hdr_mapping hdr_mapping; /* Authored peak is separate from the transport target. */
    bool adjust_dv_metadata; /* Opt in to authored adaptation on eligible Reference routes. */
    struct dvbridge_tv_profile adaptive_display; /* Gamut and panel for the authored plan. */
    /* Stable DTM history identity supplied by the player. Zero uses revision. */
    uint64_t dynamic_revision;
    /* Visible rectangle in the reconstructed source raster; zero is full.
     * Player-led renders the native picture before the display fit. */
    float dynamic_source_crop[4];
};
bool dvbridge_curve_validate(const struct dvbridge_curve_config *config);
/* Render-time scalar guards; GPU cache validates LUT samples at revision changes. */
bool dvbridge_curve_controls_validate(const struct dvbridge_curve_config *config);
static inline bool dvbridge_curve_active(const struct dvbridge_curve_config *c)
{
    return c && (c->conversion_preset || c->hdr_mapping.target_peak || c->num_points || pl_cb1_processing_active(&c->processing));
}

struct dvbridge_identity { uint64_t stream, picture, revision; };
enum dvbridge_policy_status {
    DVBRIDGE_POLICY_VALID, DVBRIDGE_POLICY_INVALID_VALUE, DVBRIDGE_POLICY_TV_PROFILE_REQUIRED
};
/* All-zero TV fields mean unset; a partial profile is never valid.
 * Zero peak with explicit panel and gamut is invalid, not a complete profile. */
enum dvbridge_policy_status dvbridge_policy_validate(const struct dvbridge_policy *policy);
bool dvbridge_identity_equal(const struct dvbridge_identity *a, const struct dvbridge_identity *b);

#ifdef __cplusplus
}
#endif
#endif
