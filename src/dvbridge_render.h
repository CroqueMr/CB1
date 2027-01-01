/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef DVBRIDGE_RENDER_H
#define DVBRIDGE_RENDER_H
#include <libplacebo/renderer.h>
#include "dvbridge_core.h"
#include "dvbridge_placebo.h"
#include "dvbridge_creative.h"
#include "cb1_master_reference.h"
#include "cb1_cmv40.h"
#include "cb1_hdr10_ai.h"
struct dvbridge_renderer;
struct dvbridge_native_overlay;

#define CB1_SDR_EXPANSION_API 3
/* Decoder epoch identifies actual seeks, independently of renderer redraw revisions. */
void dvbridge_renderer_set_sdr_source_epoch(struct dvbridge_renderer *renderer,uint64_t epoch);
bool dvbridge_renderer_supports_sdr_expansion(struct dvbridge_renderer *renderer, bool dolby_vision);
/* Prepare SDR once at source size, in display-referred PQ BT.2020. On PENDING,
 * retry the same identity/PTS with its source. NULL polls an already queued
 * identity. Outputs are written on READY.
 * The PQ texture is borrowed until another identity is prepared on this GPU
 * context. Submit consumers before then and retain imported planes until the
 * conversion's GPU use has retired. TV-led uses the existing Standard packer. */
enum cb1_ai_status dvbridge_prepare_sdr_expansion(struct dvbridge_renderer *renderer,
    const struct dvbridge_identity *id, const struct pl_frame *source, double pts,
    bool dolby_vision, struct pl_frame *pq, struct cb1_ai_result *description);
enum cb1_ai_status dvbridge_prepare_sdr_expansion_curve(struct dvbridge_renderer *renderer,
    const struct dvbridge_identity *id, const struct pl_frame *source, double pts,
    bool dolby_vision, struct pl_frame *pq, struct cb1_ai_result *description,
    const struct dvbridge_curve_config *profile);
/* Compose-ready HDR10. Full-raster identity writes straight into the PQ GUI backing. */
bool dvbridge_render_sdr_hdr10(struct dvbridge_renderer *renderer, const struct dvbridge_policy *policy,
    const struct dvbridge_identity *id, const struct pl_frame *source, double pts,
    struct dvbridge_geometry geometry);
bool dvbridge_render_sdr_hdr10_curve(struct dvbridge_renderer *renderer, const struct dvbridge_policy *policy,
    const struct dvbridge_identity *id, const struct pl_frame *source, double pts,
    struct dvbridge_geometry geometry, const struct dvbridge_curve_config *profile);
/* Fit the matching prepared HDR10 picture for existing resolve/commit calls. */
bool dvbridge_render_expanded_hdr10(struct dvbridge_renderer *renderer,
    const struct dvbridge_policy *policy, const struct dvbridge_identity *id,
    struct dvbridge_geometry geometry);

#define DVBRIDGE_L2_TRIMS_API 1
/* Next-picture Standard/Master metadata and offline player-led mapping.
 * Reconstruction still consumes the original metadata. Adaptive/AI clears it. */
void dvbridge_renderer_set_l2_trims_disabled(struct dvbridge_renderer *renderer,bool disabled);
#define DVBRIDGE_CMV40_API 1
void dvbridge_renderer_set_cmv40(struct dvbridge_renderer *renderer,const struct cb1_cmv40_options *options);
enum cb1_cmv40_status dvbridge_renderer_cmv40_status(const struct dvbridge_renderer *renderer);
#define DVBRIDGE_SPATIAL_API 3
enum dvbridge_spatial_domain {
    DVBRIDGE_SPATIAL_COLOR, DVBRIDGE_SPATIAL_DOVI_CARRIER,
    /* A player selecting hardware bilinear may return the input unchanged
     * to sample it once in the display output pass. */
    DVBRIDGE_SPATIAL_DISPLAY_LINEAR,
};
/* Synchronous final fitting of an already processed, single-plane picture.
 * The player owns its native filter and the returned texture. Keep both alive
 * through the renderer's existing last-use fence; never pass packed DV bytes.
 * Master and display-linear frames require 32 bits/channel, others at least 16.
 * Failure rejects this picture, without a second scaler or implicit retry. */
typedef bool (*dvbridge_spatial_fit)(void *priv,const struct pl_frame *source,
    const struct pl_frame *target,struct pl_frame *fitted,enum dvbridge_spatial_domain domain);
void dvbridge_renderer_set_spatial_fit(struct dvbridge_renderer *renderer,
    dvbridge_spatial_fit fit,void *priv);

enum cb1_master_status dvbridge_render_master_reference_ipt(struct dvbridge_renderer *renderer,
    const struct pl_frame *source,const void *metadata,size_t bytes,double pts,double el_pts,
    struct dvbridge_geometry geometry,pl_tex target,bool flip_y,
    const struct dvbridge_native_overlay *overlay);
enum cb1_master_status dvbridge_render_master_reference(struct dvbridge_renderer *renderer,
    const struct pl_frame *source,const void *metadata,size_t bytes,double pts,double el_pts,
    struct dvbridge_geometry geometry,pl_tex target,bool flip_y,
    const struct dvbridge_native_overlay *overlay);
enum cb1_master_status dvbridge_render_reference_compact(struct dvbridge_renderer *renderer,
    const struct pl_frame *source,const void *metadata,size_t bytes,double pts,double el_pts,
    struct dvbridge_geometry geometry,pl_tex target,bool flip_y,
    const struct dvbridge_native_overlay *overlay);
void dvbridge_renderer_set_reference_el_source(struct dvbridge_renderer *renderer,
    const struct cb1_master_el_source *el);
/* Offline source-size RGBA32F. RGB is linear in the target gamut, with
 * 1.0 at policy->tv.peak_nits. L5 masks the source raster without changing
 * its size or placement. Pixels and applied metadata are usable only on
 * CB1_MASTER_READY. CM4 and L2 options affect mapping only. Use a dedicated
 * renderer and reset it after a GPU failure. */
enum cb1_master_status dvbridge_render_player_led(struct dvbridge_renderer *renderer,
    const struct dvbridge_policy *policy,const struct pl_frame *source,
    const void *metadata,size_t bytes,double pts,double el_pts,pl_tex target,
    struct dvbridge_creative_plan *applied);
/* As above, with a full-raster SDR GUI in Kodi framebuffer orientation.
 * The caller retains the borrowed GUI and EOTF textures until GPU completion.
 * The GUI is composed in display-linear RGB before HDMI packing. */
enum cb1_master_status dvbridge_render_player_led_gui(struct dvbridge_renderer *renderer,
    const struct dvbridge_policy *policy,const struct pl_frame *source,const void *metadata,
    size_t bytes,double pts,double el_pts,pl_tex target,const struct dvbridge_native_overlay *gui,
    struct dvbridge_creative_plan *applied);
/* The same full-raster render to a coherent RGBA32F host buffer.
 * scratch is a 4K RGBA8 render target. The caller fences before reading host. */
enum cb1_master_status dvbridge_render_player_led_host(struct dvbridge_renderer *renderer,
    const struct dvbridge_policy *policy,const struct pl_frame *source,const void *metadata,
    size_t bytes,double pts,double el_pts,pl_tex scratch,pl_buf host,struct dvbridge_creative_plan *applied,
    unsigned active_rows[2]);
/* Derive a grading mask from this decoded base layer only. Call after import
 * for a profiled picture with L5 disabled. No aspect-ratio or previous-frame guess. */
bool dvbridge_profile_picture_area(struct dvbridge_renderer *r, const struct pl_frame *source,
    const void *metadata, size_t bytes, struct dvbridge_geometry *geometry);
/* Resolve an unambiguous local matte for DV input on either player-led carrier.
 * Keep the authored metadata and the user's L5 setting untouched. */
void dvbridge_lldv_picture_area(struct dvbridge_renderer *r, const struct dvbridge_identity *id,
    const struct pl_frame *source, const void *metadata, size_t bytes, struct dvbridge_geometry *g);
/* The linear render precedes fitting. Only source-grid policy and protection
 * are inherited from picture, never placement in the final HDMI raster. */
enum cb1_master_status dvbridge_render_player_led_frame(struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy,const struct pl_frame *source,const void *metadata,
    size_t bytes,double pts,double el_pts,pl_tex target,pl_buf host,struct dvbridge_creative_plan *applied,
    unsigned rendered_rows[2],const struct dvbridge_native_overlay *gui,
    const struct dvbridge_curve_config *config,const struct dvbridge_geometry *picture);
/* Optional HDR luminance correction after creative trims, still before HDMI
 * encoding and Kodi GUI composition. Requires an admitted EDID target. */
enum cb1_master_status dvbridge_render_player_led_curve(struct dvbridge_renderer *renderer,
    const struct dvbridge_policy *policy,const struct pl_frame *source,const void *metadata,
    size_t bytes,double pts,double el_pts,pl_tex target,struct dvbridge_creative_plan *applied,
    const struct dvbridge_curve_config *curve);
enum cb1_master_status dvbridge_render_player_led_gui_curve(struct dvbridge_renderer *renderer,
    const struct dvbridge_policy *policy,const struct pl_frame *source,const void *metadata,
    size_t bytes,double pts,double el_pts,pl_tex target,const struct dvbridge_native_overlay *gui,
    struct dvbridge_creative_plan *applied,const struct dvbridge_curve_config *curve);
enum cb1_master_status dvbridge_render_player_led_host_curve(struct dvbridge_renderer *renderer,
    const struct dvbridge_policy *policy,const struct pl_frame *source,const void *metadata,
    size_t bytes,double pts,double el_pts,pl_tex scratch,pl_buf host,struct dvbridge_creative_plan *applied,
    unsigned active_rows[2],const struct dvbridge_native_overlay *gui,
    const struct dvbridge_curve_config *curve);
/* Fit the linear movie into the final raster, returning source on identity.
 * The caller owns the optional fitted texture. */
/* Map an ordinary source once to the EDID target, producing display-linear
 * RGB relative to target peak for the existing LLDV packer. */
bool dvbridge_render_player_led_source(struct dvbridge_renderer *renderer,
    const struct dvbridge_policy *policy,const struct pl_frame *source,pl_tex target,
    const struct dvbridge_native_overlay *gui);
/* Keep display ownership and transport identical for a rendered profile. */
bool dvbridge_render_player_led_source_curve(struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy,const struct pl_frame *source,pl_tex target,
    const struct dvbridge_native_overlay *gui,const struct dvbridge_curve_config *config,
    uint64_t stream,double pts);

pl_tex dvbridge_fit_player_led(struct dvbridge_renderer *renderer, pl_tex source,
    pl_tex *fitted, struct dvbridge_geometry geometry);
/* Fit a decoded DV frame with the same metadata and profile used to render it. */
/* For a converted source pass NULL, 0 for the RPU and retain its policy and profile. */
pl_tex dvbridge_fit_player_led_frame(struct dvbridge_renderer *renderer, pl_tex source,
    pl_tex *fitted, struct dvbridge_geometry geometry,const void *metadata,size_t bytes,
    const struct dvbridge_policy *policy,const struct dvbridge_curve_config *config);
/* Offline byte carrier. The input must be the successful linear mapping for
 * this policy, fitted to the final even-width raster. The output is a separate
 * linear RGBA8 texture with 12-bit fields and 10 or 12 useful bits. Both
 * surfaces are GLES 2D textures on the renderer's current context. GLES
 * 3.1 with an immutable carrier allows paired compute packing. No RPU,
 * presentation state or HDMI signalling is generated. Use only on success. */
bool dvbridge_resolve_player_led_rgb10(struct dvbridge_renderer *renderer,
    const struct dvbridge_policy *policy, pl_tex linear, pl_tex rgb10, bool flip_y);

bool dvbridge_pack_player_led_422(struct dvbridge_renderer *renderer,
    const struct dvbridge_policy *policy, pl_tex linear, pl_tex carrier,
    unsigned bits, bool flip_y);
#define CB1_AI_OVERLAY_API 1
#define CB1_HDR10_AI_RENDER_API 1
/* Before requesting packed output, keep unsupported fits on the RGB route. */
bool dvbridge_renderer_can_fit_hdr10_rows(const struct dvbridge_renderer *renderer,
    const struct pl_frame *source,struct dvbridge_geometry geometry);
/* Borrowed intermediate. DV preparation may still need its existing poll;
 * resolve and successful presentation remain separate from this call. */
pl_tex dvbridge_render_hdr10_ai_rgb(struct dvbridge_renderer *renderer,
    const struct dvbridge_policy *policy,const struct cb1_ai_result *prediction,
    const struct pl_frame *source,const struct dvbridge_geometry *geometry);
/* Standard-AI and Enhanced-AI transport. Standard retains its geometry rules.
 * The target/FBO pair is the caller's
 * existing resolve ownership assertion; false can follow GPU submission.
 * Retain source imports and poll normal retirement before RGB fallback. */
bool dvbridge_render_hdr10_ai_packed(struct dvbridge_renderer *renderer,
    const struct dvbridge_policy *policy,const struct cb1_ai_result *prediction,
    const struct pl_frame *source,const struct dvbridge_geometry *geometry,
    pl_tex target,unsigned framebuffer,bool flip_y);
/* Final AI composition only; GUI never enters metadata analysis. */
bool dvbridge_render_hdr10_ai_packed_overlay(struct dvbridge_renderer *renderer,
    const struct dvbridge_policy *policy,const struct cb1_ai_result *prediction,
    const struct pl_frame *source,const struct dvbridge_geometry *geometry,
    pl_tex target,unsigned framebuffer,bool flip_y,const struct dvbridge_native_overlay *overlay);
struct dvbridge_retirement_owner;
#define DVBRIDGE_CM4_GPU_API 1
/* Trim-only shader in linear 203-nit units. The caller retains the shader. */
bool dvbridge_creative_cm4_shader(pl_shader shader,const struct dvbridge_cm4_coefficients *coefficients);
#define DVBRIDGE_DV_POLICY_API 9
enum dvbridge_output_generation { DVBRIDGE_ETSI_LEGACY_LITERAL=1, DVBRIDGE_SOURCE_METADATA=2,
    DVBRIDGE_RECONSTRUCTED_ENHANCED=3 };
struct dvbridge_dv_policy_snapshot {
    struct dvbridge_identity identity;
    struct dvbridge_policy policy;
    unsigned source_cm_version;
    enum dvbridge_output_generation output_generation;
    struct pl_color_space nominal_target, container;
    struct dvbridge_geometry geometry;
    double nominal_max_nits, statistics[3]; /* Analysis-model domain; zero for source-metadata output. */
    double raw_statistics[3];
    float raw_sum;
    uint32_t sample_count;
    uint16_t l1[3], source_pq[2]; /* Source min,max,avg; original mastering envelope. */
    unsigned margins[4], max_cll, max_fall;
    bool measured, fel_reconstructed, resolved;
    pl_tex final_target; /* Non-owning historical identity token after commit. */
    unsigned final_framebuffer; /* Captured matching-context authority, not an owned GL object. */
    struct dvbridge_creative_plan creative;
    struct dvbridge_creative_edit_report creative_edit;
    /* Shared pixel expansion; identity reasons are distinct from measured output. */
    const char *pixel_algorithm, *analysis_model;
    unsigned expansion_reason, guidance_family;
    double source_reference_nits, display_reference_nits;
};
struct dvbridge_dv_policy_output {
    struct dvbridge_dv_policy_snapshot value;
    const void *output_metadata;
    size_t bytes;
    const struct dvbridge_candidate *candidate;
    pl_tex intermediate; /* May be source-sized; use the RGB accessor for a 4K consumer. */
    uint64_t resolve_serial;
};
/* Materialize output-sized PQ only for an RGB consumer. Borrowed until cancel. */
pl_tex dvbridge_render_dv_policy_rgb(struct dvbridge_renderer *renderer);
enum dvbridge_dv_policy_status {
    DVBRIDGE_DV_FAILED, DVBRIDGE_DV_UNSUPPORTED, DVBRIDGE_DV_BUSY,
    DVBRIDGE_DV_PENDING, DVBRIDGE_DV_READY, DVBRIDGE_DV_IDLE
};
/* Borrowed GPU/context must stay usable/current until owner destroy succeeds.
 * Exactly one attached renderer or detached retirement lease. No context refcount.
 * Caller independently retains decoder imports and display-in-flight targets. */
struct dvbridge_retirement_owner *dvbridge_retirement_owner_create(pl_gpu gpu);
struct dvbridge_renderer *dvbridge_renderer_create_with_owner(struct dvbridge_retirement_owner *owner);
enum dvbridge_dv_policy_status dvbridge_retirement_owner_poll(struct dvbridge_retirement_owner *owner);
bool dvbridge_retirement_owner_destroy(struct dvbridge_retirement_owner **owner);
#define DVBRIDGE_HDR10_POLICY_API 4
#define DVBRIDGE_HDR10_DIRECT_API 1
struct dvbridge_hdr10_policy_output {
    struct dvbridge_identity identity;
    struct dvbridge_policy policy;
    struct pl_color_space nominal_target;
    struct pl_color_space container;
    struct dvbridge_hdr10_metadata hdr10;
    struct dvbridge_geometry geometry;
    struct dvbridge_creative_plan creative;
    bool fel_reconstructed;
    bool resolved;
    bool l2_bypassed_by_profile;
    pl_tex final_target; /* Borrowed caller-owned target; historical token after commit. */
};
struct dvbridge_renderer *dvbridge_renderer_create(pl_gpu gpu);
void dvbridge_renderer_destroy(struct dvbridge_renderer *renderer);
bool dvbridge_renderer_begin_studio_analyzer(struct dvbridge_renderer *r,
    const struct dvbridge_identity *id);
bool dvbridge_renderer_finish_studio_analyzer(struct dvbridge_renderer *r, bool presented);
bool dvbridge_renderer_read_studio_analyzer(struct dvbridge_renderer *r,
    struct dvbridge_identity *id, uint32_t *words, size_t count);
void dvbridge_renderer_begin_studio_peak(struct dvbridge_renderer *r, const struct dvbridge_identity *id);
void dvbridge_renderer_begin_studio_peak_for_domain(struct dvbridge_renderer *r,
    const struct dvbridge_identity *id, bool source);
bool dvbridge_renderer_read_studio_peak(struct dvbridge_renderer *r, const struct dvbridge_identity *id, float *nits);
bool dvbridge_renderer_studio_dynamic_peak(const struct dvbridge_renderer *r, float *scene, float *fallback, float *average);
bool dvbridge_renderer_read_studio_source_peak(struct dvbridge_renderer *r, const struct dvbridge_identity *id, float *nits);
bool dvbridge_renderer_read_studio_output_peak(struct dvbridge_renderer *r, const struct dvbridge_identity *id, float *nits);
void dvbridge_renderer_reset(struct dvbridge_renderer *renderer);
#define CB1_OPTIMIZED_DV_API 1
/* Select the next picture's DV composition. Default false; HDR10 is unchanged. */
void dvbridge_renderer_set_optimized_dv(struct dvbridge_renderer *renderer, bool enabled);
#define CB1_FEL_FILTER_API 2
enum dvbridge_fel_filter {
    DVBRIDGE_FEL_DEFAULT, DVBRIDGE_FEL_BILINEAR, DVBRIDGE_FEL_REFERENCE
};
/* Next-picture EL interpolation only. Master always retains its exact filter. */
void dvbridge_renderer_set_fel_filter(struct dvbridge_renderer *renderer, enum dvbridge_fel_filter filter);

#define CB1_PROCESSING_OPTIMIZATIONS_API 1
void dvbridge_renderer_set_processing_optimizations(struct dvbridge_renderer *renderer, bool enabled);
#define CB1_OVERLAY_METADATA_API 2
/* Next picture: GUI or subtitles will be composed over it. Outgoing DV
 * metadata then reports a full-raster L5; see dvbridge_set_overlay_visible(). */
void dvbridge_renderer_set_overlay_visible(struct dvbridge_renderer *renderer, bool visible);
/* Composition and the outgoing L5 override can be selected independently. */
void dvbridge_renderer_set_overlay_visibility(struct dvbridge_renderer *renderer, bool visible,
                                              bool requires_full_raster);

/* Requires the renderer's current borrowed GL context. GPU requirements only;
 * source/TV policy, allocation success and HDMI admission are separate checks.
 * Disabled has no CB1 processing route and returns false, as do null/invalid inputs. */
bool dvbridge_renderer_supports_mode(struct dvbridge_renderer *renderer, enum dvbridge_mode mode);
/* AI Reference retains its analysis requirements; Enhanced also needs the dense executor. */
bool dvbridge_renderer_supports_hdr10_ai(struct dvbridge_renderer *renderer, enum dvbridge_mode mode);

/* Only the classified and graded picture contributes to the profile's peak. */
bool dvbridge_render_hdr10plus_probe(struct dvbridge_renderer *r, const struct pl_frame *source,
    const void *metadata, size_t bytes, double pts, double el_pts, struct dvbridge_geometry geometry);
void dvbridge_hdr10plus_probe_rejected(struct dvbridge_renderer *r);

/* Produces an intermediate PQ RGB image, not a scanout-ready DV frame. */
bool dvbridge_render_hdr10plus_rgb_curve(struct dvbridge_renderer *r, const struct pl_frame *source,
    const void *metadata, size_t bytes, double pts, double el_pts, struct dvbridge_geometry geometry,
    const struct dvbridge_curve_config *config);
bool dvbridge_render_rgb(struct dvbridge_renderer *renderer, const struct pl_frame *source,
                        const void *metadata, size_t bytes, double pts, double el_pts,
                        struct dvbridge_geometry geometry);
/* Apply per-picture L1 mapping to the fixed session target before overlays. */
bool dvbridge_render_hdr10_rgb(struct dvbridge_renderer *renderer,
                              const struct dvbridge_hdr10_session *session,
                              const struct pl_frame *source,
                              const void *metadata, size_t bytes, double pts, double el_pts,
                              struct dvbridge_geometry geometry);
/* Optional full-raster, overlay-free fast path. The caller owns an exact RGBA8
 * linear target; all other layouts keep the separate full-precision path. */
bool dvbridge_render_packed(struct dvbridge_renderer *renderer, const struct pl_frame *source,
                           const void *metadata, size_t bytes, double pts, double el_pts,
                           struct dvbridge_geometry geometry, pl_tex target, bool flip_y);
#define DVBRIDGE_NATIVE_OVERLAY_API 2
/* Borrowed Kodi subtitle texture and sRGB transfer LUTs. Row zero is the logical bottom;
 * rect is a clipped, even-x screen rectangle in top-down output coordinates.
 * An all-zero rectangle keeps the same shader ready without drawing a subtitle.
 * The caller retains textures until GPU completion. Video metadata is unchanged. */
struct dvbridge_native_overlay {
    pl_tex texture, degamma, pq;
    float rect[4];
    bool input_pq; /* Premultiplied BT.2020 PQ; LUTs remain bound but unused. */
    bool optimized; /* Share GUI work between neighboring lanes when supported. */
    bool sdr_premultiplied; /* Player-led SDR GUI stored as sRGB times coverage. */
};
bool dvbridge_render_packed_overlay(struct dvbridge_renderer *renderer,
    const struct pl_frame *source, const void *metadata, size_t bytes,
    double pts, double el_pts, struct dvbridge_geometry geometry,
    pl_tex target, bool flip_y, const struct dvbridge_native_overlay *overlay);
pl_tex dvbridge_render_texture(const struct dvbridge_renderer *renderer);
/* Quantize the composed PQ image without applying tone mapping again. */
bool dvbridge_render_hdr10(struct dvbridge_renderer *renderer, pl_tex target,
                          bool flip_y, bool limited, unsigned bits);
const struct dvbridge_candidate *dvbridge_render_candidate(const struct dvbridge_renderer *renderer);
/* Call only after successful presentation. Consumes one prepared frame. */
bool dvbridge_render_commit(struct dvbridge_renderer *renderer);

/* identity is the caller-verified BL/RPU/applicable EL tuple assertion, not an
 * independently inspectable source-origin tag. All times must be finite;
 * applicable EL must have exactly the same PTS. Explicit prepare always treats
 * original source because the exposed intermediate may have been composed.
 * Paused final-surface reuse is caller-owned, without another prepare. */
bool dvbridge_render_hdr10_policy_rgb(struct dvbridge_renderer *renderer,
    const struct dvbridge_policy *policy, const struct dvbridge_identity *identity,
    const struct pl_frame *source, const void *metadata, size_t bytes,
    double pts, double el_pts, struct dvbridge_geometry geometry);
/* Draw original SDR/PQ video to the caller-owned final RGB surface. Kodi
 * commits its identity only after this surface has actually been presented. */
bool dvbridge_render_curve(struct dvbridge_renderer *renderer,
    const struct dvbridge_curve_config *config, const struct dvbridge_identity *identity,
    const struct pl_frame *source, struct dvbridge_geometry geometry, pl_tex target,
    bool flip_y, bool limited, unsigned bits);
/* Stage full-range PQ for the guarded HDMI packer. Commit only the packed carrier. */
bool dvbridge_render_sdr_hdr10_422_prepare(struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy, const struct dvbridge_curve_config *c,
    const struct dvbridge_identity *id, const struct pl_frame *source, double pts,
    struct dvbridge_geometry geometry, unsigned bits);
/* Apply an optional correction while retaining the selected circuit's policy. */
bool dvbridge_render_circuit_curve(struct dvbridge_renderer *renderer,
    const struct dvbridge_policy *policy, const struct dvbridge_curve_config *config,
    const struct dvbridge_identity *identity, const struct pl_frame *source,
    double pts, struct dvbridge_geometry geometry, pl_tex target,
    bool flip_y, bool limited, unsigned bits);
/* Optional curve in the calibrated Dolby Vision -> HDR10 recipe.
 * Identity, target and input/output domains must match the active circuit. */
bool dvbridge_render_hdr10_policy_rgb_curve(struct dvbridge_renderer *renderer,
    const struct dvbridge_policy *policy, const struct dvbridge_identity *identity,
    const struct pl_frame *source, const void *metadata, size_t bytes,
    double pts, double el_pts, struct dvbridge_geometry geometry,
    const struct dvbridge_curve_config *curve);
bool dvbridge_render_hdr10_policy_direct_curve(struct dvbridge_renderer *renderer,
    const struct dvbridge_policy *policy, const struct dvbridge_identity *identity,
    const struct pl_frame *source, const void *metadata, size_t bytes,
    double pts, double el_pts, struct dvbridge_geometry geometry,
    pl_tex target, bool flip_y, bool limited, unsigned bits,
    const struct dvbridge_curve_config *curve);
/* Optional curve on Basic HDR10's fixed session target. */
bool dvbridge_render_hdr10_rgb_curve(struct dvbridge_renderer *renderer,
    const struct dvbridge_hdr10_session *session, const struct pl_frame *source,
    const void *metadata, size_t bytes, double pts, double el_pts,
    struct dvbridge_geometry geometry, const struct dvbridge_curve_config *curve);
bool dvbridge_render_hdr10_direct_curve(struct dvbridge_renderer *renderer,
    const struct dvbridge_hdr10_session *session, const struct pl_frame *source,
    const void *metadata, size_t bytes, double pts, double el_pts,
    struct dvbridge_geometry geometry, pl_tex target, bool flip_y, bool limited,
    unsigned bits, const struct dvbridge_curve_config *curve);
/* Sample neutral light with the SDR expansion mapping used by the renderer. */
float dvbridge_sample_sdr_expansion(float source_nits, float target_nits);
/* Sample neutral light with the default conversion's tone mapper and explicit
 * source mastering and output reference luminance. */
float dvbridge_sample_conversion(float source_nits, float source_peak,
                                 float output_peak, float output_black,
                                 float sdr_white, bool source_hdr);
/* Sample the editor's fixed neutral-light reference, in nits. */
float dvbridge_sample_luminance_curve(const struct dvbridge_curve_config *config,
                                     float source_nits, bool adjusted);
/* SDR shares the policy output/resolve/commit/cancel owner. Metadata absent:
 * original PQ HDR10/HDR10+; metadata present: original DV including required EL.
 * No HDR/DV output metadata is generated. Resolve accepts native 8..16-bit RGB. */
bool dvbridge_render_sdr_policy_rgb(struct dvbridge_renderer *renderer,
    const struct dvbridge_policy *policy,const struct dvbridge_identity *identity,
    const struct pl_frame *source,const void *metadata,size_t bytes,
    double pts,double el_pts,struct dvbridge_geometry geometry);
bool dvbridge_render_sdr_policy_resolve(struct dvbridge_renderer *renderer,
    pl_tex target,bool flip_y,bool limited,unsigned bits);
/* Original HDR10/Dolby source, existing SDR target, optional final mapper curve. */
bool dvbridge_render_sdr_policy_resolve_curve(struct dvbridge_renderer *renderer,
    pl_tex target,bool flip_y,bool limited,unsigned bits,const struct dvbridge_curve_config *curve);
bool dvbridge_render_sdr_policy_direct_curve(struct dvbridge_renderer *renderer,
    const struct dvbridge_policy *policy,const struct dvbridge_identity *identity,
    const struct pl_frame *source,const void *metadata,size_t bytes,
    double pts,double el_pts,struct dvbridge_geometry geometry,pl_tex target,
    bool flip_y,bool limited,unsigned bits,const struct dvbridge_curve_config *curve);
/* Read-only structural eligibility, not source provenance or retirement.
 * The native caller still owns the original-source binding and GPU lifetime. */
bool dvbridge_render_sdr_policy_direct_eligible(const struct dvbridge_renderer *renderer,
    const struct dvbridge_policy *policy,const struct dvbridge_identity *identity,
    const struct pl_frame *source,const void *metadata,size_t bytes,double pts,double el_pts,
    struct dvbridge_geometry geometry,pl_tex target,unsigned bits);
/* Raw-video final target path: render and quantize in one FP32-precision pass.
 * Basic session and Expert policy remain separate mapping contracts. */
bool dvbridge_render_hdr10_direct(struct dvbridge_renderer *renderer,
    const struct dvbridge_hdr10_session *session,const struct pl_frame *source,
    const void *metadata,size_t bytes,double pts,double el_pts,
    struct dvbridge_geometry geometry,pl_tex target,bool flip_y,bool limited,unsigned bits);
bool dvbridge_render_hdr10_policy_direct(struct dvbridge_renderer *renderer,
    const struct dvbridge_policy *policy,const struct dvbridge_identity *identity,
    const struct pl_frame *source,const void *metadata,size_t bytes,double pts,double el_pts,
    struct dvbridge_geometry geometry,pl_tex target,bool flip_y,bool limited,unsigned bits);
const struct dvbridge_hdr10_policy_output *dvbridge_render_policy_output(const struct dvbridge_renderer *renderer);
bool dvbridge_render_hdr10_policy_resolve(struct dvbridge_renderer *renderer, pl_tex target,
    bool flip_y, bool limited, unsigned bits);
/* Pack the composed BT.2020 PQ frame without a second transfer function. */
bool dvbridge_render_hdr10_policy_pack422(struct dvbridge_renderer *renderer, pl_tex carrier);
bool dvbridge_render_hdr10_policy_pack422_depth(struct dvbridge_renderer *renderer,
    pl_tex carrier, unsigned bits);
/* After actual successful presentation only. Caller retains final targets
 * through display completion. This function never owns or frees them. */
bool dvbridge_render_policy_commit(struct dvbridge_renderer *renderer,
    const struct dvbridge_identity *presented_identity, pl_tex presented_target);
void dvbridge_render_policy_cancel(struct dvbridge_renderer *renderer);
bool dvbridge_render_policy_committed(const struct dvbridge_renderer *renderer,
    struct dvbridge_hdr10_policy_output *snapshot);

/* TV-led personal regrade. A non-empty curve selects a new L1/L5 output.
 * Input and enhancement textures must remain leased through GPU retirement. */
bool dvbridge_renderer_supports_reference_curve(struct dvbridge_renderer *renderer);
bool dvbridge_reference_curve_geometry_supported(enum dvbridge_mode mode, struct dvbridge_geometry geometry);
bool dvbridge_reference_curve_mapping_supported(const void *metadata, size_t bytes,
    const struct dvbridge_curve_config *curve);
enum dvbridge_dv_policy_status dvbridge_render_dv_reference_curve_prepare(
    struct dvbridge_renderer *renderer, const struct dvbridge_policy *policy,
    const struct dvbridge_identity *identity, const struct pl_frame *source,
    const void *metadata, size_t bytes, double pts, double el_pts,
    struct dvbridge_geometry geometry, const struct dvbridge_curve_config *curve);
/* Retry only an overlay-only rekey of the last directly presented film. */
enum dvbridge_dv_policy_status dvbridge_render_dv_reference_curve_reuse(
    struct dvbridge_renderer *renderer, const struct dvbridge_policy *policy,
    const struct dvbridge_identity *identity, const struct pl_frame *source,
    const void *metadata, size_t bytes, double pts, double el_pts,
    struct dvbridge_geometry geometry, const struct dvbridge_curve_config *curve,
    const struct dvbridge_identity *prior);
void dvbridge_render_dv_reference_curve_forget(struct dvbridge_renderer *renderer);
enum dvbridge_dv_policy_status dvbridge_render_dv_policy_prepare(
    struct dvbridge_renderer *renderer,const struct dvbridge_policy *policy,
    const struct dvbridge_identity *identity,const struct pl_frame *source,
    const void *metadata,size_t bytes,double pts,double el_pts,struct dvbridge_geometry geometry);
/* Vertical origin for unscaled full-width placement in the UHD carrier, or -1. */
int dvbridge_adaptive_placed_rows(struct dvbridge_geometry geometry);

#define DVBRIDGE_ENHANCED_PACKED_API 1
/* Same pixel/metadata contract with native packing and optional subtitles.
 * Both prepare entry points may return Pending; resolve only after Ready. */
enum dvbridge_dv_policy_status dvbridge_render_dv_policy_prepare_packed(
    struct dvbridge_renderer *renderer,const struct dvbridge_policy *policy,
    const struct dvbridge_identity *identity,const struct pl_frame *source,
    const void *metadata,size_t bytes,double pts,double el_pts,struct dvbridge_geometry geometry,
    pl_tex target,bool flip_y,const struct dvbridge_native_overlay *overlay);
enum dvbridge_dv_policy_status dvbridge_render_dv_policy_poll(struct dvbridge_renderer *renderer);
/* Optional bounded wait for authored Adaptive analysis; legacy poll stays nonblocking. */
enum dvbridge_dv_policy_status dvbridge_render_dv_policy_wait(
    struct dvbridge_renderer *renderer,uint64_t timeout_ns);
/* Replace borrowed GUI resources before resolve without restarting authored-DV
 * Enhanced analysis. Visibility updates transmitted L5, never content statistics. */
bool dvbridge_render_dv_policy_update_overlay(struct dvbridge_renderer *renderer,
    const struct dvbridge_native_overlay *overlay,bool visible);
#define CB1_PACKED_AHEAD_API 1
/* Retain one committed packed frame's GPU lease while preparing the next.
 * Other paths keep normal polling; a third outstanding frame returns Busy. */
enum dvbridge_dv_policy_status dvbridge_render_dv_policy_advance(struct dvbridge_renderer *renderer);
const struct dvbridge_dv_policy_output *dvbridge_render_dv_policy_output(const struct dvbridge_renderer *renderer);
/* target/FBO pair is the caller's matching-context assertion for opaque output.
 * Store the FBO when wrapping output; never guess zero from unwrap failure.
 * Retain both through actual GPU use and presentation. Texture attachments are
 * additionally checked against pinned LP ownership. Framebuffer 0 is valid. */
bool dvbridge_render_dv_policy_resolve(struct dvbridge_renderer *renderer,pl_tex target,
    unsigned final_framebuffer,bool flip_y);
/* Captured serial belongs to the exact resolve the caller successfully presented.
 * Never reread the latest serial from a delayed presentation callback. */
bool dvbridge_render_dv_policy_commit(struct dvbridge_renderer *renderer,
    const struct dvbridge_identity *presented_identity,pl_tex presented_target,uint64_t submitted_resolve_serial);
void dvbridge_render_dv_policy_cancel(struct dvbridge_renderer *renderer);
bool dvbridge_render_dv_policy_committed(const struct dvbridge_renderer *renderer,
    struct dvbridge_dv_policy_snapshot *snapshot);
#endif
