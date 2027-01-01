/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Replacement kernels and retained original engine integration:
 * docs/GPL2-MIGRATION.md. Historical sources remain attributed. */
/* Reconstruct video at full precision, then pack the HDMI transport with frame-matched metadata. */
#include "dvbridge_render.h"
#include "cb1_hdr10plus_analysis.h"
#include "cb1_sdr_expansion.h"
#include <dlfcn.h>
#include "dvbridge_placebo.h"
#include "cb1_hdr10_expert.h"
#include "cb1_trim_math.h"
#include "dvbridge_metadata.h"
#include "dvbridge_gl_pack.h"
#include "dvbridge_pack_sources.h"
#include "cb1_hdr10_ai.h"
#include "cb1_hdr10_ingress.h"
#include "cb1_dv_enhanced.h"
#include "cb1_transport_glsl.h"
#include "cb1_l8_precision_glsl.h"
#include "cb1_master_ipt.h"
#include "cb1_master_ipt_shader.h"
#include "cb1_composite_glsl.h"
#include "cb1_dv_enhanced_shader.h"
#define CB1_DVE_GPU 1
#include <libavutil/dovi_meta.h>
#include <libavutil/mem.h>
#include <libplacebo/shaders/custom.h>
#include <libplacebo/shaders/colorspace.h>
#include <libplacebo/shaders/sampling.h>
#include <libplacebo/filters.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/opengl.h>
#include <libplacebo/utils/libav.h>
#if defined(DVBRIDGE_DESKTOP_GL)
#include "dvbridge_gl_api.h"
#define DVBRIDGE_BUFFER_STORAGE "glBufferStorage"
#else
#include <GLES3/gl31.h>
#include <GLES2/gl2ext.h>
#define DVBRIDGE_BUFFER_STORAGE "glBufferStorageEXT"
#endif
#include <EGL/egl.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "cb1_processing.h"

struct reference_source_key {
    struct cb1_processing_layout layout[2];
    double pts, el_pts;
    enum dvbridge_fel_filter filter;
    struct cb1_master_el_source el_source;
    uint32_t failed_groups;
    bool paired, optimizations;
};

struct dvbridge_dv_slot {
    bool active, retiring, ready, quarantined;
    bool borrowed_storage, ordered_handoff, reference_curve, reference_writable, reference_adaptive;
    bool source_bound_alpha;
    uint16_t reference_ceiling;
    GLsync fence;
    PFNGLCLIENTWAITSYNCPROC wait_sync;
    PFNGLDELETESYNCPROC delete_sync;
    PFNGLFENCESYNCPROC fence_sync;
    struct dvbridge_gl_packer *packer;
    AVDOVIMetadata *output_metadata;
    size_t output_bytes;
    struct dvbridge_dv_policy_output output;
    double pts;
    PFNGLBUFFERSTORAGEEXTPROC buffer_storage;
    GLuint buffers[3], program, sampler;
    const uint32_t *mapped;
    void *source_metadata;
    size_t reference_source_bytes;
    uint64_t reference_profile_id, reference_profile_revision;
    struct reference_source_key reference_source_key;
    unsigned groups;
    pl_tex packed_target;
    pl_tex ai_direct_target;
    unsigned ai_direct_framebuffer;
    bool ai_direct_flip;
    bool ai_direct_lean;
    bool prepacked;
    bool packed_flip;
    bool enhanced_pixels, enhanced_overlay, overlay_dirty, ai_source, final_fitted;
    struct cb1_dv_enhanced_plan enhanced_plan;
    struct dvbridge_native_overlay overlay;
};
struct dvbridge_analysis_storage {
    GLuint buffers[3],sampler;
    const uint32_t *mapped;
    size_t scratch_bytes,result_bytes;
};
struct dvbridge_retirement_owner {
    pl_gpu gpu;
    struct dvbridge_renderer *attached, *lease;
};

struct reference_resolve {
    float span, offset, maximum;
    bool called, failed;
    pl_shader scaled_shader, output_shader;
};
struct direct_output {
    pl_tex texture;
    bool flip, custom_quantize, limited;
    unsigned bits;
    const struct pl_color_space *sdr_target;
    const struct pl_cb1_luminance_curve *curve;
    float sdr_gamma[3];
    bool custom_gamma;
    struct reference_resolve quantize;
    struct pl_hook hook;
};
static struct pl_hook_res reference_quantize(void *priv, const struct pl_hook_params *p);
static struct pl_hook_res sdr_gamma(void *priv,const struct pl_hook_params *p);
static void sdr_final_params(struct pl_render_params *params, struct pl_frame *image);
static struct pl_hook_res sdr_intermediate(void *priv,const struct pl_hook_params *p)
{
    (void)priv;
    bool ok=pl_shader_custom(p->sh,&(struct pl_custom_shader){
        .input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
        .body="color.rgb=clamp(color.rgb,0.0,1.0);"});
    return (struct pl_hook_res){.failed=!ok,.output=PL_HOOK_SIG_NONE};
}
static bool render_sdr_direct(struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy,const struct dvbridge_identity *id,
    const struct pl_frame *source,const void *metadata,size_t bytes,double pts,double el_pts,
    struct dvbridge_geometry geometry,pl_tex target,bool flip,bool limited,unsigned bits,
    const struct pl_cb1_luminance_curve *curve);


struct player_led_compute {
    GLuint program, sampler;
    GLint matrix, scale, flip, padding;
    bool tried;
};

struct dvbridge_renderer {
    pl_gpu gpu;
    pl_buf studio_peak;
    bool studio_peak_failed,studio_peak_expansion,studio_expansion_sampled;
    bool hdr10plus_profile_probe;
    struct {
        pl_buf buffer;
        struct dvbridge_identity identity;
        bool pending, presented;
    } studio_scope[3];
    int studio_scope_active; // One-based index. Zero keeps the normal Onscreen probe.
    bool studio_scope_failed;
    struct dvbridge_identity studio_peak_id;
    pl_buf dynamic_peak;
    struct pl_cb1_scene_peak dynamic_scene;
    struct pl_cb1_adaptive_curve adaptive;
    float dynamic_applied_peak, dynamic_fallback_peak;
    uint64_t dynamic_stream, dynamic_revision;
    double dynamic_position;
    unsigned dynamic_cadence;
    bool dynamic_active, dynamic_pending, dynamic_unsupported, dynamic_retry_after_studio;
    struct cb1_sdr_expansion *sdr_expansion;
    struct cb1_sdr_l1_history sdr_l1_committed, sdr_l1_pending;
    uint64_t sdr_source_epoch;
    pl_renderer renderer;
    pl_dispatch player_led_dispatch;
    pl_tex matte_lines, matte_codes, matte_counts;
    pl_renderer matte_renderer;
    struct {
        struct dvbridge_identity id;
        int w,h;
        unsigned edge;
        bool confirmed;
    } letterbox;
    struct player_led_compute player_led_compute;
    int target_width, target_height;
    bool target_identity;
    dvbridge_spatial_fit spatial_fit;
    void *spatial_priv;
    pl_tex rgb, ai_rgb, enhanced_rgb, enhanced_input, p5_native, native_picture;
    pl_tex ipt_pq[2];
    struct dvbridge_context *context;
    struct dvbridge_candidate *pending;
    bool ready, direct_output, overlay_visible, explicit_l5;
    bool sdr_reconstruction; /* Call-scoped: no DV transport candidate for SDR. */
    pl_rect2df sdr_picture;
    float sdr_mastering_peak; /* Active rectangle of the staged video surface. */
    bool l2_trims_disabled;
    struct cb1_cmv40_options cmv40;
    enum cb1_cmv40_status cmv40_status;
    bool p5_native_pending;
    bool packed, fragment_quad, exact_scaler_cache, optimized_dv;
    bool enhanced_linear;
    unsigned enhanced_margins[4];
    bool enhanced_analytic_pq, enhanced_authored, enhanced_skip_aux, enhanced_authored_curve;
    bool enhanced_prepack, ai_enhanced_fused, ai_fusion_failed;
    int enhanced_placed_y;
    unsigned enhanced_program_key, enhanced_previous_program_key;
    bool ai_enhanced_prepack;
    GLuint ai_enhanced_stats_texture;
    pl_tex ai_enhanced_stats;
    GLuint ai_enhanced_native_texture;
    pl_tex ai_enhanced_native, ai_enhanced_packed;
    bool processing_optimizations;
    enum dvbridge_fel_filter fel_filter;
    struct cb1_master_el_source reference_el;
    uint32_t processing_failed_groups;
    struct cb1_processing processing;
    struct pl_color_space reconstructed_color;
    struct dvbridge_hdr10_policy_output policy_pending, policy_committed;
    bool policy_ready, policy_has_committed;
    struct dvbridge_retirement_owner *owner;
    struct dvbridge_dv_slot dv, retired_packed;
    struct dvbridge_analysis_storage analysis_storage;
    bool reuse_authored_storage;
    bool authored_analytic_pq;
    bool authored_fel_lookup;
    bool master_ipt_compact;
    GLuint dv_analysis_program;
    GLuint enhanced_program, enhanced_previous_program, enhanced_texture;
    GLuint enhanced_packed_texture, enhanced_packed_fbo;
    bool enhanced_pq_lookup;
    struct dvbridge_gl_packer *dv_transport_packer;
    struct dvbridge_dv_policy_snapshot dv_committed;
    struct {
        void *metadata;
        size_t bytes;
        uint64_t profile_id, profile_revision;
        struct reference_source_key source;
        pl_tex film;
    } reference_cache;
    struct {
        uint64_t profile, revision;
        uint16_t ceiling;
    } reference_ceiling_receipt;
    bool dv_has_committed;
    struct cb1_dv_enhanced_plan enhanced_committed;
    uint64_t enhanced_stream, enhanced_profile_id, enhanced_profile_revision;
    double enhanced_pts;
    bool enhanced_has_committed;
    uint64_t resolve_serial;
    pl_shader_obj creative_state;
};

static void renderer_free(struct dvbridge_renderer *r);
static bool ai_render_pixels(struct dvbridge_renderer *r,const struct pl_frame *source,
    struct dvbridge_geometry g,pl_tex packed,bool flip,const struct dvbridge_native_overlay *overlay,
    struct direct_output *sdr);
static bool dve_requirements(pl_gpu gpu);
static double dv_ideal_pq(double nits);
static struct pl_cb1_luminance_curve luminance_curve(
    const struct dvbridge_curve_config *config, float scale);

static void resolve_hdr_base(struct pl_cb1_luminance_curve *curve, const struct pl_frame *frame,
                             const void *metadata, size_t bytes)
{
    if (!pl_cb1_hdr_peak_expansion(curve->hdr_mapping) || curve->hdr_mapping.source_peak > 0 ||
        (frame && frame->color.transfer != PL_COLOR_TRC_PQ && !metadata))
        return;
    float peak = dvbridge_metadata_bounds(metadata, bytes) ? dvbridge_authored_mastering_peak(metadata) : 0;
    if (!peak && frame) {
        const struct pl_hdr_metadata *hdr = &frame->color.hdr;
        if (hdr->max_luma > 0 && hdr->max_luma <= 10000)
            peak = hdr->max_luma;
        else if (hdr->max_cll > 0 && hdr->max_cll <= 10000)
            peak = hdr->max_cll;
    }
    if (peak)
        curve->hdr_mapping.source_peak = peak;
    else if (!curve->hdr_mapping.source_peak)
        curve->hdr_mapping.source_peak = 1000;
}

static void reset_dynamic_peak(struct dvbridge_renderer *r)
{
    r->dynamic_active = r->dynamic_pending = false;
    r->dynamic_scene = (struct pl_cb1_scene_peak){0};
    r->adaptive = (struct pl_cb1_adaptive_curve){0};
    r->dynamic_applied_peak = r->dynamic_fallback_peak = 0;
    pl_buf_destroy(r->gpu, &r->dynamic_peak);
}

static float dynamic_mastering_peak(const struct pl_frame *frame, const void *metadata, size_t bytes)
{
    if (dvbridge_metadata_bounds(metadata, bytes)) {
        const float master = dvbridge_authored_mastering_peak(metadata);
        if (master > 0)
            return master;
    }
    if (!frame || !pl_color_transfer_is_hdr(frame->color.transfer))
        return 0;
    const struct pl_hdr_metadata *hdr = &frame->color.hdr;
    return hdr->max_luma > 0 ? hdr->max_luma : hdr->max_cll;
}

static void resolve_dynamic_peak(struct dvbridge_renderer *r, struct pl_cb1_luminance_curve *curve,
    const struct pl_frame *frame, const void *metadata, size_t bytes, uint64_t stream, double position)
{
    if (!curve || !pl_cb1_dynamic_mapping(curve->hdr_mapping.mode)) {
        if (r->dynamic_active || r->dynamic_fallback_peak) {
            reset_dynamic_peak(r);
            r->dynamic_unsupported = r->dynamic_retry_after_studio = false;
        }
        return;
    }
    struct pl_cb1_hdr_mapping *m = &curve->hdr_mapping;
    const float master = dynamic_mastering_peak(frame,metadata,bytes);
    if (master > 0 && master <= 10000)
        m->dynamic.fallback_peak = master;
    m->source_peak = 0;
    m->dynamic.scene_average = 0;
    r->dynamic_applied_peak = 0;
    r->dynamic_fallback_peak = m->dynamic.fallback_peak;
    if (stream != r->dynamic_stream || curve->revision != r->dynamic_revision ||
        position < r->dynamic_position || (r->dynamic_retry_after_studio && !r->studio_peak)) {
        reset_dynamic_peak(r);
        r->dynamic_unsupported = r->dynamic_retry_after_studio = false;
        r->dynamic_fallback_peak = m->dynamic.fallback_peak;
    }
    if (r->dynamic_unsupported || (!m->dynamic.strength && !m->dynamic.limit_highlights) ||
        !isfinite(position))
        return;
    const bool next = !r->dynamic_active || position != r->dynamic_position;
    if (!r->dynamic_active) {
        r->dynamic_active = true;
        r->dynamic_stream = stream;
        r->dynamic_revision = curve->revision;
        r->dynamic_cadence = 0;
    }
    r->dynamic_position = position;
    if (!r->dynamic_peak && r->gpu->limits.max_ssbo_size >= PL_CB1_DYNAMIC_WORDS * sizeof(uint32_t) &&
        r->gpu->glsl.version >= (r->gpu->glsl.gles ? 310 : 430)) {
        GLint blocks = 0;
        glGetIntegerv(GL_MAX_FRAGMENT_SHADER_STORAGE_BLOCKS, &blocks);
        if (blocks > 0) {
            const uint32_t zero[PL_CB1_DYNAMIC_WORDS] = {0};
            r->dynamic_peak = pl_buf_create(r->gpu,pl_buf_params(.size=sizeof(zero),
                .storable=true,.host_writable=true,.host_mapped=true,.initial_data=zero));
        }
    }
    if (!r->dynamic_peak || !r->dynamic_peak->data) {
        r->dynamic_unsupported = true;
        reset_dynamic_peak(r);
        r->dynamic_fallback_peak = m->dynamic.fallback_peak;
        return;
    }
    if (next && r->dynamic_pending && !pl_buf_poll(r->gpu,r->dynamic_peak,0)) {
        uint32_t bins[PL_CB1_DYNAMIC_WORDS];
        memcpy(bins,r->dynamic_peak->data,sizeof(bins));
        pl_cb1_update_scene_stats(&r->dynamic_scene, bins, m->dynamic.adaptation_speed);
        r->dynamic_pending = false;
    }
    m->source_peak = r->dynamic_applied_peak = r->dynamic_scene.mapped_nits;
    if (m->mode == PL_CB1_BASE_DYNAMIC_LIBPLACEBO || pl_cb1_dynamic_expansion_mapping(m->mode))
        m->dynamic.scene_average = r->dynamic_scene.average_nits;
    if (m->mode == PL_CB1_BASE_DYNAMIC_ADAPTIVE_HDR) {
        pl_cb1_adaptive_advance(&r->adaptive, *m, position);
        curve->adaptive = r->adaptive.moving ? &r->adaptive : NULL;
    }
    if (next && (r->dynamic_cadence++ % 3 == 0) && !r->dynamic_pending) {
        const uint32_t zero[PL_CB1_DYNAMIC_WORDS] = {0};
        pl_buf_write(r->gpu,r->dynamic_peak,0,zero,sizeof(zero));
        curve->dynamic_peak = r->dynamic_peak;
        r->dynamic_pending = true;
    }
}

static bool retire_dynamic_peak(struct dvbridge_renderer *r)
{
    if (!r->dynamic_peak)
        return false;
    r->dynamic_unsupported = true;
    r->dynamic_retry_after_studio = r->studio_peak != NULL;
    const float fallback = r->dynamic_fallback_peak;
    reset_dynamic_peak(r);
    r->dynamic_fallback_peak = fallback;
    pl_renderer_reset_errors(r->renderer,NULL);
    return true;
}

static struct pl_cb1_luminance_curve dynamic_fallback(const struct pl_cb1_luminance_curve *curve)
{
    struct pl_cb1_luminance_curve fallback = *curve;
    fallback.dynamic_peak = NULL;
    fallback.adaptive = NULL;
    fallback.hdr_mapping.source_peak = 0;
    fallback.hdr_mapping.dynamic.scene_average = 0;
    return fallback;
}

static bool processing_supported(const struct dvbridge_curve_config *c)
{
    // Mastering mapping needs verified raw PQ mastering metadata and a separate
    // principal mapper. Never apply it as another output-referred correction.
    return !c || (pl_cb1_processing_controls_valid(&c->processing) &&
                   !pl_cb1_processing_value(&c->processing,PL_CB1_TWEAK_MAPPING));
}

/* Quick is resolved in the actual output owner's linear display domain.
 * Keep the legacy point/tweak admission behavior unchanged. */
static bool quick_matches_display(const struct dvbridge_curve_config *c,
                                  const struct dvbridge_policy *policy)
{
    const bool source_sdr = !c->source_hdr && c->conversion_preset &&
        c->hdr_mapping.mode==PL_CB1_BASE_IDENTITY;
    return !pl_cb1_processing_quick_active(&c->processing) ||
        (c->black_nits==(float)policy->expert_black_nits &&
         c->processing.quick.black_nits==(source_sdr?0:c->black_nits) &&
         c->gamut==policy->tv.gamut);
}

static bool raw_processing_supported(const struct dvbridge_curve_config *c,
                                     const struct pl_frame *source)
{
    if (processing_supported(c))
        return true;
    if (!c || !source || !pl_cb1_processing_controls_valid(&c->processing))
        return false;
    float ignored;
    const unsigned mode = pl_cb1_processing_value(&c->processing,PL_CB1_TWEAK_MAPPING);
    return mode &&
        c->source_hdr && c->output_hdr10 && !c->num_points && !c->black_nits &&
        source->color.transfer==PL_COLOR_TRC_PQ && !source->enhancement_layer && !source->repr.dovi &&
        isfinite(source->color.hdr.min_luma) && source->color.hdr.min_luma>=0 &&
        source->color.hdr.min_luma<source->color.hdr.max_luma &&
        pl_cb1_processing_map(mode,0,source->color.hdr.max_luma,c->target_nits,c->sdr_white_nits,&ignored);
}

static bool local_curve_active(const struct pl_cb1_luminance_curve *curve)
{
    return curve->compressor.ratio || curve->hdr_mapping.target_peak ||
        curve->count || pl_cb1_processing_active(curve->processing);
}
static enum dvbridge_dv_policy_status dv_retire(struct dvbridge_renderer *r);
static void dv_delete_storage(GLuint buffers[3],GLuint sampler,const void *mapped);

static bool decode_master_codes(pl_shader sh,const struct pl_dovi_metadata *mapping,unsigned depth);

struct reference_hook {
    const struct pl_dovi_metadata *master_codes;
    unsigned master_depth;
    float rect[4], dynamic_area[4];
    float enhancement[4]; /* peak/203, brightness, chroma, scene mask */
    bool enhanced;
    pl_matrix3x3 to_xyz, to_bt2020;
    bool composed_matrix;
    pl_shader scaled_shader;
    struct reference_resolve *quantize;
    bool called, failed;
    bool expert, inferred, detail_applied, base_replaced, curve_rejected, process_black;
    struct pl_tone_map_params expert_tone;
    struct pl_cb1_cm4 expert_scene;
    float shadow_offset, mid_contrast_bias, detail, detail_area[4];
    float expert_shape[3];
    const struct pl_cb1_luminance_curve *curve;
    pl_buf studio_peak;
    float expert_pq_cap, fit_peak;
    struct dvbridge_creative_plan creative_plan;
    const struct dvbridge_cm4_coefficients *cm4;
    struct pl_color_space creative_source, creative_target;
    struct pl_color_map_params creative_mapper;
    pl_shader_obj *creative_state;
};
static bool player_led_convert(pl_shader shader,const struct pl_raw_primaries *from,
                               const struct pl_raw_primaries *to,const char *uniform);

/* Local ST 2084 polynomials for the compensated L8 calculation. The 32
 * forward intervals cover [2^-18, 2^14] nits, and the 16 inverse intervals
 * divide PQ [0,1] uniformly. The coefficients do not depend on the display. */
static double l8_pq(double nits)
{
    const double v=pow(nits/10000.,2610./16384);
    return pow((107.+2413.*v)/(128.+2392.*v),2523./32);
}

static pthread_once_t l8_pq_once=PTHREAD_ONCE_INIT;
static float l8_pq_table[48][16];

static void l8_pq_init(void)
{
    for(int k=0;k<48;++k){
        /* Newton interpolation at Chebyshev nodes on [-1/2,1/2]. */
        double x[12],f[12],p[12]={0};
        for(int i=0;i<12;++i){
            x[i]=.5*cos((2*i+1)*M_PI/24.);
            if(k<32){
                f[i]=l8_pq(ldexp(x[i]+1.5,k-18));
            }else{
                /* The first interval has high curvature near black.
                 * Sample it in sqrt(PQ) without changing its endpoints. */
                const double u=.5+x[i];
                const double v=pow((k==32 ? u*u : k-32+.5+x[i])/16.,32./2523);
                f[i]=10000.*pow(fmax(0.,(128.*v-107.)/(2413.-2392.*v)),16384./2610);
            }
        }
        for(int j=1;j<12;++j)
            for(int i=11;i>=j;--i)f[i]=(f[i]-f[i-1])/(x[i]-x[i-j]);
        for(int j=11;j>=0;--j){
            for(int i=11;i>0;--i)p[i]=p[i-1]-x[j]*p[i];
            p[0]=f[j]-x[j]*p[0];
        }
        /* Store the rounding error of the four leading coefficients. */
        for(int i=0;i<4;i++){
            l8_pq_table[k][2*i]=p[i];
            l8_pq_table[k][2*i+1]=p[i]-l8_pq_table[k][2*i];
        }
        for(int i=4;i<12;i++)l8_pq_table[k][4+i]=p[i];
    }
}

/* Retain the decoded source in the same shader invocation. L9 describes
 * the master, not the RGB container used by the decoder. */
static bool l8_source(pl_shader sh,const struct dvbridge_cm4_coefficients *c,
                      const struct pl_raw_primaries *source,bool linear)
{
    if(!c || !c->player_led || (c->chroma_base==1 && c->saturation_gain==1))return true;
    pl_matrix3x3 matrix=pl_ipt_rgb2lms(source);
    float m[9];
    for(int i=0;i<3;i++)for(int j=0;j<3;j++)
        m[3*j+i]=matrix.m[i][j];
    const struct pl_shader_var var={.var=pl_var_mat3("l8_source_lms"),.data=m};
    return pl_shader_custom(sh,&(struct pl_custom_shader){
        .input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
        .variables=&var,.num_variables=1,
        .header="vec3 l8_source_rgb;\n",
        .body=linear?"l8_source_rgb=color.rgb*203.0;\n":
            "vec3 v=pow(clamp(color.rgb,0.,1.),vec3(32./2523.));"
            "l8_source_rgb=10000.*pow(max(v-3424./4096.,0.)/(2413./128.-2392./128.*v),"
            "vec3(16384./2610.));\n"});
}

static bool creative_cm4_shader(pl_shader sh,const struct dvbridge_cm4_coefficients *c,
    const struct pl_raw_primaries *working,const struct pl_raw_primaries *authored,
    bool colour_only)
{
    if(!sh || !c || !isfinite(c->peak_nits) || c->peak_nits<=0 || c->peak_nits>10000 ||
       !(c->chroma_base>0) || !(c->saturation_gain>0) || !(c->mid_exponent>0))return false;
    float sop[4]={c->sop[0],c->sop[1],c->sop[2],c->peak_nits};
    const double cw=log2(c->chroma_base);
    float shape[4]={c->mid_exponent,c->clip_strength,cw,log2(c->saturation_gain)};
    int secondary_active=0;
    float luma[3],forward[9],inverse[9],residual[9],centres[6],gains[6],turns[6];
    float flags[4]={!colour_only && (c->sop[0]!=1 || c->sop[1]!=0 || c->sop[2]!=1),
        !colour_only && c->mid_exponent!=1,!colour_only && c->clip_strength!=0,c->chroma_base!=1 || c->saturation_gain!=1};
    for(int i=0;i<3;i++){
        luma[i]=c->luma[i];
        for(int j=0;j<3;j++){
            forward[j*3+i]=c->rgb_to_lms[i*3+j];inverse[j*3+i]=c->lms_to_rgb[i*3+j];
            double v=0;for(int k=0;k<3;k++)v+=c->lms_to_rgb[i*3+k]*c->rgb_to_lms[k*3+j];
            residual[j*3+i]=v-(i==j);
        }
    }
    for(int i=0;i<6;i++){
        if(!(c->secondary_gain[i]>0))return false;
        centres[i]=c->hue_centres[i];gains[i]=log(c->secondary_gain[i]);turns[i]=c->secondary_rotation[i];
        secondary_active|=c->secondary_gain[i]!=1 || turns[i]!=0;
        flags[3]=flags[3] || secondary_active;
    }
    const float *fields[]={sop,shape,luma,forward,inverse,residual,centres,gains,turns};
    const unsigned counts[]={4,4,3,9,9,9,6,6,6};
    for(unsigned i=0;i<9;i++)for(unsigned j=0;j<counts[i];j++)if(!isfinite(fields[i][j]))return false;
    if(!flags[0] && !flags[1] && !flags[2] && !flags[3])return true;
    const bool convert=working && !c->player_led && !pl_raw_primaries_equal(working,authored);
    if(convert && !player_led_convert(sh,working,authored,"player_led_to_trim"))
        return false;
    /* Saturation alone can cancel a channel just as strongly as Chroma Weight. */
    const bool weight=c->player_led && (c->chroma_base!=1 ||
        (!secondary_active && c->saturation_gain!=1));
    const double pq=weight?l8_pq(c->peak_nits):0;
    const float pq_hi=pq,sg=c->saturation_gain;
    float peak_pq[2]={pq_hi,pq-pq_hi};
    float tail[3]={cw-shape[2],sg,c->saturation_gain-sg};
    const bool radial=weight && c->saturation_gain!=1;
    float envelope[4]={0};
    if(radial){
        if(!(c->saturation_radius>0 && c->saturation_limit>0))return false;
        const double inv=1/c->saturation_radius;
        envelope[0]=inv;envelope[1]=inv-envelope[0];
        envelope[2]=c->saturation_limit;envelope[3]=c->saturation_limit-envelope[2];
    }
    if(weight)pthread_once(&l8_pq_once,l8_pq_init);
    struct pl_shader_var vars[]={
        {.var=pl_var_vec4("cm4_sop"),.data=sop,.dynamic=true},
        {.var=pl_var_vec4("cm4_shape"),.data=shape,.dynamic=true},
        {.var=pl_var_vec4("cm4_flags"),.data=flags,.dynamic=true},
        {.var=pl_var_vec3("cm4_luma"),.data=luma,.dynamic=true},
        {.var=pl_var_mat3("cm4_rgb_lms"),.data=forward,.dynamic=true},
        {.var=pl_var_mat3("cm4_lms_rgb"),.data=inverse,.dynamic=true},
        {.var=pl_var_mat3("cm4_basis_residual"),.data=residual,.dynamic=true},
        {.var=pl_var_vec3("cm4_centres_a"),.data=centres,.dynamic=true},
        {.var=pl_var_vec3("cm4_centres_b"),.data=centres+3,.dynamic=true},
        {.var=pl_var_vec3("cm4_gains_a"),.data=gains,.dynamic=true},
        {.var=pl_var_vec3("cm4_gains_b"),.data=gains+3,.dynamic=true},
        {.var=pl_var_vec3("cm4_turns_a"),.data=turns,.dynamic=true},
        {.var=pl_var_vec3("cm4_turns_b"),.data=turns+3,.dynamic=true},
        {.var=pl_var_int("cm4_secondary_active"),.data=&secondary_active,.dynamic=true},
        {.var=pl_var_vec3("cm4_tail"),.data=tail,.dynamic=true},
        {.var=pl_var_vec2("cm4_peak_pq"),.data=peak_pq,.dynamic=true},
        {.var={.name="cm4_pq_table",.type=PL_VAR_FLOAT,.dim_v=4,.dim_m=1,
            .dim_a=sizeof(l8_pq_table)/(4*sizeof(float))},.data=l8_pq_table},
        {.var=pl_var_vec4("cm4_envelope"),.data=envelope,.dynamic=true}};
    char prelude[128];
    snprintf(prelude,sizeof(prelude),"%s%s%s",convert?"#define CB1_CROSS_GAMUT_TRIM\n":"",
        weight?"#define CB1_L8_CW\n":"",
        weight && c->saturation_gain==1?"#define CB1_L8_UNIT_SG\n":
        weight && c->chroma_base==1?"#define CB1_L8_UNIT_CW\n":"");
    const struct pl_custom_shader trim={.input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
        .variables=vars,.num_variables=weight?17+radial:14,.description="Independent CB1 CM4 linear-nits controls",
        .prelude=prelude,
        /* Relative ST.2084 evaluation retains small chromatic differences. */
        .header="#if __VERSION__ >= 400 || (defined(GL_ES) && __VERSION__ >= 320)\n#define CB1_CM4_FMA fma\n#else\n#define CB1_CM4_FMA(a,b,c) ((a)*(b)+(c))\n#endif\n"
            /* For forward PQ up to 10000 nits, |x/(2+x)| <= 21/235. Four terms
             * of 2 atanh(x/(2+x)) leave less than 8.2e-11 absolute error. */
            "#ifdef CB1_L8_CW\n"
            "vec3 cb1_cm4_log1p(vec3 x){vec3 z=x/(2.0+x),u=z*z;"
            "return (2.0*z)*(1.0+u*(1.0/3.0+u*(1.0/5.0+u/7.0)));}\n"
            "#else\n"
            "vec3 cb1_cm4_log1p(vec3 x){vec3 v=x*(vec3(1.0)-x*(vec3(0.5)-x*(vec3(1.0/3.0)-x*(vec3(0.25)-x*(vec3(0.2)-x*(vec3(1.0/6.0)-x*(vec3(1.0/7.0)-x/8.0)))))));"
            "if(all(lessThanEqual(abs(x),vec3(0.125))))return v;"
            "return mix(v,log(max(vec3(1.0)+x,vec3(1e-30))),greaterThan(abs(x),vec3(0.125)));}\n"
            "#endif\n"
            "vec3 cb1_cm4_expm1(vec3 x){vec3 v=x*(vec3(1.0)+x*(vec3(0.5)+x*(vec3(1.0/6.0)+x*(vec3(1.0/24.0)+x*(vec3(1.0/120.0)+x*(vec3(1.0/720.0)+x*(vec3(1.0/5040.0)+x/40320.0)))))));"
            "if(all(lessThanEqual(abs(x),vec3(0.25))))return v;"
            "return mix(v,exp(x)-vec3(1.0),greaterThan(abs(x),vec3(0.25)));}\n"
            "vec3 cb1_cm4_pq_u(vec3 n){vec3 v=pow(max(n,0.0)/10000.0,vec3(2610.0/16384.0));"
            "return (21.0/128.0)*(vec3(1.0)-v)/CB1_CM4_FMA(vec3(2392.0/128.0),v,vec3(1.0));}\n"
            "vec3 cb1_cm4_pq(vec3 n){vec3 u=cb1_cm4_pq_u(n);return exp((2523.0/32.0)*cb1_cm4_log1p(-u));}\n"
            /* Relative inverse PQ. Near zero evaluate (1+x)^p-1
             * directly to retain a small change on a bright cone. */
            "#ifdef CB1_L8_CW\n"
            "vec3 cb1_cm4_inv_root(vec3 x){"
            "vec3 z=x/(2.0+x),u=z*z;"
            "vec3 t=(64.0/2523.0)*z*(1.0+u*(1.0/3.0+u*(1.0/5.0+u*(1.0/7.0+u/9.0))));"
            "if(any(greaterThan(abs(z),vec3(.2))))"
            "t=mix(t,(32.0/2523.0)*log(max(1.0+x,vec3(1e-30))),greaterThan(abs(z),vec3(.2)));"
            "vec3 v=t*(1.0+t*(0.5+t*(1.0/6.0+t*(1.0/24.0+t/120.0))));"
            "if(all(lessThanEqual(abs(t),vec3(.1))))return v;"
            "return mix(v,exp(t)-1.0,greaterThan(abs(t),vec3(.1)));}\n"
            "vec3 cb1_cm4_delta(vec3 n,vec3 w,vec3 dw){"
            "const float a=21.0/128.0,b=2392.0/128.0;"
            /* Subtract one from the ratio of the two PQ rational terms
             * algebraically. Fall back to the absolute EOTF at zero. */
            "vec3 u=w+dw,den=a+b*u;"
            "vec3 x=-dw*(a*(1.0+b))/max((a-w)*den,vec3(1e-30));"
            "bvec3 largeStep=greaterThan(abs(x),vec3(.25));"
            "x=clamp(x,-.25,.25);"
            /* Binomial series for p=16384/2610, through x^8. */
            "vec3 v=n*x*(6.277394636+x*(16.56414439+x*(23.61712745+x*(19.35066171+"
            "x*(8.813818636+x*(1.876454108+x*(.07435975776-x*.006716594978)))))));"
            "if(!any(largeStep))return v;"
            "return mix(v,10000.0*pow(clamp((a-u)/den,0.,1.),vec3(16384./2610.))-n,largeStep);}\n"
            "#endif\n"
            CB1_L8_PRECISION_GLSL
            "vec3 cb1_cm4_ipt(vec3 rgb,out vec3 lms,out vec3 q,out vec3 u){lms=CB1_CM4_FMA(cm4_rgb_lms[2],vec3(rgb.b),CB1_CM4_FMA(cm4_rgb_lms[1],vec3(rgb.g),cm4_rgb_lms[0]*rgb.r));u=cb1_cm4_pq_u(lms);"
            "float g=exp((2523.0/32.0)*cb1_cm4_log1p(vec3(-u.g)).x);"
            "vec3 delta=g*cb1_cm4_expm1((2523.0/32.0)*cb1_cm4_log1p((vec3(u.g)-u)/(1.0-u.g)));"
            "q=vec3(g)+delta;return vec3(g+0.4*delta.r+0.2*delta.b,4.455*delta.r+0.396*delta.b,0.8056*delta.r-1.1628*delta.b);}\n"
            /* Apply the colour delta around the input, not a large neutral RGB sum. */
            "vec3 cb1_cm4_rgb(vec3 rgb,vec2 change,float di,vec3 n,vec3 q,vec3 w,bool residual){"
            "vec3 d=vec3(dot(change,vec2(0.0975689,0.205226)),dot(change,vec2(-0.113876,0.133217)),dot(change,vec2(0.0326151,-0.676887)));\n"
            /* Keep the small basis residual ordered across shader variants. */
            "#if defined(CB1_L8_COMPENSATED) && !defined(CB1_L8_UNIT_SG)\n"
            "precise vec3 base=rgb;\n"
            "#else\n"
            "vec3 base=rgb;\n"
            "#endif\n"
            "#ifndef CB1_L8_UNIT_SG\n"
            "if(residual){base+=cm4_basis_residual*rgb;"
            "d+=vec3(dot(q,vec3(-4.849e-7,-6.7e-9,4.916e-7)),dot(q,vec3(2.0352e-6,-2.4116e-6,3.764e-7)),dot(q,vec3(1.033e-7,1.135e-7,-2.168e-7)));}\n"
            "#endif\n"
            "d=clamp(d+vec3(di),vec3(1e-30)-q,vec3(1.0)-q);\n"
            "#ifdef CB1_L8_CW\n"
            "vec3 delta=cb1_cm4_delta(n,w,-(1.0-w)*cb1_cm4_inv_root(d/q));\n"
            "#else\n"
            "vec3 dw=-(vec3(1.0)-w)*cb1_cm4_expm1((32.0/2523.0)*cb1_cm4_log1p(d/q));"
            "float a=21.0/128.0,b=2392.0/128.0;"
            "vec3 delta=n*cb1_cm4_expm1((16384.0/2610.0)*(cb1_cm4_log1p(-dw/max(vec3(a)-w,vec3(1e-30)))-cb1_cm4_log1p(b*dw/(vec3(a)+b*w))));\n"
            "#endif\n"
            "return CB1_CM4_FMA(cm4_lms_rgb[2],vec3(delta.b),CB1_CM4_FMA(cm4_lms_rgb[1],vec3(delta.g),CB1_CM4_FMA(cm4_lms_rgb[0],vec3(delta.r),base)));}\n",
        .body="{vec3 rgb=color.rgb*203.0;float peak=cm4_sop.w;\n"
            "#ifdef CB1_CROSS_GAMUT_TRIM\n"
            /* Keep components outside the authored gamut across the grade. */
            "vec3 base=clamp(rgb,0.0,peak),residual=rgb-base;rgb=base;\n"
            "#endif\n"
            "if(cm4_flags.x!=0.0){vec3 x=clamp(rgb/peak*cm4_sop.x+cm4_sop.y,0.0,1.0);"
            "if(cm4_sop.z!=1.0)x=pow(x,vec3(cm4_sop.z));rgb=peak*x;}\n"
            "if(cm4_flags.y!=0.0 || cm4_flags.z!=0.0){\n"
            "bool gray=rgb.r==rgb.g && rgb.g==rgb.b;\n"
            "if(cm4_flags.y!=0.0){float Y=gray?rgb.r:dot(rgb,cm4_luma);"
            "if(Y>0.0){float x=clamp(Y/peak,0.0,1.0);"
            "float a=pow(x,cm4_shape.x),b=pow(1.0-x,cm4_shape.x),v=peak*a/(a+b);rgb=gray?vec3(v):rgb*(v/Y);}}\n"
            "if(cm4_flags.z!=0.0){float Y=gray?rgb.r:dot(rgb,cm4_luma);"
            "if(Y>0.0){float x=clamp(Y/peak,0.0,1.0),t=clamp((x-0.5)/0.5,0.0,1.0);"
            "float v=peak*clamp(x+cm4_shape.y*x*t*t*(3.0-2.0*t),0.0,1.0);rgb=gray?vec3(v):rgb*(v/Y);}}}\n"
            "if(cm4_flags.w!=0.0 && max(rgb.r,max(rgb.g,rgb.b))-min(rgb.r,min(rgb.g,rgb.b))>1e-12){\n"
            "vec3 lms,q,u;vec3 ipt=cb1_cm4_ipt(rgb,lms,q,u);vec2 authored=ipt.yz;\n"
            "float radius=length(authored);if(radius>=1e-7){\n"
            "#ifdef CB1_L8_CW\n"
            /* Same pre-quantization L8 response as player_led_chroma. */
            "vec3 src=cb1_cm4_pq(l8_source_lms*l8_source_rgb);"
            "vec2 d=src.rb-src.gg;"
            "vec2 chroma=vec2(dot(d,vec2(6610.,7003.)),dot(d,vec2(35866.,-1086.)))/8192.;"
            "float S=all(equal(l8_source_rgb.rr,l8_source_rgb.gb))?0.:length(chroma);\n"
            "#ifdef CB1_L8_UNIT_CW\n"
            "const float t=0.0;\n"
            "#else\n"
            "float t=max(-0.125,cm4_shape.z*S);\n"
            "#endif\n"
            "#ifdef CB1_L8_UNIT_SG\n"
            "const float dg=0.0,sg=1.0;\n"
            "#else\n"
            "float radial=min(1.,S*cm4_envelope.x),w=radial*radial*radial;"
            /* Interpolate the gain difference before adding unity so that
             * a weak channel survives even if 1 + dg rounds to one. */
            "vec2 end=min(vec2(cm4_tail.y,1.0),vec2(cm4_envelope.z));"
            "float dg=mix(cm4_tail.y-1.0,end.x-end.y,w)/mix(1.0,end.y,w);"
            "float sg=1.0+dg;\n"
            "#endif\n"
            "float room=0.0,weight=0.0;\n"
            "#ifndef CB1_L8_UNIT_CW\n"
            "if(t>0.0){vec3 boosted=rgb;"
            "if(dg!=0.0)boosted=cb1_cm4_rgb(rgb,authored*dg,0.0,lms,q,u,false);\n"
            "vec3 display=max(rgb,boosted);"
            "float top=max(display.r,max(display.g,display.b));"
            "float hi=cb1_cm4_pq(vec3(top)).x,gap=cm4_peak_pq.x-hi;"
            "room=max(0.0,gap/(4.0*hi));"
            "if(top>=peak || room==0.0)t=0.0;"
            "else if(top>0.0 && t>0.5*room){"
            "vec3 edge=cb1_cm4_rgb(rgb,authored*(dg+sg*3.0*room),4.0*room*ipt.x,lms,q,u,false);"
            "float travel=dot(abs(boosted-edge),vec3(1.0/3.0));"
            "float width=max(top/8192.0,sqrt((top/8192.0)*travel));"
            "vec3 k=min(edge,boosted)/max(boosted,vec3(width));"
            "weight=smoothstep(0.0,1.0,min(k.r,min(k.g,k.b)));"
            "float span=max(q.r,max(q.g,q.b))-min(q.r,min(q.g,q.b));"
            "float m=gap/(4.0*hi+span);"
            "float joint=t<=0.75*m?t:m*(1.0-m/(16.0*t-8.0*m));"
            "float safe=room*(1.0-room/(4.0*t));t=safe+weight*max(joint-safe,0.0);}}\n"
            "#endif\n"
            /* Only omit the refinement when the authored gain is neutral. */
            "#ifdef CB1_L8_UNIT_SG\n"
            "if(t!=0.0)\n"
            "#endif\n"
            "{"
            "vec3 base=max(rgb,vec3(0.)),tail=vec3(0.);"
            "vec3 result=cb1_cm4_rgb(rgb,authored*(dg+sg*3.0*t),4.0*t*ipt.x,lms,q,u,false);\n"
            "#ifdef CB1_L8_COMPENSATED\n"
            /* If cancellation costs over 13 mantissa bits, repeat the transform
             * with compensated arithmetic. Never floor or bias the channel. */
            "float mag=max(max(result.r,result.g),max(result.b,max(rgb.r,max(rgb.g,rgb.b))));"
            /* Work in the same precision at either face and for the
             * anchor used to bring negative components back in gamut. */
            "if(any(lessThan(result,vec3(mag/8192.0))) || (t>0.0 && peak-mag<mag/8192.0)){\n"
            "result=l8refine(color.rgb,rgb,room,weight,base,tail);\n"
            "}\n"
            "#endif\n"
            "vec3 excess=result-peak;"
            /* Match the bounded display-linear projection in player_led_chroma. */
            "if(any(lessThan(result,vec3(0.0)))){"
            "\n#ifndef CB1_L8_COMPENSATED\n"
            "if(t!=0.0){"
                "vec2 v=pow(clamp(ipt.x*vec2(1.0+4.0*t,1.0),0.0,1.0),vec2(32.0/2523.0));"
                "vec2 l=max(v-3424.0/4096.0,0.0)/(2413.0/128.0-2392.0/128.0*v);"
                "base*=pow(l.x/max(l.y,1e-30),16384.0/2610.0);"
                "if(t<0.0)base=mix(base,vec3(10000.0*pow(l.x,16384.0/2610.0)),-3.0*t);"
            "}"
            "\n#endif\n"
            "vec3 delta=base-result,dist=abs(delta);"
            "vec3 sizes=max(base,abs(result));"
            "float noise=max(sizes.r,max(sizes.g,sizes.b))/8192.0;"
            "float floorDelta=max(1e-30,sqrt(noise*((dist.r+dist.g+dist.b)/3.0)));"
            /* Measure from the closer endpoint. Near the base, computing
             * 1 - hit/travel loses weak channels and can round past the face. */
            "vec3 hit=max(-result,vec3(0.0)),travel=max(delta,vec3(floorDelta));"
            "bool reverse=any(greaterThan(hit,0.5*travel));"
            "vec3 back=mix(base,vec3(floorDelta)+result,lessThan(delta,vec3(floorDelta)));"
            "vec3 f=(reverse?back:hit)/travel;"
            "float fraction=reverse?min(f.r,min(f.g,f.b)):max(f.r,max(f.g,f.b));"
            "vec3 amount=vec3(reverse?-fraction:fraction);"
            "vec3 point=CB1_CM4_FMA(amount,delta,reverse?base:result);"
            /* Near the upper face subtract the peak before the interpolation
             * rounds the high channel. Its excess also controls the weak one. */
            "excess=reverse?CB1_CM4_FMA(amount,delta,(base-peak)+tail):point-peak;"
            "result=mix(max(vec3(0.0),point),vec3(0.0),equal(f,vec3(fraction)));"
            "}"
            "float high=max(result.r,max(result.g,result.b));"
            "if(any(greaterThan(excess,vec3(0.0)))){"
            "vec3 delta=clamp(rgb,0.0,peak)-result;"
            "float travel=dot(abs(delta),vec3(1.0/3.0));"
            "float width=max(1e-30,sqrt((high/8192.0)*travel));"
            "vec3 distance=clamp((peak-rgb)-tail,0.0,peak)+excess;"
            "vec3 f=max(excess,vec3(0.0))/max(distance,vec3(width));"
            "float fraction=max(f.r,max(f.g,f.b));"
            "result=min(vec3(peak),result+fraction*max(delta,vec3(0.0)));"
            "}"
            "rgb=result;}\n"
            "#else\n"
            "float z=clamp(ipt.x/cb1_cm4_pq(vec3(peak)).x,0.0,1.0);"
            "float primary_log=log(2.0)*(cm4_shape.w+cm4_shape.z*(2.0*z-1.0));float g=0.0,turn=0.0;"
            "if(cm4_secondary_active!=0){float h=atan(ipt.z,ipt.y);\n"
            "float centres[6]=float[6](cm4_centres_a.x,cm4_centres_a.y,cm4_centres_a.z,cm4_centres_b.x,cm4_centres_b.y,cm4_centres_b.z);\n"
            "float gains[6]=float[6](cm4_gains_a.x,cm4_gains_a.y,cm4_gains_a.z,cm4_gains_b.x,cm4_gains_b.y,cm4_gains_b.z);\n"
            "float turns[6]=float[6](cm4_turns_a.x,cm4_turns_a.y,cm4_turns_a.z,cm4_turns_b.x,cm4_turns_b.y,cm4_turns_b.z);\n"
            "float sum=0.0;for(int i=0;i<6;i++){float w=exp(4.0*(cos(h-centres[i])-1.0));sum+=w;g+=w*gains[i];turn+=w*turns[i];}g/=sum;turn/=sum;}\n"
            /* Evaluate the adjustment directly; subtracting rotated IPT loses dark-channel precision. */
            "float gm=cb1_cm4_expm1(vec3(primary_log+g)).x,scale=gm+1.0;"
            "float sn=scale*sin(turn),half_sin=sin(turn*0.5),cc=CB1_CM4_FMA(scale,-2.0*half_sin*half_sin,gm);"
            "vec2 change=vec2(CB1_CM4_FMA(cc,authored.x,-sn*authored.y),CB1_CM4_FMA(cc,authored.y,sn*authored.x));\n"
            "rgb=cb1_cm4_rgb(rgb,change,0.0,lms,q,u,true);\n"
            "#endif\n"
            "}}\n"
            "#ifdef CB1_CROSS_GAMUT_TRIM\n"
            "rgb+=residual;\n"
            "#endif\n"
            "color.rgb=rgb/203.0;}\n"};
    return pl_shader_custom(sh,&trim) &&
        (!convert || player_led_convert(sh,authored,working,"player_led_from_trim"));
}

bool dvbridge_creative_cm4_shader(pl_shader sh,const struct dvbridge_cm4_coefficients *c)
{
    return sh && c && l8_source(sh,c,pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020),true) &&
        creative_cm4_shader(sh,c,NULL,NULL,false);
}

/* Use the mapped film texture for a local detail adjustment, before output
 * encoding or overlays. A common RGB gain preserves chromaticity and stays
 * within the mapped neighborhood's range, including at the display ceiling. */
static bool player_led_detail_shader(pl_shader sh,const struct pl_hook_params *p,const float area[4],
                                    float peak,float strength,int inferred)
{
    pl_tex image=p->tex;
    const int w=image->params.w, h=image->params.h;
    const pl_fmt coord=pl_find_fmt(p->gpu,PL_FMT_FLOAT,2,32,32,PL_FMT_CAP_VERTEX);
    if(!coord)return false;
    const float corners[4][2]={{0,0},{w,0},{0,h},{w,h}};
    const struct pl_shader_va position={.attr={.name="detail_pos",.fmt=coord},
        .data={corners[0],corners[1],corners[2],corners[3]}};
    const struct pl_shader_var vars[]={
        {.var=pl_var_vec4("detail_area"),.data=area,.dynamic=true},
        {.var=pl_var_int("detail_inferred"),.data=&inferred,.dynamic=true},
        {.var=pl_var_float("detail_peak"),.data=&peak,.dynamic=true},
        {.var=pl_var_float("detail_strength"),.data=&strength,.dynamic=true}};
    const struct pl_shader_desc rgb={
        .desc={.name="detail_image",.type=PL_DESC_SAMPLED_TEX},
        .binding={.object=image,.sample_mode=PL_TEX_SAMPLE_NEAREST}};
    const struct pl_custom_shader adjust={.input=PL_SHADER_SIG_NONE,.output=PL_SHADER_SIG_COLOR,
        .output_w=w,.output_h=h,.vertex_attribs=&position,.num_vertex_attribs=1,
        .variables=vars,.num_variables=4,.descriptors=&rgb,.num_descriptors=1,
        .description="Bounded player-led highlight detail",
        .header="float detail_max(vec3 v){return max(v.r,max(v.g,v.b));}\n",
        .body=
            "ivec2 lo=max(ivec2(ceil(detail_area.xy-0.5)),ivec2(0));\n"
            "ivec2 hi=min(ivec2(ceil(detail_area.zw-0.5))-1,textureSize(detail_image,0)-1);\n"
            "ivec2 pos=clamp(ivec2(detail_pos),ivec2(0),textureSize(detail_image,0)-1);color=texelFetch(detail_image,pos,0);float y=detail_max(color.rgb);\n"
            /* Inferred bars must not change the neighbours of the first
             * and last active rows. Blank them only after sampling. */
            "if(detail_inferred!=0){if(any(lessThan(pos,lo))||any(greaterThan(pos,hi)))"
            "color=vec4(0.0,0.0,0.0,1.0);lo=ivec2(0);hi=textureSize(detail_image,0)-1;}\n"
            "if(y>detail_peak*0.2 && all(greaterThanEqual(pos,lo)) && all(lessThanEqual(pos,hi))){\n"
            "vec3 a=texelFetch(detail_image,clamp(pos+ivec2(-1,0),lo,hi),0).rgb;\n"
            "vec3 b=texelFetch(detail_image,clamp(pos+ivec2(1,0),lo,hi),0).rgb;\n"
            "vec3 c=texelFetch(detail_image,clamp(pos+ivec2(0,-1),lo,hi),0).rgb;\n"
            "vec3 d=texelFetch(detail_image,clamp(pos+ivec2(0,1),lo,hi),0).rgb;\n"
            "vec3 low=min(color.rgb,min(min(a,b),min(c,d)));\n"
            "vec3 high=min(vec3(detail_peak),max(color.rgb,max(max(a,b),max(c,d))));\n"
            "float residual=y-0.25*(detail_max(a)+detail_max(b)+detail_max(c)+detail_max(d));\n"
            "float gate=smoothstep(0.2,0.65,y/detail_peak);\n"
            "float lower=0.0,upper=max(1.0,detail_peak/y);\n"
            "for(int i=0;i<3;i++){if(color.rgb[i]>0.0){lower=max(lower,low[i]/color.rgb[i]);upper=min(upper,high[i]/color.rgb[i]);}}\n"
            "color.rgb*=clamp(1.0+detail_strength*gate*residual/y,lower,upper);}\n"};
    return pl_shader_custom(sh,&adjust);
}

static float player_led_detail_strength(const struct pl_tone_map_params *tone,
    struct dvbridge_creative_plan *p,const struct dvbridge_cm4_coefficients *cm4)
{
    double mix=cm4->detail_mix;
    if(p->backend!=DVBRIDGE_CREATIVE_CM4){
        /* Tone Detail is disabled on the 100-nit reference trim.
         * Require an authored HDR value at every contributing endpoint. */
        const struct dvbridge_l2_detail *d=&p->l2_detail;
        if(!p->l1_present || d->state!=DVBRIDGE_DETAIL_NUMERIC || d->target_pq[0]<=2081)return 0;
        mix=cb1_trim_detail_mix(d->code);
    }
    if(!mix || tone->function!=&pl_tone_map_st2094_10){
        if(p->reason==DVBRIDGE_CREATIVE_SPATIAL_UNQUALIFIED)
            p->reason=mix ? DVBRIDGE_CREATIVE_DETAIL_NO_COMPRESSION : DVBRIDGE_CREATIVE_OK;
        return 0;
    }
    return mix*(tone->input_max-tone->output_max)/tone->input_max;
}

static void player_led_detail_receipt(struct dvbridge_creative_plan *plan)
{
    const unsigned field=1u<<5;
    const bool l8=plan->backend==DVBRIDGE_CREATIVE_CM4;
    struct dvbridge_creative_coverage *coverage=l8?&plan->l8_coverage:&plan->l2_coverage;
    if(!l8)plan->l2_detail.executed=true;
    plan->applied_levels|=1u<<(l8?8:2);
    coverage->applied|=coverage->present&field;
    coverage->preserved&=~field;
    if(plan->reason==DVBRIDGE_CREATIVE_SPATIAL_UNQUALIFIED)
        plan->reason=DVBRIDGE_CREATIVE_OK;
}

static void player_led_profile_receipt(struct dvbridge_creative_plan *plan,
                                       const struct dvbridge_cm4_coefficients *cm4, bool base_replaced)
{
    if (!base_replaced)
        return;
    plan->applied_levels &= ~(1u << 3);
    if (!cm4 || plan->backend != DVBRIDGE_CREATIVE_CM4)
        return;

    const unsigned colour = (cm4->chroma_base != 1 ? 1u << 3 : 0) |
                            (cm4->saturation_gain != 1 ? 1u << 4 : 0);
    plan->l8_coverage.applied &= colour;
    plan->l8_coverage.preserved = plan->l8_coverage.present & ~plan->l8_coverage.applied;
    if (!plan->l8_coverage.applied)
        plan->applied_levels &= ~(1u << 8);
    if (plan->reason == DVBRIDGE_CREATIVE_SPATIAL_UNQUALIFIED)
        plan->reason = DVBRIDGE_CREATIVE_OK;
}

static bool player_led_l2_receipt(struct dvbridge_creative_plan *plan, bool base_replaced,
                                  bool native_detail)
{
    const unsigned l2=1u<<2;
    if(!base_replaced || plan->backend==DVBRIDGE_CREATIVE_CM4)return false;
    /* A detail-only L2 has no applied bit until the spatial pass runs. */
    if(native_detail && plan->reason==DVBRIDGE_CREATIVE_SPATIAL_UNQUALIFIED)
        plan->reason=DVBRIDGE_CREATIVE_OK;
    if(!(plan->applied_levels&l2))return native_detail;

    /* The replacement skips L2 SOP. Only the saturation-gated colour pass remains. */
    plan->l2_coverage.applied &= plan->codes[4]!=2048 ? 0x18u : 0u;
    plan->l2_coverage.preserved=plan->l2_coverage.present&~plan->l2_coverage.applied;
    if(!plan->l2_coverage.applied)plan->applied_levels&=~l2;
    return !plan->l2_coverage.applied;
}

static const uint64_t reference_output_signature=0x4342315245460001ULL;
static const uint64_t reference_detail_signature=0x4342314445540001ULL;
static const uint64_t player_led_detail_signature=0x4342314445540002ULL;

static bool detail_hook_failed(struct pl_render_errors errors,uint64_t signature)
{
    for(int i=0;i<errors.num_disabled_hooks;i++)
        if(errors.disabled_hooks[i]==signature)return true;
    return false;
}

static struct pl_hook_res reference_detail(void *priv,const struct pl_hook_params *p)
{
    struct reference_hook *h=priv;
    pl_shader sh=pl_dispatch_begin(p->dispatch);
    h->detail_applied=player_led_detail_shader(sh,p,h->detail_area,
        cb1_hdr10_expert_linear_cap(&h->creative_plan.policy),h->detail,h->inferred) &&
        pl_shader_custom(sh,&(struct pl_custom_shader){.input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
            .header="bool dvbridge_signal_black;\n"
                    "vec3 dvbridge_reference_m2(vec3 v){return pow(v,vec3(78.84375));}\n",
            .body="dvbridge_signal_black=all(lessThanEqual(color.rgb,vec3(0.0)));\n"});
    if(!h->detail_applied){
        pl_dispatch_abort(p->dispatch,&sh);
        return (struct pl_hook_res){.failed=true};
    }
    h->scaled_shader=sh;
    if(h->quantize)h->quantize->scaled_shader=sh;
    if(h->studio_peak)pl_shader_cb1_sample_output_peak(sh,h->studio_peak,
        pl_raw_primaries_get(h->creative_target.primaries),h->rect);
    return (struct pl_hook_res){.output=PL_HOOK_SIG_COLOR,.sh=sh,.color=p->color,
        .repr=p->repr,.components=p->components,.rect=p->rect};
}

/* ST 2084. Form z=(1-v)/(1+v) directly from the PQ rational v.
 * This avoids rounding v near 1 before the large exponent. For
 * 0..10000 nits z <= 21/235, so the omitted terms in -2*atanh(z)
 * after z^7 contribute less than 1e-10 to log(v). */
/* Keep the 203-nit normalization in the log domain. Rounding a scaled
 * linear value before the PQ power can change a 12-bit transport code. */
#define PLAYER_LED_PQ_BODY \
    "{bvec3 positive=greaterThan(color.rgb,vec3(0.0));\n" \
    "vec3 l=log2(mix(vec3(1.0),color.rgb,positive))+log2(203.0/10000.0);\n" \
    "vec3 r=mix(vec3(0.0),exp2(l*(2610.0/16384.0)),positive);\n" \
    "vec3 z=21.0*(1.0-r)/(235.0+4805.0*r), u=z*z;\n" \
    "color.rgb=exp((-2523.0/16.0)*z*(1.0+u*(1.0/3.0+u*(1.0/5.0+u/7.0))));}\n"

/* Point profiles describe the result of the creative grade in display light. */
static bool player_led_grade(pl_shader sh,pl_shader_obj *state,
    const struct dvbridge_creative_plan *plan, const struct pl_tone_map_params *tone,
    const struct pl_color_space *target, const struct pl_cb1_luminance_curve *curve,
    bool *curve_rejected)
{
    if(!cb1_hdr10_expert_trim(sh,plan,target->primaries))return false;
    if(!curve || !curve->count)return true;
    /* Apply the display floor before building gains, even if a profile
     * was authored for a lower black level. */
    struct pl_cb1_luminance_curve points=*curve;
    for(unsigned i=0;i<points.count;i++)
        points.output[i]=fmaxf(points.output[i],plan->policy.expert_black_nits);
    const bool ok=pl_shader_cb1_display_curve_at_cap(sh,state,&points,tone,&target->hdr.prim,
        cb1_hdr10_expert_linear_cap(&plan->policy));
    *curve_rejected=!ok && !pl_shader_is_failed(sh);
    return ok;
}

/* Only bypass true signal black when every active stage leaves it black.
 * A raised luma must still go through colour and calibration in the shader. */
static bool profile_processes_black(const struct pl_cb1_processing *processing)
{
    if(!processing)return false;
    if(pl_cb1_processing_luma(processing,0)>0)return true;
    float black[3]={0};
    pl_cb1_processing_calibrate(processing,black);
    return black[0]>0 || black[1]>0 || black[2]>0;
}

/* Both carriers limit display luma before colour and gamma. The final RGB
 * guard also covers channel excursions introduced by those stages. */
static bool player_led_processing(pl_shader sh,pl_shader_obj *state,
    const struct pl_cb1_processing *processing,const struct pl_raw_primaries *primaries,
    const struct dvbridge_policy *policy,const struct pl_cb1_hdr_mapping *mapping)
{
    const float peak=policy->tv.peak_nits;
    const bool limited=mapping && pl_cb1_mapping_limits_output(*mapping);
    const float bound=limited && mapping->target_peak<peak ? mapping->target_peak : 0;
    if(!pl_shader_cb1_apply_processing_bounded(sh,state,processing,primaries,peak,
            cb1_hdr10_expert_linear_cap(policy),bound))return false;
    if(limited && pl_cb1_dynamic_mapping(mapping->mode))
        pl_shader_cb1_dynamic_cap(sh,mapping->target_peak);
    return true;
}

/* A rejected curve fails this frame. It must not disable the shared
 * output hook for subsequent profiles or clear unrelated errors. */
static void reset_rejected_curve(pl_renderer renderer,uint64_t signature)
{
    pl_renderer_reset_errors(renderer,&(struct pl_render_errors){
        .errors=PL_RENDER_ERR_HOOKS,.disabled_hooks=&signature,.num_disabled_hooks=1});
}

static struct pl_hook_res reference_output(void *priv, const struct pl_hook_params *p)
{
    struct reference_hook *h = priv;
    if (p->stage == PL_HOOK_SCALED) {
        /* Capture exact reconstructed/scaled black before IPT packing bias.
         * Color management must stay on this shader; otherwise fail closed. */
        if(h->master_codes && !decode_master_codes(p->sh,h->master_codes,h->master_depth))
            return (struct pl_hook_res){.failed=true};
        h->scaled_shader = p->sh;
        if (h->quantize)
            h->quantize->scaled_shader = p->sh;
        const float zero=0;
        struct pl_shader_var black_zero={.var=pl_var_float("reference_black_zero"),.data=&zero,.dynamic=true};
        struct pl_custom_shader capture = {.input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
            .header=h->enhanced ? "bool dvbridge_signal_black;\n"
                "vec3 dvbridge_reference_m2(vec3 v){vec3 v2=v*v,v4=v2*v2,v8=v4*v4,v16=v8*v8,v32=v16*v16,v64=v32*v32;"
                "return ((v64*v8)*v4)*v2*pow(v,vec3(0.84375));}\n" :
                "bool dvbridge_signal_black;\n"
                "vec3 dvbridge_reference_m2(vec3 v){return pow(v,vec3(78.84375));}\n",
            .variables=&black_zero,.num_variables=1,
            .body=p->color.transfer==PL_COLOR_TRC_PQ ?
                "vec3 z=pow(vec3(reference_black_zero),vec3(0.1593017578125));\n"
                "z=vec3(1.0)-0.1640625*(vec3(1.0)-z)/(vec3(1.0)+18.6875*z);\n"
                "dvbridge_signal_black=all(lessThanEqual(color.rgb,dvbridge_reference_m2(z)));\n" :
                "dvbridge_signal_black=all(lessThanEqual(color.rgb,vec3(0.0)));\n",
            .description="Retain exact signal black before Expert mapping"};
        h->failed = !pl_shader_custom(p->sh, &capture);
        if(h->expert){
            struct pl_cb1_luminance_curve authored={0};
            const struct pl_cb1_processing *processing=NULL;
            if(h->curve){
                authored=*h->curve;
                processing=authored.processing;
                authored.processing=NULL;
            }
            const bool replace = pl_cb1_hdr_mapping_active(authored.hdr_mapping);
            h->base_replaced=replace;
            struct pl_color_map_args args = {
                .src=h->creative_source,.dst=h->creative_target,.state=h->creative_state,
                .prelinearized=p->color.transfer==PL_COLOR_TRC_LINEAR,
                .cb1_tone_map=replace ? NULL : &h->expert_tone};
            if (replace)
                args.dst.hdr.min_luma = h->creative_plan.policy.expert_black_nits;
            else {
                args.cb1_tone_black_nits=h->creative_plan.policy.expert_black_nits;
                if (h->expert_tone.function==&pl_tone_map_clip &&
                    h->creative_plan.policy.expert_black_nits>0)
                    args.dst.hdr.min_luma=h->creative_plan.policy.expert_black_nits;
                args.cb1_cm4=h->expert_scene;
                memcpy(args.cb1_tone_shape,h->expert_shape,sizeof(args.cb1_tone_shape));
            }
            const float *sample_area=h->detail ? h->detail_area : h->rect;
            pl_shader_cb1_sample_source_peak(p->sh,h->studio_peak,&args.src,args.prelinearized,sample_area);
            h->failed|=!l8_source(p->sh,h->cm4,pl_raw_primaries_get(args.src.primaries),args.prelinearized);
            if (replace)
                pl_shader_color_map_cb1_curve_peak(p->sh, &h->creative_mapper, &args,
                    &authored, NULL, pl_cb1_dynamic_mapping(authored.hdr_mapping.mode) ?
                        h->dynamic_area : sample_area);
            else
                pl_shader_color_map_cb1_expert_mid_contrast(p->sh, &h->creative_mapper, &args,
                    NULL, h->shadow_offset, h->mid_contrast_bias);
            /* The adapter carries nominal RGB. Evaluate trims and the
             * output bound in the same display space as player_led_map. */
            const struct pl_raw_primaries *basis=pl_raw_primaries_get(h->creative_target.primaries);
            const struct pl_raw_primaries *display=&h->creative_target.hdr.prim;
            const bool edid=h->creative_plan.policy.lldv_edid_version;
            if(edid)h->failed|=!player_led_convert(p->sh,basis,display,"expert_to_display");
            if (h->cm4)
                h->failed |= !creative_cm4_shader(p->sh,h->cm4,display,
                                                   &h->creative_plan.cm4_output.primaries,replace);
            h->failed|=!player_led_grade(p->sh,h->creative_state,&h->creative_plan,&h->expert_tone,
                &h->creative_target,&authored,&h->curve_rejected);
            if(edid)h->failed|=!player_led_convert(p->sh,display,basis,"expert_from_display");
            if(h->studio_peak)pl_shader_cb1_sample_peak(p->sh,h->studio_peak,
                pl_raw_primaries_get(h->creative_target.primaries),sample_area);
            h->failed|=!player_led_processing(p->sh,h->creative_state,processing,basis,
                &h->creative_plan.policy,replace?&authored.hdr_mapping:NULL);
            if (!h->failed && h->studio_peak && !h->detail)
                pl_shader_cb1_sample_output_peak(p->sh,h->studio_peak,
                    pl_raw_primaries_get(h->creative_target.primaries),h->rect);
            if(h->detail && h->expert_tone.output_min==0 && !h->process_black)
                h->failed|=!pl_shader_custom(p->sh,&(struct pl_custom_shader){
                    .input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
                    .body="if(dvbridge_signal_black)color.rgb=vec3(0.0);\n"});
            const struct pl_custom_shader domain={.input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
                .output_w=abs(p->dst_rect.x1-p->dst_rect.x0),
                .output_h=abs(p->dst_rect.y1-p->dst_rect.y0),.body="",
                .description="Expert linear target carrier"};
            h->failed|=!pl_shader_custom(p->sh,&domain);
            return (struct pl_hook_res){.failed=h->failed,.output=PL_HOOK_SIG_COLOR,.sh=p->sh,
                .color=h->creative_target,.repr=p->repr,.components=p->components,.rect=p->rect};
        }
        return (struct pl_hook_res){.failed=h->failed,.output=PL_HOOK_SIG_NONE};
    }
    h->called = true;
    if (p->stage != PL_HOOK_PRE_OUTPUT || p->sh != h->scaled_shader ||
        p->color.transfer != PL_COLOR_TRC_LINEAR) {
        h->failed = true;
        return (struct pl_hook_res){.failed=true};
    }
    if (h->enhanced) {
        struct pl_shader_var params={.var=pl_var_vec4("enhanced_policy"),.data=h->enhancement,.dynamic=true};
        struct pl_custom_shader enhance={.input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
            .variables=&params,.num_variables=1,.description="Selective Adaptive nominal LINEAR policy",
            .header="#define CB1_ONSET vec2(0.02,0.25)\n",
            .body=
                "vec3 ev=color.rgb/enhanced_policy.x;\n"
                "float elo=min(ev.r,min(ev.g,ev.b)),ehi=max(ev.r,max(ev.g,ev.b));\n"
                /* Common-neutral contraction, not independent channel clipping. */
                "bool projected=elo<0.0 || ehi>1.0;\n"
                "if(projected){float a=clamp((elo+ehi)*0.5,0.0,1.0);vec3 d=ev-vec3(a);\n"
                "vec3 bound=vec3(1.0);for(int i=0;i<3;i++){if(d[i]>0.0)bound[i]=(1.0-a)/d[i];else if(d[i]<0.0)bound[i]=-a/d[i];}\n"
                "float t=min(1.0,min(bound.r,min(bound.g,bound.b)));ev=vec3(a)+t*d;\n"
                "for(int i=0;i<3;i++){if(bound[i]==t && d[i]!=0.0)ev[i]=d[i]>0.0?1.0:0.0;}\n"
                "elo=min(ev.r,min(ev.g,ev.b));ehi=max(ev.r,max(ev.g,ev.b));color.rgb=ev*enhanced_policy.x;}\n"
                "if(ehi>0.01){float shadow=smoothstep(0.01,0.02,ehi),onset=smoothstep(CB1_ONSET.x,CB1_ONSET.y,ehi);\n"
                "float m=ehi+enhanced_policy.y*enhanced_policy.w*shadow*onset*ehi*(1.0-ehi);\n"
                /* Keep neutral/no-brightness-change values untouched. */
                "if(m!=ehi || elo!=ehi){ev*=m/ehi;\n"
                "float lo=min(ev.r,min(ev.g,ev.b)),hi=max(ev.r,max(ev.g,ev.b)),g=(lo+hi)*0.5,c=(hi-lo)*0.5,h=min(g,1.0-g);\n"
                "if(c>0.0 && h>0.0){float t=min(1.0,c/h);float f=min(1.0+enhanced_policy.z*shadow*enhanced_policy.w*4.0*t*(1.0-t),h/c);ev=vec3(g)+f*(ev-vec3(g));}\n"
                "color.rgb=ev*enhanced_policy.x;}}\n"};
        h->failed = h->failed || !pl_shader_custom(p->sh,&enhance);
    }
    /* Preserve zero at OLED black unless a profile lifts it. */
    const int keep_black=!h->expert || (h->expert_tone.output_min==0 && !h->process_black);
    if(h->fit_peak>0){
        /* Kodi filters both LLDV carriers in display light. Defer the
         * container matrix and PQ until the final raster is available. */
        struct pl_shader_var fit_vars[]={
            {.var=pl_var_float("fit_peak"),.data=&h->fit_peak,.dynamic=true},
            {.var=pl_var_vec4("reference_area"),.data=h->rect,.dynamic=true},
            {.var=pl_var_int("reference_keep_black"),.data=&keep_black,.dynamic=true}};
        h->failed|=!pl_shader_custom(p->sh,&(struct pl_custom_shader){
            .input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
            .variables=fit_vars,.num_variables=3,
            .body="color.rgb/=fit_peak;\n"
                  "if((dvbridge_signal_black && reference_keep_black!=0) || "
                  "gl_FragCoord.x<reference_area.x || gl_FragCoord.x>=reference_area.z || "
                  "gl_FragCoord.y<reference_area.y || gl_FragCoord.y>=reference_area.w)color=vec4(0,0,0,1);\n"});
        return (struct pl_hook_res){.failed=h->failed,.output=PL_HOOK_SIG_NONE};
    }
    struct pl_shader_var vars[] = {
        {.var=pl_var_mat3("reference_bt2020"),.data=&h->to_bt2020,.dynamic=true},
        {.var=pl_var_vec4("reference_area"),.data=h->rect,.dynamic=true},
        {.var=pl_var_int("reference_keep_black"),.data=&keep_black,.dynamic=true},
        {.var=pl_var_mat3("reference_xyz"),.data=&h->to_xyz,.dynamic=true},
    };
    /* A non-linear reconstruction already binds the same PQ encoder.
     * libplacebo rejects a second binding of a texture in one pass. */
    /* Share the analytic player-led encoder. A filtered PQ lookup can
     * cross a transport half-step even on a perfectly neutral FEL ramp. */
    const char *conversion_body = h->expert ?
        "color.rgb=CB1_REFERENCE_TRANSFORM(color.rgb);\n"
        "bvec3 zero=lessThanEqual(color.rgb,vec3(0.0));\n"
        PLAYER_LED_PQ_BODY
        "color.rgb=mix(color.rgb,vec3(0.0),zero);\n"
        "if((dvbridge_signal_black && reference_keep_black!=0) || gl_FragCoord.x<reference_area.x || gl_FragCoord.x>=reference_area.z || "
        "gl_FragCoord.y<reference_area.y || gl_FragCoord.y>=reference_area.w)color=vec4(0,0,0,1);\n" :
        "color.rgb=CB1_REFERENCE_TRANSFORM(color.rgb);\n"
        "bvec3 zero=lessThanEqual(color.rgb,vec3(0.0));\n"
        "vec3 v=pow(clamp(color.rgb*(203.0/10000.0),0.0,1.0),vec3(2610.0/16384.0));\n"
        "v=vec3(1.0)-(21.0/128.0)*(vec3(1.0)-v)/(vec3(1.0)+(2392.0/128.0)*v);\n"
        "color.rgb=mix(dvbridge_reference_m2(v),vec3(0.0),zero);\n"
        "if((dvbridge_signal_black && reference_keep_black!=0) || gl_FragCoord.x<reference_area.x || gl_FragCoord.x>=reference_area.z || "
        "gl_FragCoord.y<reference_area.y || gl_FragCoord.y>=reference_area.w)color=vec4(0,0,0,1);\n";
    struct pl_custom_shader conversion = {.input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
        .variables=vars,.num_variables=h->composed_matrix?3:4,
        .header=h->composed_matrix ? "#define CB1_REFERENCE_TRANSFORM(v) (reference_bt2020*(v))\n" :
            "#define CB1_REFERENCE_TRANSFORM(v) (reference_bt2020*(reference_xyz*(v)))\n",
        .description="Expert nominal LINEAR to BT2020 PQ before caller overlays",
        .body=conversion_body};
    h->failed = h->failed || !pl_shader_custom(p->sh, &conversion);
    if(h->expert){
        struct pl_shader_var var={.var=pl_var_float("expert_pq_ceiling"),.data=&h->expert_pq_cap,.dynamic=true};
        const struct pl_custom_shader cap={.input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
            .variables=&var,.num_variables=1,.description="Expert representable PQ ceiling before overlays",
            .body="color.rgb=clamp(color.rgb,0.0,expert_pq_ceiling);\n"};
        h->failed|=!pl_shader_custom(p->sh,&cap);
    }
    return (struct pl_hook_res){.failed=h->failed,.output=PL_HOOK_SIG_NONE};
}

/* Both rectangles are expressed in the raster being analyzed. */
static void intersect_analysis_area(float area[4],const float crop[4])
{
    if(!crop || !(crop[2]>crop[0]) || !(crop[3]>crop[1]))return;
    area[0]=fmaxf(area[0],crop[0]);
    area[1]=fmaxf(area[1],crop[1]);
    area[2]=fminf(area[2],crop[2]);
    area[3]=fminf(area[3],crop[3]);
}

static pl_dispatch picture_dispatch(struct dvbridge_renderer *r)
{
    if (!r->player_led_dispatch) {
        r->player_led_dispatch = pl_dispatch_create(NULL, r->gpu);
        if (r->player_led_dispatch)
            pl_dispatch_mark_cb1_stable_pq(r->player_led_dispatch, true);
    }
    return r->player_led_dispatch;
}

/* A flat black edge followed by a clear transition is a matte. Do not mask
 * fades, black frames or individual black pixels inside the movie. */
static unsigned matte_edge(const uint8_t *lines, unsigned n, bool reverse)
{
    for (unsigned i=0; i<n; ++i) {
        const uint8_t level=lines[(reverse ? n-1-i : i)*4];
        if (level) return level==255 ? i : 0;
    }
    return 0;
}

bool dvbridge_profile_picture_area(struct dvbridge_renderer *r, const struct pl_frame *source,
    const void *metadata, size_t bytes, struct dvbridge_geometry *g)
{
    if (!g) return false;
    memset(g->picture_bars, 0, sizeof(g->picture_bars));
    if (!g->ignore_l5) return true;
    if (!r || !source || source->num_planes<1 || !dvbridge_dv_bounds(metadata, bytes))
        return false;
    const struct pl_plane *plane=&source->planes[0];
    const int w=g->source_width, h=g->source_height, n=w>h ? w : h;
    const struct pl_bit_encoding b=source->repr.bits;
    if (w<1 || h<1 || n>4096 || !plane->texture || plane->texture->params.w<w ||
        plane->texture->params.h<h || b.color_depth<8 || b.sample_depth>16 ||
        b.bit_shift<0 || b.color_depth>b.sample_depth-b.bit_shift) return false;
    const int channel=plane->component_mapping[0]==0 ? 0 : 1; // Y416 stores U,Y,V
    if (channel>=plane->components || plane->component_mapping[channel]!=0) return false;
    const pl_fmt fmt=pl_find_fmt(r->gpu,PL_FMT_UNORM,4,8,8,
        PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE);
    pl_dispatch dp=picture_dispatch(r);
    if (!fmt || !dp || !pl_tex_recreate(r->gpu,&r->matte_lines,
        pl_tex_params(.w=n,.h=2,.format=fmt,.renderable=true,.host_readable=true)))
        return false;
    /* Only two short lines are read back. Blanks are measured in decoded
     * 10-bit code units, independent of container packing and plane padding. */
    const float unit=ldexpf(1.0f,b.color_depth+b.bit_shift-10)/((1u<<b.sample_depth)-1);
    const float black=av_dovi_get_header((const AVDOVIMetadata *)metadata)->bl_video_full_range_flag ? 0 : 64;
    const float limits[4]={w,h,(black+3)*unit,(black+10)*unit};
    const struct pl_shader_var vars[]={
        {.var=pl_var_vec4("edge_limits"),.data=limits,.dynamic=true},
        {.var=pl_var_int("edge_channel"),.data=&channel,.dynamic=true}};
    const struct pl_shader_desc input={.desc={.name="edge_input",.type=PL_DESC_SAMPLED_TEX},
        .binding={.object=plane->texture,.sample_mode=PL_TEX_SAMPLE_NEAREST}};
    pl_dispatch_reset_frame(dp);
    pl_shader sh=pl_dispatch_begin(dp);
    bool ok=sh && pl_shader_custom(sh,&(struct pl_custom_shader){
        .input=PL_SHADER_SIG_NONE,.output=PL_SHADER_SIG_COLOR,.output_w=n,.output_h=2,
        .descriptors=&input,.num_descriptors=1,.variables=vars,.num_variables=2,
        .description="Detect encoded picture borders",
        .body="bool column=gl_FragCoord.y<1.0; int line=int(gl_FragCoord.x);"
              "ivec2 dims=ivec2(column?edge_limits.xy:edge_limits.yx);"
              "int lit=0,detail=0;"
              "if(line<dims.x)for(int j=0;j<64;j++){"
              "ivec2 p=ivec2(line,(2*j+1)*dims.y/128);"
              "float y=texelFetch(edge_input,column?p:p.yx,0)[edge_channel];"
              "lit+=int(y>edge_limits.z);detail+=int(y>edge_limits.w);}"
              "color=vec4(lit<=3?0.0:detail>=13?1.0:0.5);"})
        && pl_dispatch_finish(dp,pl_dispatch_params(.shader=&sh,.target=r->matte_lines));
    pl_dispatch_abort(dp,&sh);
    uint8_t lines[2*4096*4];
    if (!ok || !pl_tex_download(r->gpu,pl_tex_transfer_params(.tex=r->matte_lines,.ptr=lines)))
        return false;
    unsigned *m=g->picture_bars;
    m[0]=matte_edge(lines,w,false);m[1]=matte_edge(lines,w,true);
    m[2]=matte_edge(lines+4*n,h,false);m[3]=matte_edge(lines+4*n,h,true);
    if (m[0]+m[1]+2>=(unsigned)w || m[2]+m[3]+2>=(unsigned)h) memset(m,0,sizeof(g->picture_bars));
    return true;
}

/* Count every pixel, including isolated titles between the profile detector's
 * sample columns. Each texel holds two row segments (top and bottom). */
static unsigned lldv_letterbox(struct dvbridge_renderer *r, const struct pl_frame *source,
    int w, int h)
{
    if (w<64 || w>4096 || h<32 || h>4096 || source->num_planes<1) return 0;
    const struct pl_plane *plane=&source->planes[0];
    const struct pl_bit_encoding b=source->repr.bits;
    if (!plane->texture || plane->texture->params.w<w || plane->texture->params.h<h ||
        b.color_depth<8 || b.sample_depth>16 || b.bit_shift<0 ||
        b.color_depth>b.sample_depth-b.bit_shift) return 0;
    const int channel=plane->component_mapping[0]==0 ? 0 : 1;
    if (channel>=plane->components || plane->component_mapping[channel]!=0) return 0;
    const int columns=(w+127)/128, rows=h/4;
    const pl_fmt fmt=pl_find_fmt(r->gpu,PL_FMT_UNORM,4,8,8,
        PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE);
    pl_dispatch dp=picture_dispatch(r);
    if (!fmt || !dp || !pl_tex_recreate(r->gpu,&r->matte_lines,
        pl_tex_params(.w=columns,.h=rows,.format=fmt,.renderable=true,.host_readable=true)))
        return 0;
    const float unit=ldexpf(1.0f,b.color_depth+b.bit_shift-10)/((1u<<b.sample_depth)-1);
    const float limits[4]={w,h,3.5f*unit,10.5f*unit};
    const float floor_limit=0.5f*unit;
    const struct pl_shader_var vars[]={
        {.var=pl_var_vec4("edge_limits"),.data=limits,.dynamic=true},
        {.var=pl_var_float("floor_limit"),.data=&floor_limit,.dynamic=true},
        {.var=pl_var_int("edge_channel"),.data=&channel,.dynamic=true}};
    const struct pl_shader_desc input={.desc={.name="edge_input",.type=PL_DESC_SAMPLED_TEX},
        .binding={.object=plane->texture,.sample_mode=PL_TEX_SAMPLE_NEAREST}};
    pl_dispatch_reset_frame(dp);
    pl_shader sh=pl_dispatch_begin(dp);
    bool ok=sh && pl_shader_custom(sh,&(struct pl_custom_shader){
        .input=PL_SHADER_SIG_NONE,.output=PL_SHADER_SIG_COLOR,.output_w=columns,.output_h=rows,
        .descriptors=&input,.num_descriptors=1,.variables=vars,.num_variables=3,
        .description="Check paired Dolby Vision letterbox edges",
        .body="int x0=int(gl_FragCoord.x)*128, y=int(gl_FragCoord.y);"
              "int bottom=int(edge_limits.y)-1-y; vec4 count=vec4(0.0);"
              "vec2 limits=vec2(y<8 ? floor_limit : edge_limits.z,edge_limits.w);"
              "for(int x=x0;x<min(x0+128,int(edge_limits.x));x++){"
              "float a=texelFetch(edge_input,ivec2(x,y),0)[edge_channel];"
              "float b=texelFetch(edge_input,ivec2(x,bottom),0)[edge_channel];"
              "count+=vec4(greaterThan(vec4(a,a,b,b),limits.xyxy));}"
              "color=count/255.0;"})
        && pl_dispatch_finish(dp,pl_dispatch_params(.shader=&sh,.target=r->matte_lines));
    pl_dispatch_abort(dp,&sh);
    uint8_t lines[32*1024*4];
    if (!ok || !pl_tex_download(r->gpu,pl_tex_transfer_params(.tex=r->matte_lines,.ptr=lines)))
        return 0;
    /* Require a black floor at both outer edges. Tolerate sparse codec
     * ringing only within four rows of a strong, symmetric transition. */
    int first_noise=rows;
    for (int y=0;y<rows;y++) {
        int count[4]={0};
        for (int x=0;x<columns;x++)
            for (int i=0;i<4;i++) count[i]+=lines[4*(y*columns+x)+i];
        if (count[1] || count[3])
            return y>=8 && !(y&1) && y-first_noise<=4 && count[1]>=w/4 && count[3]>=w/4 ? y : 0;
        if (count[0]>w/16 || count[2]>w/16) return 0;
        if ((count[0] || count[2]) && first_noise==rows) first_noise=y;
    }
    return 0;
}

/* A decoded P5 floor may carry coding noise. Keep its original luma checks
 * as a veto, then validate the reshaped intensity and both opponent channels.
 * For YCC require exact black in every reconstructed sample, including FEL. */
static unsigned reconstructed_edge(struct dvbridge_renderer *r, const struct pl_frame *source,
    const AVDOVIMetadata *m,size_t bytes,int w,int h)
{
    if(w<64 || w>4096 || h<32 || h>4096 || source->crop.x1!=w || source->crop.y1!=h ||
       !cb1_master_reference_transport(m,bytes))return 0;
    const bool ipt=dvbridge_dv_profile5(m);
    const bool residual=!av_dovi_get_header(m)->disable_residual_flag && !dvbridge_dv_is_mel(m);
    if(residual!=!!source->enhancement_layer)return 0;
    if(residual){
        const AVDOVIDataMapping *map=av_dovi_get_mapping(m);
        if(!map->nlq[0].vdr_in_max && !map->nlq[1].vdr_in_max && !map->nlq[2].vdr_in_max)return 0;
    }
    const int candidate=ipt ? lldv_letterbox(r,source,w,h) : 0;
    if(ipt && !candidate)return 0;
    const int rows=ipt ? candidate+1 : h/4, columns=(w+127)/128;
    const pl_fmt counts=pl_find_fmt(r->gpu,PL_FMT_UNORM,4,8,8,
        PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE);
    const unsigned caps=PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_SAMPLEABLE;
    pl_fmt fmt=pl_find_fmt(r->gpu,PL_FMT_UNORM,4,16,16,caps);
    if(!fmt)fmt=pl_find_fmt(r->gpu,PL_FMT_FLOAT,4,32,32,caps);
    pl_dispatch dp=picture_dispatch(r);
    /* Probe failures must not disable hooks on the playback renderer. */
    if(!r->matte_renderer)r->matte_renderer=pl_renderer_create(NULL,r->gpu);
    if(!r->matte_renderer || !counts || !fmt || !dp ||
       !pl_tex_recreate(r->gpu,&r->matte_codes,pl_tex_params(.w=w,.h=h,.format=fmt,
           .renderable=true,.sampleable=true)) ||
       !pl_tex_recreate(r->gpu,&r->matte_counts,pl_tex_params(.w=columns,.h=rows,
           .format=counts,.renderable=true,.host_readable=true)))return 0;
    const struct pl_shader_desc input={.desc={.name="master",.type=PL_DESC_SAMPLED_TEX},
        .binding={.object=r->matte_codes,.sample_mode=PL_TEX_SAMPLE_NEAREST}};
    uint8_t lines[32*1024*4];
    const bool clipped=w==3840 && h==2160;
    int edge=0,clean=rows;
    for(int side=0;side<2;side++){
        /* A clipped render discards the opposite side. Consume this side
         * before reconstructing the next. Smaller rasters render once. */
        if((!side || clipped) &&
           !cb1_master_probe_rows(r->matte_renderer,source,m,bytes,r->matte_codes,&r->reference_el,
                                  side?h-rows:0,side || !clipped ? h:rows))return 0;
        /* Count in VDR codes. Allow only sparse IPT noise away from the
         * final four coded rows, where chroma interpolation crosses the edge. */
        const float settings[4]={w,side?h-1:0,side?-1:1,candidate};
        const struct pl_shader_var var={.var=pl_var_vec4("border"),.data=settings,.dynamic=true};
        pl_dispatch_reset_frame(dp);
        pl_shader sh=pl_dispatch_begin(dp);
        bool ok=sh && pl_shader_custom(sh,&(struct pl_custom_shader){
            .input=PL_SHADER_SIG_NONE,.output=PL_SHADER_SIG_COLOR,.output_w=columns,.output_h=rows,
            .descriptors=&input,.num_descriptors=1,.variables=&var,.num_variables=1,
            .description="Verify Dolby Vision bars in reconstructed codes",
            .body="int x0=int(gl_FragCoord.x)*128, row=int(gl_FragCoord.y);"
                  "int y=int(border.y)+int(border.z)*row; bool ipt=border.w>0.0;"
                  "vec3 floorCode=vec3(ipt?0.0:256.0,2048.0,2048.0);"
                  "vec3 tolerance=!ipt?vec3(0.0):float(row)<border.w-4.0?"
                  "vec3(32.0,16.0,16.0):vec3(64.0,96.0,96.0);"
                  "vec3 count=vec3(0.0);"
                  "for(int x=x0;x<min(x0+128,int(border.x));x++){"
                  "vec3 v=round(texelFetch(master,ivec2(x,y),0).rgb*4095.0)-floorCode;"
                  "count+=vec3(any(greaterThan(abs(v),tolerance)),v.x>64.0,"
                  "any(greaterThan(abs(v),vec3(3.0))));}"
                  "color=vec4(count/255.0,1.0);"})
            && pl_dispatch_finish(dp,pl_dispatch_params(.shader=&sh,.target=r->matte_counts));
        pl_dispatch_abort(dp,&sh);
        if(!ok || !pl_tex_download(r->gpu,pl_tex_transfer_params(.tex=r->matte_counts,.ptr=lines)))
            return 0;
        int y=0;
        for(;y<rows;y++){
            int detail=0,lit=0,noise=0;
            for(int x=0;x<columns;x++){
                detail+=lines[4*(y*columns+x)];
                lit+=lines[4*(y*columns+x)+1];
                noise+=lines[4*(y*columns+x)+2];
            }
            if(ipt && (y<candidate-16 || y<candidate/2) && noise>w/2)return 0;
            if(detail && y<clean)clean=y;
            /* Preserve every non-black YCC row, including the resampling
             * halo immediately before a strong picture boundary. */
            if(y-clean>8)return 0;
            if(lit>=w/4){
                if((y&1) || (ipt && y!=candidate))return 0;
                break;
            }
        }
        if(y==rows || (side && edge!=y))return 0;
        edge=y;
    }
    if(ipt && clean!=candidate)return 0;
    return clean>=8 ? clean&~1 : 0;
}

void dvbridge_lldv_picture_area(struct dvbridge_renderer *r, const struct dvbridge_identity *id,
    const struct pl_frame *source, const void *metadata, size_t bytes, struct dvbridge_geometry *g)
{
    if (!r || !g || g->ignore_l5) return;
    memset(g->picture_bars,0,sizeof(g->picture_bars));
    const AVDOVIMetadata *m=metadata;
    /* An explicit full frame is authored too. A base layer alone cannot
     * guarantee that there is no detail in a separate enhancement layer. */
    bool infer=id && source && dvbridge_dv_bounds(m,bytes);
    for (int i=0;infer && i<m->num_ext_blocks;i++)
        if (av_dovi_get_ext(m,i)->level==5) infer=false;
    const int w=g->source_width,h=g->source_height;
    unsigned edge=infer ? reconstructed_edge(r,source,m,bytes,w,h) : 0;
    const bool match=edge && edge==r->letterbox.edge && w==r->letterbox.w && h==r->letterbox.h &&
        id->stream==r->letterbox.id.stream && id->revision==r->letterbox.id.revision;
    /* A redraw cannot confirm its own boundary. Never hold a mask over a
     * change of aspect ratio, a discontinuity or an ambiguous frame. */
    r->letterbox.confirmed=match && (id->picture==r->letterbox.id.picture+1 ||
        (id->picture==r->letterbox.id.picture && r->letterbox.confirmed));
    r->letterbox.id=id ? *id : (struct dvbridge_identity){0};
    r->letterbox.edge=edge;
    r->letterbox.w=w;
    r->letterbox.h=h;
    if (r->letterbox.confirmed) g->picture_bars[2]=g->picture_bars[3]=edge;
}

static bool reference_area(float rect[4], const void *metadata,
                           struct dvbridge_geometry g,bool player_led,bool *inferred)
{
    int width,height;float crop[4],dest[4];
    if(!dvbridge_geometry_raster(g,&width,&height) || !dvbridge_geometry_source(g,crop) ||
       !dvbridge_geometry_destination(g,dest) ||
       g.x<0 || g.x>width || g.y<0 || g.y>height || g.width<=0 || g.width>width-g.x ||
       g.height<=0 || g.height>height-g.y)return false;
    unsigned l=0,r=0,t=0,b=0,count=0;
    bool conflict=false;
    const AVDOVIMetadata *m=metadata;
    if (g.ignore_l5) {
        l=g.picture_bars[0];r=g.picture_bars[1];t=g.picture_bars[2];b=g.picture_bars[3];
    }
    for (int i=0;!g.ignore_l5 && i<m->num_ext_blocks;i++) {
        const AVDOVIDmData *e=av_dovi_get_ext(m,i);
        if (e->level!=5) continue;
        if (count++) {
            if(!player_led)return false;
            conflict|=l!=e->l5.left_offset || r!=e->l5.right_offset ||
                      t!=e->l5.top_offset || b!=e->l5.bottom_offset;
        }else {
            l=e->l5.left_offset;r=e->l5.right_offset;t=e->l5.top_offset;b=e->l5.bottom_offset;
        }
    }
    if(inferred)*inferred=false;
    if (player_led && !g.ignore_l5 && !count) {
        if(inferred)*inferred=g.picture_bars[2]!=0;
        t=g.picture_bars[2];b=g.picture_bars[3];
    }
    if (conflict || l>=(unsigned)g.source_width || r>=(unsigned)g.source_width-l ||
        t>=(unsigned)g.source_height || b>=(unsigned)g.source_height-t) {
        if(!player_led)return false;
        l=r=t=b=0;
    }
    double sx=(dest[2]-dest[0])/(double)(crop[2]-crop[0]),sy=(dest[3]-dest[1])/(double)(crop[3]-crop[1]);
    rect[0]=dest[0]+(fmax(l,crop[0])-crop[0])*sx;
    rect[1]=dest[1]+(fmax(t,crop[1])-crop[1])*sy;
    rect[2]=dest[0]+(fmin(g.source_width-r,crop[2])-crop[0])*sx;
    rect[3]=dest[1]+(fmin(g.source_height-b,crop[3])-crop[1])*sy;
    /* A valid aperture entirely outside the crop has no active pixels. */
    if(rect[0]>=rect[2] || rect[1]>=rect[3]){
        if(!player_led)return false;
        memset(rect,0,4*sizeof(*rect));
    }
    return true;
}

/* Native visible source mapped onto the complete output carrier. */
static bool picture_crop(pl_rect2df *rect,struct dvbridge_geometry geometry,pl_tex input)
{
    float crop[4],dest[4];int width,height;
    if(!input || geometry.width<=0 || geometry.height<=0 ||
       !dvbridge_geometry_raster(geometry,&width,&height) ||
       !dvbridge_geometry_source(geometry,crop) ||
       !dvbridge_geometry_destination(geometry,dest))return false;
    double fx=(double)input->params.w/geometry.source_width;
    double fy=(double)input->params.h/geometry.source_height;
    double sx=(crop[2]-crop[0])*fx/(dest[2]-dest[0]);
    double sy=(crop[3]-crop[1])*fy/(dest[3]-dest[1]);
    *rect=(pl_rect2df){crop[0]*fx-dest[0]*sx,crop[1]*fy-dest[1]*sy,
        crop[0]*fx+(width-dest[0])*sx,crop[1]*fy+(height-dest[1])*sy};
    return true;
}

static bool configure_target(struct dvbridge_renderer *r,struct dvbridge_geometry geometry)
{
    float crop[4],dest[4];
    if(!r || !dvbridge_geometry_raster(geometry,&r->target_width,&r->target_height) ||
       !dvbridge_geometry_source(geometry,crop) ||
       !dvbridge_geometry_destination(geometry,dest))return false;
    r->target_identity=!dest[0] && !dest[1] && dest[2]==r->target_width &&
        dest[3]==r->target_height && geometry.source_width==r->target_width &&
        geometry.source_height==r->target_height && !crop[0] && !crop[1] &&
        crop[2]==geometry.source_width && crop[3]==geometry.source_height;
    return true;
}

/* Never promote a detected profile mask or player placement to a new L5
 * when generating CM metadata with the override active. */
static const unsigned *output_area(const struct dvbridge_geometry *g, const unsigned margins[4])
{
    static const unsigned zero[4];
    return g->ignore_l5 ? zero : margins;
}

static struct dvbridge_geometry carrier_geometry(struct dvbridge_geometry source)
{
    int width=0,height=0;
    if(!dvbridge_geometry_raster(source,&width,&height))return (struct dvbridge_geometry){0};
    return (struct dvbridge_geometry){width,height,0,0,width,height,width,height,
        .ignore_l5=source.ignore_l5};
}

/* Source-grid work must not inherit the final display's crop or placement. */
static struct dvbridge_geometry source_geometry(struct dvbridge_geometry source)
{
    int width=source.source_width,height=source.source_height;
    struct dvbridge_geometry g={width,height,0,0,width,height,width,height,
        .ignore_l5=source.ignore_l5};
    memcpy(g.picture_bars,source.picture_bars,sizeof(g.picture_bars));
    return g;
}

/* Allocate full-size RGB backing only for an actual consumer. */
static void clear_reference_cache(struct dvbridge_renderer *r)
{
    av_free(r->reference_cache.metadata);
    memset(&r->reference_cache,0,sizeof(r->reference_cache));
}

void dvbridge_render_dv_reference_curve_forget(struct dvbridge_renderer *r)
{
    if(!r)return;
    clear_reference_cache(r);
    if(r->dv.reference_curve)r->dv.reference_writable=true;
}

static bool ensure_rgb_format(struct dvbridge_renderer *r,pl_fmt fmt)
{
    clear_reference_cache(r);
    int width=r->target_width?r->target_width:3840;
    int height=r->target_height?r->target_height:2160;
    if(r->rgb && r->rgb->params.w==width && r->rgb->params.h==height &&
       r->rgb->params.format==fmt)return true;
    return fmt && pl_tex_recreate(r->gpu,&r->rgb,pl_tex_params(.w=width,.h=height,.format=fmt,
        .sampleable=true,.renderable=true,.blit_dst=true));
}

static bool ensure_rgb(struct dvbridge_renderer *r)
{
    return ensure_rgb_format(r,pl_find_fmt(r->gpu,PL_FMT_FLOAT,4,32,32,
        PL_FMT_CAP_RENDERABLE|PL_FMT_CAP_SAMPLEABLE));
}

static bool compact_reference_format(pl_fmt fmt)
{
    if(!fmt || fmt->type!=PL_FMT_UNORM || fmt->num_components!=4)return false;
    for(int i=0;i<4;i++)if(fmt->component_depth[i]!=16)return false;
    return true;
}

/* Only the final normalized PQ picture is reduced; reconstruction and all
 * other users of rgb retain their FP32 contract. Alpha carries validity. */
static bool ensure_reference_rgb(struct dvbridge_renderer *r,bool compact)
{
    if(!compact)return ensure_rgb(r);
    pl_fmt fmt=pl_find_fmt(r->gpu,PL_FMT_UNORM,4,16,16,
        PL_FMT_CAP_RENDERABLE|PL_FMT_CAP_SAMPLEABLE|PL_FMT_CAP_BLENDABLE);
    return (compact_reference_format(fmt) && ensure_rgb_format(r,fmt)) || ensure_rgb(r);
}

static bool p5_preserve_backing(struct dvbridge_renderer *r)
{
    if(!r->p5_native_pending)return true;
    if(!ensure_rgb(r))return false;
    pl_rect3d rect={.x1=r->p5_native->params.w,.y1=r->p5_native->params.h};
    pl_tex_blit(r->gpu,pl_tex_blit_params(.src=r->p5_native,.dst=r->rgb,.src_rc=rect,.dst_rc=rect));
    r->p5_native_pending=false;
    return true;
}

struct active_mask {
    struct dvbridge_renderer *ai_renderer;
    float rect[4];
    int raster[2];
    float maximum_pq, fit_peak, fit_limit;
    pl_matrix3x3 fit_to_bt2020;
    bool called, failed;
    const uint32_t *packets;
    uint32_t count, flip;
    pl_shader native_shader;
    bool early_mask, source_domain, source_overlay, straight_overlay, linear_output;
    bool reference_transport, exact_reference, profile5_transport, scaled_quad;
    bool display_linear;
    const struct dvbridge_policy *converted;
    bool ipt_quad, gui_quad, canonical_ipt, linear_zoom, fitted_gui;
    const struct cb1_master_ipt *ipt;
    const pl_tex *ipt_pq;
    pl_tex reference_target;
    pl_tex reference_source;
    pl_rect2df zoom_crop;
    pl_tex scaled_reference;
    pl_buf studio_peak;
    const struct pl_dovi_metadata *peak_dovi;
    unsigned peak_depth;
    float peak_rect[4];
    const struct pl_dovi_metadata *adaptive_codes;
    unsigned adaptive_depth;
    float adaptive_bounds[2];
    float scaled_rect[4];
    const struct dvbridge_native_overlay *overlay;
    float nonlinear[9], offset[3], linear[9];
};

static bool invert_overlay_matrix(pl_matrix3x3 *m)
{
    const float (*v)[3]=m->m;
    double d=(double)v[0][0]*(v[1][1]*v[2][2]-v[1][2]*v[2][1])-
             (double)v[0][1]*(v[1][0]*v[2][2]-v[1][2]*v[2][0])+
             (double)v[0][2]*(v[1][0]*v[2][1]-v[1][1]*v[2][0]);
    if (!isfinite(d) || fabs(d)<1e-8) return false;
    pl_matrix3x3_invert(m);
    for(int i=0;i<3;i++)for(int j=0;j<3;j++)
        if(!isfinite(m->m[i][j]))return false;
    return true;
}

/* Inverse of libplacebo's source-YCC to linear BT.2020 decode. */
static bool source_overlay_coefficients(struct active_mask *mask,
                                        const struct dvbridge_color *mapped)
{
    struct pl_color_repr post=mapped->repr;
    pl_color_repr_normalize(&post);
    pl_transform3x3 tr=pl_color_repr_decode(&post,NULL);
    pl_matrix3x3 linear={{{3.06441879f,-2.16597676f,.10155818f},
        {-.65612108f,1.78554118f,-.12943749f},{.01736321f,-.04725154f,1.03004253f}}};
    pl_matrix3x3_mul(&linear,&mapped->dovi.linear);
    if(!invert_overlay_matrix(&tr.mat) || !invert_overlay_matrix(&linear))return false;
    for(int i=0;i<3;i++) {
        mask->offset[i]=tr.c[i];
        for(int j=0;j<3;j++) {
            mask->nonlinear[j*3+i]=tr.mat.m[i][j];
            mask->linear[j*3+i]=linear.m[i][j];
        }
    }
    return true;
}

static struct pl_hook_res skip_inactive_area(struct active_mask *mask,
                                             const struct pl_hook_params *p)
{
    mask->native_shader = p->sh;
    struct pl_shader_var vars[] = {
        {.var=pl_var_vec4("early_area"), .data=mask->rect, .dynamic=true},
        {.var={.name="early_words", .type=PL_VAR_UINT, .dim_v=4, .dim_m=1, .dim_a=32*(mask->count ? mask->count : 1)},
         .data=mask->packets, .dynamic=true},
        {.var=pl_var_uint("early_count"), .data=&mask->count, .dynamic=true},
        {.var=pl_var_uint("early_flip"), .data=&mask->flip, .dynamic=true},
        {.var={.name="early_size",.type=PL_VAR_SINT,.dim_v=2,.dim_m=1,.dim_a=1},.data=mask->raster,.dynamic=true},
        {.var=pl_var_vec4("early_overlay"), .data=mask->overlay ? mask->overlay->rect : mask->rect,
         .dynamic=true}};
    struct pl_custom_shader shader = {
        .input=PL_SHADER_SIG_COLOR, .output=PL_SHADER_SIG_COLOR,
        .description="Skip reconstruction outside the DV active picture",
        .header=
            mask->linear_output ? "#define CB1_LINEAR_EARLY_OUTPUT 1\n" :
            (mask->profile5_transport || mask->ipt_quad) ? (mask->overlay ?
                "#define CB1_PROFILE5_TRANSPORT 1\n#define CB1_NATIVE_OVERLAY 1\n" :
                "#define CB1_PROFILE5_TRANSPORT 1\n") :
            mask->overlay ? "#define CB1_NATIVE_OVERLAY 1\n" : "",
        .variables=vars, .num_variables=6,
        .body=
        "ivec2 ep=ivec2(gl_FragCoord.xy); if(early_flip!=0u) ep.y=early_size.y-1-ep.y;\n"
        // Keep boundary pairs together: their chroma also uses the active neighbor.
        "int ex=ep.x&~1;\n"
        "#ifdef CB1_LINEAR_EARLY_OUTPUT\n"
        "int ey=ep.y&~1;\n"
        "bool outside=float(ex+1)<early_area.x || float(ex)>=early_area.z || float(ey+1)<early_area.y || float(ey)>=early_area.w;\n"
        "#else\n"
        "bool outside=float(ex+1)<early_area.x || float(ex)>=early_area.z || float(ep.y)<early_area.y || float(ep.y)>=early_area.w;\n"
        "#endif\n"
        "#ifdef CB1_NATIVE_OVERLAY\n"
        "outside=outside && !(float(ex)>=early_overlay.x && float(ex)<early_overlay.z && float(ep.y)>=early_overlay.y && float(ep.y)<early_overlay.w);\n"
        "#endif\n"
        "if(outside){\n"
        "#ifdef CB1_LINEAR_EARLY_OUTPUT\n"
        "return vec4(0.0,0.0,0.0,1.0);\n"
        "#else\n"
        "uint ei=uint(ep.y*early_size.x+ep.x), ek=ei/3072u, ev=0u;\n"
        "if(ek<early_count){uint eb=ei%1024u, ew=ek*128u+eb/8u;\n"
        "ev=(early_words[ew/4u][int(ew%4u)]>>(7u-eb%8u))&1u;}\n"
        "#ifdef CB1_PROFILE5_TRANSPORT\n"
        "if(ek<early_count)ev^=1u;\n"
        "return vec4(128.0,0.0,float(ev*16u),255.0)/255.0;\n"
        "#else\n"
        "return vec4(128.0,16.0,float(ev*16u),255.0)/255.0;\n"
        "#endif\n"
        "#endif\n}\n"};
    mask->failed = pl_shader_is_compute(p->sh) || !pl_shader_custom(p->sh, &shader);
    return (struct pl_hook_res){.failed=mask->failed, .output=PL_HOOK_SIG_NONE};
}

static bool clamp_picture(pl_shader shader,float maximum)
{
    if(maximum<=0)return true;
    struct pl_shader_var limit={.var=pl_var_float("picture_ceiling"),.data=&maximum,.dynamic=true};
    return pl_shader_custom(shader,&(struct pl_custom_shader){
        .input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,.variables=&limit,.num_variables=1,
        .body="color.rgb=clamp(color.rgb,0.0,picture_ceiling);\n"
              "color.rgb=mix(color.rgb,vec3(0),lessThanEqual(color.rgb,vec3(7.30956e-7)));\n",
        .description="Retain the HDR envelope after picture enlargement"});
}

/* Interpolate the reconstructed picture at native Kodi pixel centres. Using
 * fragment coordinates keeps the same phase on flipped framebuffers. */
static bool sample_native_zoom(pl_shader zoom,pl_tex plane,pl_rect2df crop,uint32_t flip)
{
    const int w=plane->params.w,h=plane->params.h;
    const float matrix[4]={crop.x0,crop.y0,(crop.x1-crop.x0)/w,(crop.y1-crop.y0)/h};
    /* Keep the /4095 normalization ahead of interpolation. Reassociation across
     * those operations changes half-way rounding at the carrier output. */
    const struct pl_shader_var vars[]={
        {.var=pl_var_vec4("zoom_affine"),.data=matrix,.dynamic=true},
        {.var=pl_var_uint("zoom_flip"),.data=&flip,.dynamic=true}};
    const struct pl_shader_desc native={.desc={.name="zoom_plane",.type=PL_DESC_SAMPLED_TEX},
        .binding={.object=plane,.sample_mode=PL_TEX_SAMPLE_NEAREST}};
    return pl_shader_custom(zoom,&(struct pl_custom_shader){
            .input=PL_SHADER_SIG_NONE,.output=PL_SHADER_SIG_COLOR,.output_w=w,.output_h=h,
            .descriptors=&native,.num_descriptors=1,.variables=vars,.num_variables=2,
            .header=plane->params.format->type==PL_FMT_UNORM?"#define CB1_ZOOM_UNORM 1\n":"",
            .body="vec2 p=gl_FragCoord.xy;vec2 dim=vec2(textureSize(zoom_plane,0));"
                  "if(zoom_flip!=0u)p.y=dim.y-p.y;"
                  "vec2 sample_pos=zoom_affine.xy+p*zoom_affine.zw;"
                  "vec2 st=sample_pos-.5;ivec2 lo=ivec2(floor(st)),hi=min(lo+1,ivec2(dim)-1);"
                  "lo=max(lo,ivec2(0));vec2 f=fract(st);"
                  "vec3 a=texelFetch(zoom_plane,lo,0).rgb;"
                  "vec3 b=texelFetch(zoom_plane,ivec2(hi.x,lo.y),0).rgb;"
                  "vec3 c=texelFetch(zoom_plane,ivec2(lo.x,hi.y),0).rgb;"
                  "vec3 d=texelFetch(zoom_plane,hi,0).rgb;"
                  "\n#ifdef CB1_ZOOM_UNORM\n"
                  "a=round(a*4095.0)/4095.0;b=round(b*4095.0)/4095.0;"
                  "c=round(c*4095.0)/4095.0;d=round(d*4095.0)/4095.0;"
                  "\n#endif\n"
                  "precise vec3 filtered=mix(mix(a,b,f.x),mix(c,d,f.x),f.y);color=vec4(filtered,1.0);"});
}

static struct pl_hook_res reuse_source_picture(struct active_mask *mask,const struct pl_hook_params *p)
{
    pl_shader sh=p->sh;
    if(mask->linear_zoom || mask->display_linear){
        const int w=mask->raster[0],h=mask->raster[1];
        pl_shader zoom=pl_dispatch_begin(p->dispatch);
        /* Use Kodi's unrounded rectangle, including fractional offsets and
         * letterboxing. Bind GL_LINEAR once, before the output transform. */
        bool sampled=zoom && (mask->display_linear ?
            pl_shader_sample_bilinear(zoom,pl_sample_src(.tex=mask->reference_source,
                .rect=mask->zoom_crop,.new_w=w,.new_h=h)) &&
            pl_shader_custom(zoom,&(struct pl_custom_shader){
                .input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
                .output_w=w,.output_h=h,.body="color.a=1.0;\n"}) :
            sample_native_zoom(zoom,mask->reference_source,mask->zoom_crop,mask->flip));
        if(!sampled){
            pl_dispatch_abort(p->dispatch,&zoom);
            return (struct pl_hook_res){.failed=mask->failed=true};
        }
        if(mask->linear_zoom && !mask->studio_peak && (mask->rect[1]>0 || mask->rect[3]<h)){
            struct pl_hook_params active=*p;active.sh=zoom;
            if(skip_inactive_area(mask,&active).failed){
                pl_dispatch_abort(p->dispatch,&zoom);
                return (struct pl_hook_res){.failed=true};
            }
        }
        pl_dispatch_abort(p->dispatch,&sh);
        return (struct pl_hook_res){.output=PL_HOOK_SIG_COLOR,.sh=zoom,.rect={0,0,w,h},
            .repr=p->repr,.color=p->color,.components=p->components};
    }
    pl_dispatch_abort(p->dispatch,&sh);
    return (struct pl_hook_res){.output=PL_HOOK_SIG_TEX,.tex=mask->reference_source,
        .repr=p->repr,.color=p->color,.components=p->components,.rect=p->rect};
}

static const char canonical_ipt_pack[] =
    "ivec2 p=ivec2(gl_FragCoord.xy);if(flip_y!=0u)p.y=raster_size.y-1-p.y;\n"
    "bool odd=(p.x&1)!=0;vec3 own=vec3(0),peer=vec3(0);\n"
    "#ifdef CB1_IPT_QUAD\n int fetches=1;\n#else\n int fetches=odd?2:1;\n#endif\n"
    "for(int i=0;i<fetches;i++){ivec2 q=ivec2(p.x-i,p.y);\n"
    "bool inside=float(q.x)>=active_area.x && float(q.x)<active_area.z && "
    "float(q.y)>=active_area.y && float(q.y)<active_area.w;\n"
    "vec3 rgb=inside?clamp(texelFetch(scaled_reference,q,0).rgb,0.0,1.0):vec3(0);\n"
    "#ifdef CB1_NATIVE_OVERLAY\n"
    "if(float(q.x)>=overlay_area.x && float(q.x)<overlay_area.z && "
    "float(q.y)>=overlay_area.y && float(q.y)<overlay_area.w){\n"
    "vec4 gui=texture(subtitle_gui,vec2((float(q.x)+.5)/float(raster_size.x),"
    "(float(raster_size.y-1-q.y)+.5)/float(raster_size.y)));\n"
    "#ifdef CB1_OVERLAY_PQ\n rgb=clamp(gui.rgb+rgb*(1.0-gui.a),0.0,1.0);\n"
    "#else\n if(gui.a>0.0)rgb=clamp(cb1_gui_pq(gui.rgb)*gui.a+rgb*(1.0-gui.a),0.0,1.0);\n"
    "#endif\n }\n#endif\n if(i==0)own=rgb;else peer=rgb;}\n"
    "color=cb1_carrier(cb1_packet(cb1_source_codes(own,peer,odd),uint(p.y*raster_size.x+p.x)));\n";

/* Public libplacebo hook/resource adapter for the replacement fused kernels. */
static struct pl_hook_res pack_active_area(void *priv, const struct pl_hook_params *p)
{
    struct active_mask *mask = priv;
    if(p->stage==PL_HOOK_RGB)return reuse_source_picture(mask,p);
    if (p->stage == PL_HOOK_NATIVE)
        return skip_inactive_area(mask, p);
    mask->called = true;
    if(!clamp_picture(p->sh,mask->maximum_pq))
        return (struct pl_hook_res){.failed=mask->failed=true};
    float ipt_decode[9]={0},ipt_linear[9]={0},ipt_encode[9]={0},ipt_offset[3]={0};
    if(mask->ipt)for(int i=0;i<3;i++) {
        ipt_offset[i]=mask->ipt->offset[i];
        for(int j=0;j<3;j++) {
            ipt_decode[j*3+i]=mask->ipt->decode[i*3+j];
            ipt_linear[j*3+i]=mask->ipt->linear[i*3+j];
            ipt_encode[j*3+i]=mask->ipt->encode[i*3+j];
        }
    }
    struct pl_shader_var vars[] = {
        {.var = pl_var_vec4("active_area"), .data = mask->rect, .dynamic = true},
        {.var = {.name="metadata_words", .type=PL_VAR_UINT, .dim_v=4, .dim_m=1, .dim_a=32*(mask->count ? mask->count : 1)},
         .data=mask->packets, .dynamic=true},
        {.var=pl_var_uint("packet_count"), .data=&mask->count, .dynamic=true},
        {.var=pl_var_uint("flip_y"), .data=&mask->flip, .dynamic=true},
        {.var={.name="raster_size",.type=PL_VAR_SINT,.dim_v=2,.dim_m=1,.dim_a=1},.data=mask->raster,.dynamic=true},
        {.var=pl_var_vec4("overlay_area"), .data=mask->overlay ? mask->overlay->rect : mask->rect, .dynamic=true},
        {.var=pl_var_mat3("overlay_decode"), .data=mask->nonlinear, .dynamic=true},
        {.var=pl_var_vec3("overlay_offset"), .data=mask->offset, .dynamic=true},
        {.var=pl_var_mat3("overlay_linear"), .data=mask->linear, .dynamic=true},
        {.var=pl_var_vec4("scaled_rect"), .data=mask->scaled_rect, .dynamic=true},
        {.var=pl_var_mat3("ipt_decode"), .data=ipt_decode, .dynamic=true},
        {.var=pl_var_mat3("ipt_linear"), .data=ipt_linear, .dynamic=true},
        {.var=pl_var_mat3("ipt_encode"), .data=ipt_encode, .dynamic=true},
        {.var=pl_var_vec3("ipt_offset"), .data=ipt_offset, .dynamic=true},
    };
    struct pl_shader_desc desc[6]={0};
    if(mask->overlay) {
        const char *names[]={"subtitle_gui","subtitle_degamma","subtitle_pq"};
        pl_tex textures[]={mask->overlay->texture,mask->overlay->degamma,mask->overlay->pq};
        for(int i=0;i<3;i++) {
            desc[i].desc.name=names[i];desc[i].desc.type=PL_DESC_SAMPLED_TEX;
            desc[i].binding.object=textures[i];
            desc[i].binding.sample_mode=PL_TEX_SAMPLE_LINEAR;
            desc[i].binding.address_mode=PL_TEX_ADDRESS_CLAMP;
        }
    }
    if(mask->scaled_reference){
        unsigned i=mask->overlay?3:0;
        desc[i]=(struct pl_shader_desc){.desc={.name="scaled_reference",.type=PL_DESC_SAMPLED_TEX},
            .binding={.object=mask->scaled_reference,.sample_mode=PL_TEX_SAMPLE_NEAREST}};
    }
    unsigned descriptors=(mask->overlay?3:0)+(mask->scaled_reference?1:0);
    if(mask->ipt)for(int i=0;i<2;i++)
        desc[descriptors++]=(struct pl_shader_desc){
            .desc={.name=i?"ipt_oetf":"ipt_eotf",.type=PL_DESC_SAMPLED_TEX},
            .binding={.object=mask->ipt_pq[i],.sample_mode=PL_TEX_SAMPLE_NEAREST}};
    char header[sizeof(CB1_CARRIER_GLSL CB1_PACKET_GLSL CB1_SOURCE_CODES_GLSL CB1_RGB_PIXEL_GLSL CB1_COMPOSITE_HEADER_GLSL CB1_MASTER_IPT_GLSL CB1_IPT_CODES_GLSL)+512];
    snprintf(header,sizeof(header),"%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s",
        mask->source_domain ? "#define CB1_SOURCE_DOMAIN 1\n" : "",
        mask->overlay ? "#define CB1_NATIVE_OVERLAY 1\n" : "",
        mask->overlay && mask->overlay->input_pq ? "#define CB1_OVERLAY_PQ 1\n" : "",
        mask->source_overlay ? "#define CB1_SOURCE_OVERLAY 1\n" : "",
        mask->straight_overlay ? "#define CB1_STRAIGHT_OVERLAY 1\n" :
        mask->fitted_gui ? "#define CB1_FITTED_GUI 1\n" : "",
        mask->reference_transport ? "#define CB1_REFERENCE_TRANSPORT 1\n" : "",
        mask->gui_quad ? "#define CB1_GUI_QUAD 1\n" : "",
        mask->scaled_reference ? "#define CB1_SCALED_REFERENCE 1\n" : "",
        mask->profile5_transport ? "#define CB1_SOURCE_BLACK 0.0\n" :
            "#define CB1_SOURCE_BLACK .0625\n",
        mask->scaled_quad || mask->ipt_quad ? "#define CB1_SCALED_QUAD 1\n" : "",
        mask->ipt_quad ? "#define CB1_IPT_QUAD 1\n" : "",
        mask->ipt && mask->ipt_pq[0]->params.format->num_components==1 ? "#define CB1_IPT_COMPACT 1\n" : "",
        mask->ipt ? CB1_MASTER_IPT_GLSL : "",
        mask->ipt ? "#define CB1_SOURCE_NEUTRAL (ipt_offset*(4096.0/4095.0))\n" :
            "#define CB1_SOURCE_NEUTRAL vec3(CB1_SOURCE_BLACK,.5,.5)\n",
        CB1_CARRIER_GLSL CB1_PACKET_GLSL CB1_RGB_PIXEL_GLSL,
        mask->ipt ? CB1_IPT_CODES_GLSL : CB1_SOURCE_CODES_GLSL,
        CB1_COMPOSITE_HEADER_GLSL
    );
    struct pl_custom_shader shader = {
        /* Fused AI already declares extensions before its image uniforms. */
        .prelude=!mask->scaled_quad && !mask->ipt_quad &&
            (mask->ai_renderer || mask->canonical_ipt || (!mask->gui_quad && mask->reference_transport)) ? NULL : "#extension GL_KHR_shader_subgroup_basic : require\n"
                 "#extension GL_KHR_shader_subgroup_quad : require\n",
        .header=header,
        .input=mask->scaled_reference?PL_SHADER_SIG_NONE:PL_SHADER_SIG_COLOR, .output=PL_SHADER_SIG_COLOR,
        .description="Exact full-raster DV transport without intermediate image",
        .output_w=mask->scaled_reference?mask->raster[0]:0,.output_h=mask->scaled_reference?mask->raster[1]:0,
        .variables=vars, .num_variables=
            mask->ipt ? 14 : mask->scaled_reference ? 10 : mask->overlay ? 9 : 5,
        .descriptors=desc, .num_descriptors=descriptors,
        .body=mask->canonical_ipt ? canonical_ipt_pack : CB1_COMPOSITE_BODY_GLSL};
    // An early return must reach the transport target, never an intermediate image.
    mask->failed = mask->failed || p->stage != PL_HOOK_OUTPUT ||
                   ((mask->early_mask || mask->native_shader) && mask->native_shader != p->sh) || pl_shader_is_compute(p->sh) ||
                   !pl_shader_custom(p->sh, &shader);
    return (struct pl_hook_res){.failed=mask->failed, .output=PL_HOOK_SIG_NONE};
}

/* Materialize resized reference codes so both packed pixels share chroma. */
static struct pl_hook_res pack_scaled_reference(void *priv,const struct pl_hook_params *p)
{
    struct active_mask *mask=priv;
    if(!p->tex || fabsf(p->rect.x1-p->rect.x0)!=mask->raster[0] || fabsf(p->rect.y1-p->rect.y0)!=mask->raster[1])
        return (struct pl_hook_res){.failed=true};
    mask->scaled_reference=p->tex;
    mask->scaled_rect[0]=p->rect.x0;mask->scaled_rect[1]=p->rect.y0;
    mask->scaled_rect[2]=(p->rect.x1-p->rect.x0)/mask->raster[0];
    mask->scaled_rect[3]=(p->rect.y1-p->rect.y0)/mask->raster[1];
    pl_shader sh=pl_dispatch_begin(p->dispatch);
    struct pl_hook_params sampled=*p;sampled.sh=sh;
    struct pl_hook_res result=pack_active_area(priv,&sampled);
    if(result.failed){pl_dispatch_abort(p->dispatch,&sh);return result;}
    return (struct pl_hook_res){.output=PL_HOOK_SIG_COLOR,.sh=sh,
        .repr=p->repr,.color=p->color,.components=4,.rect=p->rect};
}

/* Initialize the carrier before fused reconstruction into an unscaled viewport. */
static struct pl_hook_res pack_placed_reference(void *priv,const struct pl_hook_params *p)
{
    struct active_mask *mask=priv;
    if(p->stage==PL_HOOK_OUTPUT)return pack_active_area(priv,p);
    struct active_mask blank=*mask;
    pl_shader sh=pl_dispatch_begin(p->dispatch);
    bool ok=pl_shader_custom(sh,&(struct pl_custom_shader){
        .input=PL_SHADER_SIG_NONE,.output=PL_SHADER_SIG_COLOR,
        .output_w=mask->raster[0],.output_h=mask->raster[1],.body=mask->profile5_transport ?
            "color=vec4(0.0,.5,.5,1.0);" : "color=vec4(.0625,.5,.5,1.0);"});
    struct pl_hook_params output=*p;output.stage=PL_HOOK_OUTPUT;output.sh=sh;
    if(ok)ok=!pack_active_area(&blank,&output).failed;
    if(ok)ok=pl_dispatch_finish(p->dispatch,pl_dispatch_params(.shader=&sh,.target=mask->reference_target));
    pl_dispatch_abort(p->dispatch,&sh);
    mask->failed=!ok;
    return (struct pl_hook_res){.failed=!ok,.output=PL_HOOK_SIG_NONE};
}

static float spatial_limit(const struct pl_cb1_hdr_mapping *mapping,float peak)
{
    if(!mapping || !pl_cb1_dynamic_mapping(mapping->mode) ||
       !pl_cb1_mapping_limits_output(*mapping) || peak<=0)return 0;
    return fminf(mapping->target_peak/peak,1);
}

/* Converted sources have a BT.2020 maxRGB constraint. Clipping a negative
 * display channel or resampling can exceed it. Measure back in BT.2020,
 * applying just the common gain to display RGB before any overlays. */
static bool limit_converted_peak(pl_shader sh,float limit,const struct pl_raw_primaries *gamut)
{
    const struct pl_raw_primaries *bt2020=pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020);
    if(pl_raw_primaries_equal(gamut,bt2020)){
        pl_shader_cb1_dynamic_cap(sh,limit*PL_COLOR_SDR_WHITE);
        return true;
    }
    const pl_matrix3x3 matrix=pl_get_color_mapping_matrix(gamut,bt2020,PL_INTENT_RELATIVE_COLORIMETRIC);
    float columns[3][3];
    for(int i=0;i<3;i++)for(int j=0;j<3;j++)columns[j][i]=matrix.m[i][j];
    const struct pl_shader_var vars[]={
        {.var=pl_var_float("source_limit"),.data=&limit,.dynamic=true},
        {.var=pl_var_mat3("source_to_bt2020"),.data=columns,.dynamic=true}};
    return pl_shader_custom(sh,&(struct pl_custom_shader){
        .input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
        .variables=vars,.num_variables=2,
        .body="{vec3 v=source_to_bt2020*color.rgb;\n"
              " float peak=max(max(v.r,v.g),max(v.b,1e-8));\n"
              " color.rgb*=min(1.0,source_limit/peak);}\n"});
}

static struct pl_hook_res mask_active_area(void *priv, const struct pl_hook_params *p)
{
    struct active_mask *mask = priv;
    if(p->stage==PL_HOOK_RGB)return reuse_source_picture(mask,p);
    if (p->stage == PL_HOOK_NATIVE)
        return skip_inactive_area(mask,p);
    mask->called = true;
    if(mask->adaptive_codes){
        /* Preserve the decision before the linear surface rounds RGB to FP16.
         * Alpha is private to the reconstruction and never reaches transport. */
        const struct pl_shader_var bounds={.var=pl_var_vec2("bounds"),
            .data=mask->adaptive_bounds,.dynamic=true};
        if(!decode_master_codes(p->sh,mask->adaptive_codes,mask->adaptive_depth) ||
           !pl_shader_custom(p->sh,&(struct pl_custom_shader){
                .input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
                .variables=&bounds,.num_variables=1,
                .body="{vec3 rgb=color.rgb*203.0;float y=dot(rgb,vec3(.262700212,.677998072,.059301716));"
                      "color.a=(" CB1_DVE_OUTSIDE_BOUNDS ")?0.5:1.0;}\n",
                .description="Check P5 Adaptive bounds before storage"}))
            return (struct pl_hook_res){.failed=mask->failed=true};
    }
    /* A negative filter lobe can exceed a dynamic profile's maxRGB.
     * Reapply that constraint in its original space, before overlays. */
    if(mask->converted){
        const struct pl_raw_primaries gamut=cb1_display_primaries(mask->converted);
        if(!limit_converted_peak(p->sh,mask->fit_limit,&gamut))
            return (struct pl_hook_res){.failed=mask->failed=true};
    }else if(mask->fit_limit>0)
        pl_shader_cb1_dynamic_cap(p->sh,mask->fit_limit*PL_COLOR_SDR_WHITE);
    if(mask->fit_peak>0){
        struct pl_shader_var fit_vars[]={
            {.var=pl_var_float("fit_peak"),.data=&mask->fit_peak,.dynamic=true},
            {.var=pl_var_mat3("fit_to_bt2020"),.data=&mask->fit_to_bt2020,.dynamic=true}};
        if(!pl_shader_custom(p->sh,&(struct pl_custom_shader){
            .input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
            .variables=fit_vars,.num_variables=2,
            .body="color.rgb=clamp(fit_to_bt2020*color.rgb,0.0,1.0)*fit_peak;\n"
                  PLAYER_LED_PQ_BODY}))
            return (struct pl_hook_res){.failed=mask->failed=true};
    }
    if(!clamp_picture(p->sh,mask->maximum_pq))
        return (struct pl_hook_res){.failed=mask->failed=true};
    struct pl_shader_var variables[] = {
        {.var = pl_var_vec4("dvbridge_active"), .data = mask->rect, .dynamic = true},
        {.var={.name="mask_raster",.type=PL_VAR_SINT,.dim_v=2,.dim_m=1,.dim_a=1},.data=mask->raster,.dynamic=true}};
    struct pl_custom_shader shader = {
        .input = PL_SHADER_SIG_COLOR, .output = PL_SHADER_SIG_COLOR,
        .header = mask->linear_output ? "#define CB1_LINEAR_OUTPUT 1\n" :
            ((mask->display_linear && mask->flip) || (mask->ai_renderer && mask->ai_renderer->dv.ai_direct_flip)) ?
                "#define CB1_MASK_FLIP 1\n" : "",
        .body = "vec2 active_pos=gl_FragCoord.xy;\n#ifdef CB1_MASK_FLIP\nactive_pos.y=float(mask_raster.y)-active_pos.y;\n#endif\n"
                "if(active_pos.x < dvbridge_active.x || active_pos.x >= dvbridge_active.z || "
                "active_pos.y < dvbridge_active.y || active_pos.y >= dvbridge_active.w) "
                "color = vec4(0.0, 0.0, 0.0, 1.0);\n"
                "#ifdef CB1_LINEAR_OUTPUT\ncolor.rgb *= 203.0/10000.0;\n#endif\n",
        .variables = variables, .num_variables = 2,
        .description = "DV active picture blanking before target overlays"};
    mask->failed = p->stage != PL_HOOK_OUTPUT ||
        (mask->early_mask && (mask->native_shader != p->sh || pl_shader_is_compute(p->sh))) ||
        !pl_shader_custom(p->sh, &shader);
    return (struct pl_hook_res){.failed = mask->failed, .output = PL_HOOK_SIG_NONE};
}

struct dvbridge_renderer *dvbridge_renderer_create(pl_gpu gpu)
{
    if (!gpu || pl_cb1_curve_abi()!=PL_CB1_CURVE_ABI || pl_cb1_processing_abi()!=PL_CB1_PROCESSING_ABI ||
        pl_cb1_chroma_filter_abi()!=PL_CB1_CHROMA_FILTER_API ||
        pl_cb1_expert_tone_abi()!=PL_CB1_EXPERT_TONE_ABI)
        return NULL;
    struct dvbridge_renderer *r = calloc(1, sizeof(*r));
    if (!r)
        return NULL;
    r->gpu = gpu;
    // Query just the operation used here. libplacebo's global subgroup flag
    // requires arithmetic/clustered features that this fragment hook never uses.
    pl_opengl gl = pl_opengl_get(gpu);
    if (gl) {
        const char *vendor = (const char *)glGetString(GL_VENDOR);
        const char *renderer = (const char *)glGetString(GL_RENDERER);
        const bool intel=vendor && !strcmp(vendor,"Intel");
        /* Retain storage/overlap only on the driver with a measured gain. */
        r->reuse_authored_storage=intel;
        /* Intel benefits from analytic PQ for full-raster P5 and unscaled placed output. */
        r->authored_analytic_pq=intel;
        /* Authored FEL expansion reuses the measured radeonsi lookup recipe. */
        r->authored_fel_lookup=renderer && strstr(renderer,"radeonsi");
        /* Scalar tables retain exact samples; use them only on radeonsi. */
        r->master_ipt_compact=renderer && strstr(renderer,"radeonsi");
        // ADL-N RGBA16F conversion/interpolation was verified by GPU readback.
        r->exact_scaler_cache = intel &&
                                renderer && strstr(renderer, "(ADL-N)");
    }
    if (gl && pl_opengl_has_ext(gl, "GL_KHR_shader_subgroup")) {
        GLint size=0, stages=0, features=0;
        glGetIntegerv(0x9532, &size);
        glGetIntegerv(0x9533, &stages);
        glGetIntegerv(0x9534, &features);
        r->fragment_quad = size >= 4 && size <= 128 && !(size & (size-1)) &&
                           (stages & GL_FRAGMENT_SHADER_BIT) && (features & 0x81) == 0x81;
    }
    r->renderer = pl_renderer_create(NULL, gpu);
    r->context = dvbridge_create();
    pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
                             PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_SAMPLEABLE);
    if (!r->renderer || !r->context || !fmt) {
        dvbridge_renderer_destroy(r);
        return NULL;
    }
    return r;
}

void dvbridge_renderer_reset(struct dvbridge_renderer *r)
{
    if (!r)
        return;
    dvbridge_render_dv_policy_cancel(r);
    memset(&r->letterbox,0,sizeof(r->letterbox));
    r->dv_has_committed=false;
    r->sdr_l1_committed=(struct cb1_sdr_l1_history){0};
    reset_dynamic_peak(r);
    r->dynamic_unsupported = r->dynamic_retry_after_studio = false;
    r->enhanced_has_committed=false;
    dvbridge_candidate_destroy(r->pending);
    r->pending = NULL;
    r->ready = false;
    r->direct_output = false;
    r->packed = false;
    r->policy_ready = r->policy_has_committed = false;
    dvbridge_reset(r->context);
    if (r->renderer && !r->dv.active && !r->retired_packed.active) {
        cb1_processing_reset(&r->processing,r->gpu);
        pl_renderer_flush_cache(r->renderer);
        pl_renderer_reset_errors(r->renderer, NULL);
    }
}

void dvbridge_renderer_set_optimized_dv(struct dvbridge_renderer *r, bool enabled)
{
    if (r) r->optimized_dv = enabled;
}

void dvbridge_renderer_set_l2_trims_disabled(struct dvbridge_renderer *r,bool disabled)
{
    if(r)r->l2_trims_disabled=disabled;
}

void dvbridge_renderer_set_cmv40(struct dvbridge_renderer *r,const struct cb1_cmv40_options *options)
{
    if(r)r->cmv40=options?*options:(struct cb1_cmv40_options){0};
}

enum cb1_cmv40_status dvbridge_renderer_cmv40_status(const struct dvbridge_renderer *r)
{
    return r && r->ready?r->cmv40_status:CB1_CMV40_OFF;
}

void dvbridge_renderer_set_reference_el_source(struct dvbridge_renderer *r,const struct cb1_master_el_source *el)
{
    if(r)r->reference_el=el?*el:(struct cb1_master_el_source){0};
}

void dvbridge_renderer_set_fel_filter(struct dvbridge_renderer *r, enum dvbridge_fel_filter filter)
{
    if (r) r->fel_filter = filter>=DVBRIDGE_FEL_DEFAULT && filter<=DVBRIDGE_FEL_REFERENCE ? filter : DVBRIDGE_FEL_DEFAULT;
}

void dvbridge_renderer_set_processing_optimizations(struct dvbridge_renderer *r, bool enabled)
{
    if (r) r->processing_optimizations = enabled;
}

void dvbridge_renderer_set_overlay_visibility(struct dvbridge_renderer *r, bool visible,
                                               bool requires_full_raster)
{
    if (!r) return;
    r->explicit_l5=true;
    r->overlay_visible=visible;
    dvbridge_set_overlay_visible(r->context, requires_full_raster);
}

void dvbridge_renderer_set_overlay_visible(struct dvbridge_renderer *r, bool visible)
{
    dvbridge_renderer_set_overlay_visibility(r,visible,visible);
    if (r) r->explicit_l5=false;
}

void dvbridge_renderer_destroy(struct dvbridge_renderer *r)
{
    if (!r)
        return;
    dvbridge_render_dv_policy_cancel(r);
    if (r->owner) {
        struct dvbridge_retirement_owner *owner=r->owner;
        owner->attached=NULL;
        if (r->dv.active || r->retired_packed.active) { owner->lease=r;return; }
    }
    renderer_free(r);
}

/* Destroy wrappers before the immutable GL storage they borrow. */
static void dve_release_images(struct dvbridge_renderer *r)
{
    pl_tex_destroy(r->gpu,&r->ai_enhanced_stats);
    pl_tex_destroy(r->gpu,&r->ai_enhanced_native);
    pl_tex_destroy(r->gpu,&r->ai_enhanced_packed);
    glDeleteTextures(1,&r->ai_enhanced_stats_texture);r->ai_enhanced_stats_texture=0;
    glDeleteTextures(1,&r->ai_enhanced_native_texture);r->ai_enhanced_native_texture=0;
    pl_tex_destroy(r->gpu,&r->enhanced_rgb);
    glDeleteTextures(1,&r->enhanced_texture);r->enhanced_texture=0;
    glDeleteTextures(1,&r->enhanced_packed_texture);r->enhanced_packed_texture=0;
    glDeleteFramebuffers(1,&r->enhanced_packed_fbo);r->enhanced_packed_fbo=0;
}

bool dvbridge_renderer_finish_studio_analyzer(struct dvbridge_renderer *r, bool presented)
{
    if (!r || !r->studio_scope_active)
        return false;

    const int index = r->studio_scope_active - 1;
    r->studio_scope[index].pending = true;
    r->studio_scope[index].presented = presented;
    r->studio_scope_active = 0;
    r->studio_peak = NULL;
    r->studio_peak_id = (struct dvbridge_identity){0};
    return true;
}

bool dvbridge_renderer_begin_studio_analyzer(struct dvbridge_renderer *r,
    const struct dvbridge_identity *id)
{
    if (!r || r->studio_scope_failed || r->studio_peak_failed || !r->gpu ||
        r->gpu->limits.max_ssbo_size < PL_CB1_SCOPE_WORDS * sizeof(uint32_t) ||
        r->gpu->glsl.version < (r->gpu->glsl.gles ? 310 : 430))
        return false;

    if (r->studio_scope_active && dvbridge_identity_equal(id, &r->studio_peak_id))
        return true;
    dvbridge_renderer_finish_studio_analyzer(r, false);
    for (unsigned i = 0; i < sizeof(r->studio_scope) / sizeof(r->studio_scope[0]); ++i) {
        if (r->studio_scope[i].pending)
            continue;
        pl_buf *buffer = &r->studio_scope[i].buffer;
        static const uint32_t clear[PL_CB1_SCOPE_WORDS] = {0};
        if (!*buffer) {
            GLint blocks = 0;
            glGetIntegerv(GL_MAX_FRAGMENT_SHADER_STORAGE_BLOCKS, &blocks);
            if (blocks < 1)
                return false;
            *buffer = pl_buf_create(r->gpu, pl_buf_params(.size = sizeof(clear), .storable = true,
                .host_readable = true, .host_mapped = true, .initial_data = clear));
            if (!*buffer || !(*buffer)->data) {
                pl_buf_destroy(r->gpu, buffer);
                r->studio_scope_failed = true;
                return false;
            }
        } else {
            memcpy((*buffer)->data, clear, sizeof(clear));
        }
        pl_buf_destroy(r->gpu, &r->studio_peak);
        r->studio_peak = *buffer;
        r->studio_peak_id = *id;
        r->studio_peak_expansion = false;
        r->studio_expansion_sampled = false;
        r->studio_scope[i].identity = *id;
        r->studio_scope_active = i + 1;
        return true;
    }
    return false;
}

bool dvbridge_renderer_read_studio_analyzer(struct dvbridge_renderer *r,
    struct dvbridge_identity *id, uint32_t *words, size_t count)
{
    if (!r || count != PL_CB1_SCOPE_WORDS)
        return false;
    int earliest = -1;
    for (unsigned i = 0; i < sizeof(r->studio_scope) / sizeof(r->studio_scope[0]); ++i) {
        if (!r->studio_scope[i].pending)
            continue;
        if (!r->studio_scope[i].presented) {
            if (!pl_buf_poll(r->gpu, r->studio_scope[i].buffer, 0))
                r->studio_scope[i].pending = false;
            continue;
        }
        if (earliest < 0 ||
            r->studio_scope[i].identity.stream < r->studio_scope[earliest].identity.stream ||
            (r->studio_scope[i].identity.stream == r->studio_scope[earliest].identity.stream &&
             r->studio_scope[i].identity.picture < r->studio_scope[earliest].identity.picture))
            earliest = i;
    }
    if (earliest < 0 || pl_buf_poll(r->gpu, r->studio_scope[earliest].buffer, 0))
        return false;
    *id = r->studio_scope[earliest].identity;
    r->studio_scope[earliest].pending = false;
    memcpy(words, r->studio_scope[earliest].buffer->data, count * sizeof(*words));
    return true;
}

void dvbridge_renderer_begin_studio_peak_for_domain(struct dvbridge_renderer *r,
    const struct dvbridge_identity *id, bool source)
{
    if (!r || (!id && !r->studio_peak) ||
        (id && r->studio_peak && dvbridge_identity_equal(id,&r->studio_peak_id))) return;
    dvbridge_renderer_finish_studio_analyzer(r, false);
    pl_buf_destroy(r->gpu,&r->studio_peak);
    r->studio_peak_id=(struct dvbridge_identity){0};
    r->studio_peak_expansion=false;
    r->studio_expansion_sampled=false;
    if (!id || r->studio_peak_failed || !r->gpu || r->gpu->limits.max_ssbo_size < 512*sizeof(uint32_t) ||
        r->gpu->glsl.version < (r->gpu->glsl.gles ? 310 : 430)) return;
    GLint blocks=0;
    glGetIntegerv(GL_MAX_FRAGMENT_SHADER_STORAGE_BLOCKS,&blocks);
    if (blocks < 1) return;
    const uint32_t zero[768]={0};
    const size_t size = source && r->gpu->limits.max_ssbo_size >= sizeof(zero) ?
        sizeof(zero) : 512 * sizeof(uint32_t);
    r->studio_peak=pl_buf_create(r->gpu,pl_buf_params(.size=size,
        .storable=true,.host_readable=true,.initial_data=zero));
    if (r->studio_peak) r->studio_peak_id=*id;
}

void dvbridge_renderer_begin_studio_peak(struct dvbridge_renderer *r, const struct dvbridge_identity *id)
{
    dvbridge_renderer_begin_studio_peak_for_domain(r,id,false);
}

static bool read_studio_peak(struct dvbridge_renderer *r,
    const struct dvbridge_identity *id, float *nits, unsigned bank)
{
    uint32_t bins[256];
    if (!r || !id || !nits || !r->studio_peak ||
        r->studio_peak->params.size < (bank + 1) * sizeof(bins) ||
        !dvbridge_identity_equal(id,&r->studio_peak_id) ||
        pl_buf_poll(r->gpu,r->studio_peak,0) ||
        !pl_buf_read(r->gpu,r->studio_peak,bank * sizeof(bins),bins,sizeof(bins))) return false;
    uint32_t peak=0;
    for (unsigned i=0;i<256;i++) if (bins[i]>peak) peak=bins[i];
    if (!peak) return false;
    peak--;
    memcpy(nits,&peak,sizeof(peak));
    return isfinite(*nits) && *nits>=0;
}

bool dvbridge_renderer_read_studio_peak(struct dvbridge_renderer *r,
    const struct dvbridge_identity *id, float *nits)
{
    return read_studio_peak(r,id,nits,0);
}

bool dvbridge_renderer_read_studio_source_peak(struct dvbridge_renderer *r,
    const struct dvbridge_identity *id, float *nits)
{
    return read_studio_peak(r,id,nits,2);
}

bool dvbridge_renderer_read_studio_output_peak(struct dvbridge_renderer *r,
    const struct dvbridge_identity *id, float *nits)
{
    return read_studio_peak(r,id,nits,1);
}

bool dvbridge_renderer_studio_dynamic_peak(const struct dvbridge_renderer *r, float *scene, float *fallback, float *average)
{
    if(!r)return false;
    if(r->dv.reference_adaptive && r->dv.active && r->dv.ready && !r->dv.retiring){
        const struct cb1_dv_enhanced_plan *plan=&r->dv.enhanced_plan;
        *scene=pl_hdr_rescale(PL_HDR_PQ,PL_HDR_NITS,plan->analysis[1]/4095.0f);
        *fallback=plan->master;
        *average=pl_hdr_rescale(PL_HDR_PQ,PL_HDR_NITS,plan->analysis[2]/4095.0f);
        return true;
    }
    if (!r->dynamic_fallback_peak)
        return false;
    *scene = r->dynamic_unsupported ? -1 : r->dynamic_applied_peak;
    *fallback = r->dynamic_fallback_peak;
    *average = *scene > 0 ? r->dynamic_scene.average_nits : 0;
    return true;
}

static void renderer_free(struct dvbridge_renderer *r)
{
    dvbridge_renderer_finish_studio_analyzer(r, false);
    for (unsigned i = 0; i < sizeof(r->studio_scope) / sizeof(r->studio_scope[0]); ++i)
        pl_buf_destroy(r->gpu, &r->studio_scope[i].buffer);
    pl_buf_destroy(r->gpu,&r->studio_peak);
    reset_dynamic_peak(r);
    clear_reference_cache(r);
    cb1_sdr_expansion_destroy(&r->sdr_expansion);
    if(r->analysis_storage.mapped)
        dv_delete_storage(r->analysis_storage.buffers,r->analysis_storage.sampler,r->analysis_storage.mapped);
    cb1_processing_reset(&r->processing,r->gpu);
    glDeleteProgram(r->dv_analysis_program);
    glDeleteProgram(r->enhanced_program);
    glDeleteProgram(r->enhanced_previous_program);
    dvbridge_gl_packer_destroy(r->dv_transport_packer);
    dvbridge_candidate_destroy(r->pending);
    dvbridge_destroy(r->context);
    pl_tex_destroy(r->gpu, &r->rgb);
    for(int i=0;i<2;i++)pl_tex_destroy(r->gpu,&r->ipt_pq[i]);
    pl_tex_destroy(r->gpu, &r->p5_native);
    pl_tex_destroy(r->gpu, &r->native_picture);
    pl_tex_destroy(r->gpu, &r->matte_lines);
    pl_tex_destroy(r->gpu, &r->matte_codes);
    pl_tex_destroy(r->gpu, &r->matte_counts);
    pl_renderer_destroy(&r->matte_renderer);
    pl_tex_destroy(r->gpu, &r->ai_rgb);
    pl_tex_destroy(r->gpu, &r->enhanced_input);
    dve_release_images(r);
    glDeleteProgram(r->player_led_compute.program);
    if (r->player_led_compute.sampler)
        glDeleteSamplers(1, &r->player_led_compute.sampler);
    pl_dispatch_destroy(&r->player_led_dispatch);
    pl_renderer_destroy(&r->renderer);
    pl_shader_obj_destroy(&r->creative_state);
    free(r);
}

void dvbridge_renderer_set_spatial_fit(struct dvbridge_renderer *r,
    dvbridge_spatial_fit fit,void *priv)
{
    if(r){r->spatial_fit=fit;r->spatial_priv=priv;}
}

static bool fit_picture(struct dvbridge_renderer *r,const struct pl_frame *image,
    const struct pl_frame *target,struct pl_frame *fitted,bool *applied,unsigned required_bits,
    enum dvbridge_spatial_domain domain)
{
    *applied=false;
    if(!r->spatial_fit)return true;
    const pl_rect2df *s=&image->crop,*d=&target->crop;
    bool identity=s->x1-s->x0==d->x1-d->x0 && s->y1-s->y0==d->y1-d->y0 &&
        s->x0==floorf(s->x0) && s->y0==floorf(s->y0) &&
        d->x0==floorf(d->x0) && d->y0==floorf(d->y0) &&
        !image->rotation;
    if(identity)return true;
    if(image->num_planes!=1 || !image->planes[0].texture || target->num_planes!=1 ||
       !target->planes[0].texture ||
       !r->spatial_fit(r->spatial_priv,image,target,fitted,domain))return false;
    if(fitted->num_planes!=1 || !fitted->planes[0].texture || fitted->rotation ||
       !pl_color_repr_equal(&fitted->repr,&image->repr) ||
       !pl_color_space_equal(&fitted->color,&image->color))return false;
    pl_fmt format=fitted->planes[0].texture->params.format;
    if(!format || format->type!=PL_FMT_FLOAT || format->num_components<4 ||
       format->component_depth[0]<required_bits || format->component_depth[1]<required_bits ||
       format->component_depth[2]<required_bits)return false;
    if(domain==DVBRIDGE_SPATIAL_DISPLAY_LINEAR &&
       fitted->planes[0].texture==image->planes[0].texture){
        if(image->rotation || image->planes[0].flipped || !(format->caps & PL_FMT_CAP_LINEAR) ||
           memcmp(&fitted->crop,s,sizeof(*s)))return false;
        *fitted=*image;
    }else if(fitted->planes[0].texture->params.w!=target->planes[0].texture->params.w ||
       fitted->planes[0].texture->params.h!=target->planes[0].texture->params.h ||
       memcmp(&fitted->crop,d,sizeof(*d)))return false;
    *applied=true;
    return true;
}

static bool retire_failed_studio_peak(struct dvbridge_renderer *r)
{
    if (!r->studio_peak || r->dv.quarantined || r->retired_packed.quarantined || pl_gpu_is_failed(r->gpu))
        return false;
    if (r->studio_scope_active)
        r->studio_scope_failed = true;
    else
        r->studio_peak_failed = true;
    dvbridge_renderer_begin_studio_peak(r,NULL);
    pl_renderer_reset_errors(r->renderer,NULL);
    return true;
}

static bool render_video(struct dvbridge_renderer *r,const struct pl_frame *image,
    const struct pl_frame *target,const struct pl_render_params *params,
    const struct pl_cb1_luminance_curve *curve,pl_buf peak,const float rect[4])
{
    float full[4];
    if (!rect && peak && peak->params.size == PL_CB1_SCOPE_WORDS * sizeof(uint32_t)) {
        const pl_tex texture = target->planes[0].texture;
        if (texture) {
            full[0] = fminf(target->crop.x0,target->crop.x1);
            full[1] = fminf(target->crop.y0,target->crop.y1);
            full[2] = fmaxf(target->crop.x0,target->crop.x1);
            full[3] = fmaxf(target->crop.y0,target->crop.y1);
            if (full[2] <= full[0] || full[3] <= full[1]) {
                full[0] = full[1] = 0;
                full[2] = texture->params.w;
                full[3] = texture->params.h;
            }
            rect = full;
        }
    }
    return curve || peak ? pl_render_image_cb1_curve_peak(r->renderer,image,target,params,curve,peak,rect) :
                          pl_render_image(r->renderer,image,target,params);
}

static bool render_video_retry(struct dvbridge_renderer *r,const struct pl_frame *image,
    const struct pl_frame *target,const struct pl_render_params *params,
    const struct pl_cb1_luminance_curve *curve,pl_buf *hook_peak)
{
    bool ok=render_video(r,image,target,params,curve,hook_peak ? NULL : r->studio_peak,NULL);
    struct pl_cb1_luminance_curve fallback;
    if (r->studio_scope_active) {
        const struct pl_render_errors errors = pl_renderer_get_errors(r->renderer);
        if ((!ok || errors.errors || errors.num_disabled_hooks) && retire_failed_studio_peak(r)) {
            if (hook_peak) *hook_peak=NULL;
            ok=render_video(r,image,target,params,curve,NULL,NULL);
        }
    }
    if (curve && curve->dynamic_peak) {
        const struct pl_render_errors errors=pl_renderer_get_errors(r->renderer);
        if ((!ok || errors.errors || errors.num_disabled_hooks) && retire_dynamic_peak(r)) {
            fallback=dynamic_fallback(curve);
            curve=&fallback;
            ok=render_video(r,image,target,params,curve,hook_peak ? NULL : r->studio_peak,NULL);
        }
    }
    if (r->studio_peak) {
        const struct pl_render_errors errors=pl_renderer_get_errors(r->renderer);
        if ((!ok || errors.errors || errors.num_disabled_hooks) && retire_failed_studio_peak(r)) {
            if (hook_peak) *hook_peak=NULL;
            ok=render_video(r,image,target,params,curve,NULL,NULL);
        }
    }
    return ok;
}

static bool render_image(struct dvbridge_renderer *r,const struct pl_frame *image,
    const struct pl_frame *target,struct pl_render_params *params,
    struct active_mask *mask,struct reference_hook *reference,bool active_rows,
    const struct pl_cb1_luminance_curve *curve)
{
    if(active_rows && curve)return false;
    if(mask){mask->raster[0]=target->planes[0].texture->params.w;
        mask->raster[1]=target->planes[0].texture->params.h;}
    struct pl_frame fitted;
    bool spatial=false;
    /* P5 Standard shares the reference transport, not its exact storage contract. */
    unsigned required_bits=mask && mask->exact_reference?32:16;
    enum dvbridge_spatial_domain domain=mask && mask->source_domain ?
        DVBRIDGE_SPATIAL_DOVI_CARRIER : mask && mask->display_linear ?
        DVBRIDGE_SPATIAL_DISPLAY_LINEAR : DVBRIDGE_SPATIAL_COLOR;
    if(!(mask && mask->linear_zoom) &&
       !fit_picture(r,image,target,&fitted,&spatial,required_bits,domain))return false;
    struct pl_hook spatial_hooks[8];
    const struct pl_hook *spatial_hook_ptrs[8];
    struct pl_render_params spatial_params;
    if(spatial){
        if(params->num_hooks>8)return false;
        spatial_params=*params;params=&spatial_params;
        bool bilinear=domain==DVBRIDGE_SPATIAL_DISPLAY_LINEAR &&
            image->planes[0].texture==fitted.planes[0].texture;
        image=&fitted;
        if(bilinear){
            mask->reference_source=image->planes[0].texture;
            mask->zoom_crop=image->crop;
        }
        for(int i=0;i<params->num_hooks;i++){
            spatial_hooks[i]=*params->hooks[i];
            if(mask && params->hooks[i]->priv==mask && mask->reference_source){
                if(bilinear)spatial_hooks[i].stages|=PL_HOOK_RGB;
                else spatial_hooks[i].stages&=~PL_HOOK_RGB;
            }
            spatial_hook_ptrs[i]=&spatial_hooks[i];
        }
        params->hooks=spatial_hook_ptrs;
        params->cb1_quad_scaler=false;
        params->cb1_nearest_identity=true;
    }
    uint32_t optional=params->cb1_processing?params->cb1_processing->groups:0;
    bool processing_removed=false;
    const bool samples_peak=r->studio_peak && (curve || (mask && mask->studio_peak) ||
        (reference && reference->studio_peak));
    struct pl_cb1_luminance_curve fallback;
    const bool samples_dynamic = (curve && curve->dynamic_peak) ||
        (reference && reference->curve && reference->curve->dynamic_peak);
    const struct pl_hook *without_detail[8];
    const unsigned attempts=3+samples_peak+samples_dynamic+(reference && reference->detail);
    for(unsigned attempt=0;attempt<attempts;attempt++){
        if(mask){mask->called=mask->failed=false;mask->native_shader=NULL;}
        if(reference){reference->called=reference->failed=reference->detail_applied=false;
            reference->scaled_shader=NULL;}
        unsigned top=active_rows?(unsigned)mask->rect[1]:0;
        unsigned bottom=active_rows?(unsigned)mask->rect[3]:0;
        bool ok=active_rows?
            pl_render_image_cb1_active_rows(r->renderer,image,target,params,
                top,bottom):
            render_video(r,image,target,params,curve,mask && mask->source_domain ? NULL :
                (curve ? r->studio_peak : mask ? mask->studio_peak : NULL),mask ? mask->rect : NULL);
        struct pl_render_errors errors=pl_renderer_get_errors(r->renderer);
        ok=ok && !errors.errors && !errors.num_disabled_hooks &&
            (reference?reference->called && !reference->failed:mask->called && !mask->failed);
        if(reference && reference->curve_rejected){
            reset_rejected_curve(r->renderer,reference_output_signature);
            return false;
        }
        if(ok){
            if(processing_removed)r->processing_failed_groups|=optional;
            return true;
        }
        if(r->dv.quarantined || r->retired_packed.quarantined ||
           pl_gpu_is_failed(r->gpu))return false;
        if (r->studio_scope_active && samples_peak && retire_failed_studio_peak(r)) {
            if (mask) mask->studio_peak = NULL;
            if (reference) reference->studio_peak = NULL;
            continue;
        }
        if(reference && reference->detail &&
           (!reference->detail_applied || detail_hook_failed(errors,reference_detail_signature))){
            struct pl_render_params retry=*params;
            retry.num_hooks=0;
            for(int i=0;i<params->num_hooks;i++)
                if(params->hooks[i]->signature!=reference_detail_signature)
                    without_detail[retry.num_hooks++]=params->hooks[i];
            retry.hooks=without_detail;
            spatial_params=retry;
            params=&spatial_params;
            reference->detail=0;
            pl_renderer_reset_errors(r->renderer,NULL);
            continue;
        }
        /* Same-context ordered retry, before publication. Keep every lease;
         * the caller's completion fence covers every attempt. GUI failure
         * alone must not alter or blacklist the movie processing contract. */
        if (samples_dynamic && retire_dynamic_peak(r)) {
            if (reference && reference->curve && reference->curve->dynamic_peak) {
                fallback=dynamic_fallback(reference->curve);
                reference->curve=&fallback;
            } else if (curve) {
                fallback=dynamic_fallback(curve);
                curve=&fallback;
            }
            continue;
        }
        if (samples_peak && retire_failed_studio_peak(r)) {
            if(mask) mask->studio_peak=NULL;
            if (reference) reference->studio_peak=NULL;
            continue;
        }
        if(mask && mask->gui_quad)mask->gui_quad=false;
        else if(optional && params->cb1_processing){
            params->cb1_processing=NULL;processing_removed=true;
        }else return false;
        pl_renderer_reset_errors(r->renderer,NULL);
    }
    return false;
}

static struct dvbridge_candidate *prepare_picture_candidate(struct dvbridge_renderer *r,
    const void *metadata,size_t bytes,double pts,struct dvbridge_geometry geometry,
    bool paired,bool force_refresh,bool master,bool source_transport,bool ipt,bool disable_l2)
{
    struct dvbridge_candidate *(*prepare)(const struct dvbridge_context *,const void *,size_t,
        double,struct dvbridge_geometry,bool,bool)=ipt?dvbridge_prepare_ipt_output:
        master?dvbridge_prepare_master_source_output:
        source_transport?dvbridge_prepare_source_output:dvbridge_prepare_output;
    /* Validate the original through the exact existing transport path first:
     * filtering must not turn malformed or duplicate L2 into eligible input. */
    struct dvbridge_candidate *candidate=prepare(r->context,metadata,bytes,pts,geometry,paired,force_refresh);
    r->cmv40_status=CB1_CMV40_OFF;
    if(!candidate || (!disable_l2 && !r->cmv40.mode))return candidate;
    AVDOVIMetadata *output=NULL;size_t output_bytes=0;
    if(!cb1_cmv40_output(&r->cmv40,metadata,bytes,disable_l2,false,&output,&output_bytes,&r->cmv40_status)){
        r->cmv40_status=CB1_CMV40_REJECTED;
        if(!disable_l2)return candidate;
        dvbridge_candidate_destroy(candidate);return NULL;
    }
    if(!output)return candidate;
    struct dvbridge_candidate *changed=prepare(r->context,output,output_bytes,pts,geometry,paired,force_refresh);
    if(!changed && r->cmv40_status==CB1_CMV40_APPEND){
        /* Optional metadata must not reject a valid movie when the wire is full. */
        r->cmv40_status=CB1_CMV40_REJECTED;
        if(!disable_l2){av_free(output);return candidate;}
        output->num_ext_blocks-=4;
        changed=prepare(r->context,output,output_bytes,pts,geometry,paired,force_refresh);
    }
    dvbridge_candidate_destroy(candidate);
    av_free(output);
    return changed;
}

static struct pl_hook_res raw_studio_peak(void *priv,const struct pl_hook_params *p)
{
    const struct active_mask *mask=priv;
    if(!mask->studio_peak)return (struct pl_hook_res){.output=PL_HOOK_SIG_NONE};
    const bool saved=pl_shader_custom(p->sh,&(struct pl_custom_shader){
        .input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
        .header="vec4 cb1_peak_signal;\n",.body="cb1_peak_signal=color;\n"});
    if(!saved || !decode_master_codes(p->sh,mask->peak_dovi,mask->peak_depth))
        return (struct pl_hook_res){.failed=true};
    const struct pl_color_space source_light = {
        .primaries = PL_COLOR_PRIM_BT_2020, .transfer = PL_COLOR_TRC_LINEAR,
    };
    pl_shader_cb1_sample_source_peak(p->sh,mask->studio_peak,&source_light,true,mask->peak_rect);
    pl_shader_cb1_sample_peak(p->sh,mask->studio_peak,pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020),mask->peak_rect);
    return (struct pl_hook_res){.output=PL_HOOK_SIG_NONE,
        .failed=!pl_shader_custom(p->sh,&(struct pl_custom_shader){
            .input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
            .body="color=cb1_peak_signal;\n"})};
}

static bool player_led_options(struct cb1_hdr10_expert_plan *plan,
    struct dvbridge_cm4_coefficients *cm4,const struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy,const void *metadata,size_t bytes,bool paired,
    const struct pl_cb1_luminance_curve *curve)
{
    const bool replace=curve && pl_cb1_hdr_mapping_active(curve->hdr_mapping);
    if(!cb1_player_led_prepare_options(plan,cm4,policy,metadata,bytes,paired,r->l2_trims_disabled,replace))
        return false;
    if(!r->cmv40.mode)return true;
    struct cb1_cmv40_options options=r->cmv40;
    options.tv_peak=policy->tv.peak_nits;
    const uint64_t source_hash=plan->creative.source_hash;
    const uint32_t source_levels=plan->creative.preserved_levels;
    AVDOVIMetadata *effective=NULL;
    size_t effective_bytes=0;
    enum cb1_cmv40_status decision;
    bool ok=cb1_cmv40_output(&options,metadata,bytes,false,true,&effective,&effective_bytes,&decision);
    if(ok && effective)
        ok=cb1_player_led_prepare_options(plan,cm4,policy,effective,effective_bytes,paired,r->l2_trims_disabled,replace);
    av_free(effective);
    plan->creative.source_hash=source_hash;
    plan->creative.source_bytes=bytes;
    plan->creative.preserved_levels=source_levels;
    plan->creative.cmv40_status=ok?decision:CB1_CMV40_REJECTED;
    return true;
}

static void map_display_codes(struct dvbridge_color *mapped, const struct pl_frame *source,
                              const AVDOVIMetadata *metadata)
{
    /* Decoder planes carry integer BL/EL codes. Reshape and NLQ must use
     * those same units. Untagged float frames are already normalized. */
    const struct pl_bit_encoding bits=source->repr.bits;
    const unsigned depth=bits.color_depth?bits.color_depth:bits.sample_depth;
    if(depth==av_dovi_get_header(metadata)->bl_bit_depth)
        pl_map_dovi_metadata(&mapped->dovi,metadata);
}

static bool render_picture(struct dvbridge_renderer *r, const struct pl_frame *source,
                        const void *metadata, size_t bytes, double pts, double el_pts,
                        struct dvbridge_geometry geometry, pl_tex packed, bool flip,
                        const struct dvbridge_hdr10_session *session,
                        const struct dvbridge_policy *policy,
                        const struct dvbridge_native_overlay *overlay,bool force_refresh,
                        struct direct_output *direct,bool enhanced_reconstruction,
                        const struct pl_cb1_dovi_reference *master,bool p5_standard,
                        const struct cb1_master_ipt *ipt,struct active_mask *native_stage,
                        const struct pl_cb1_luminance_curve *curve,const float analysis_crop[4])
{
    if (!r)
        return false;
    r->cmv40_status=CB1_CMV40_OFF;
    if((session || policy || enhanced_reconstruction) &&
       (!policy || policy->mode!=DVBRIDGE_MODE_HDR10_EXPERT)){
        r->l2_trims_disabled=false;
        dvbridge_renderer_set_cmv40(r,NULL);
    }
    if (r->dv.active) {
        dvbridge_render_dv_policy_cancel(r);
        return false;
    }
    r->ready = false;
    r->direct_output = false;
    r->policy_ready = false;
    r->packed = packed != NULL;
    dvbridge_candidate_destroy(r->pending);
    r->pending = NULL;
    int target_width,target_height;
    if(!dvbridge_geometry_raster(geometry,&target_width,&target_height) ||
       (packed && (packed->params.w!=target_width || packed->params.h!=target_height)))return false;
    float visible_source[4],destination[4];
    if(!dvbridge_geometry_source(geometry,visible_source) ||
       !dvbridge_geometry_destination(geometry,destination))return false;
    bool cropped_source=visible_source[0]!=0 || visible_source[1]!=0 ||
        visible_source[2]!=geometry.source_width || visible_source[3]!=geometry.source_height ||
        destination[0]!=geometry.x || destination[1]!=geometry.y ||
        destination[2]!=geometry.x+geometry.width || destination[3]!=geometry.y+geometry.height;
    if (!source || !isfinite(pts) || source->num_planes < 1 || source->num_planes > 4 || source->rotation ||
        source->crop.x0 != 0 || source->crop.y0 != 0 ||
        source->crop.x1 != geometry.source_width || source->crop.y1 != geometry.source_height)
        return false;
    for (int p = 0; p < source->num_planes; ++p)
        if (!source->planes[p].texture)
            return false;
    const struct pl_frame *el = source->enhancement_layer;
    if (el) {
        if (el->num_planes < 1 || el->num_planes > 4 || el->rotation || el->enhancement_layer)
            return false;
        for (int p = 0; p < el->num_planes; ++p)
            if (!el->planes[p].texture)
                return false;
    }
    bool paired = source->enhancement_layer && isfinite(el_pts) && fabs(pts - el_pts) < 0.00001;
    struct dvbridge_color mapped;
    struct pl_color_space nominal;
    struct dvbridge_hdr10_metadata signal;
    struct dvbridge_creative_plan creative={0};
    struct cb1_hdr10_expert_plan expert={0};
    struct dvbridge_cm4_coefficients cm4;
    if (policy) {
        paired = source->enhancement_layer && pts == el_pts;
        if(policy->mode==DVBRIDGE_MODE_HDR10_EXPERT){
            if(!player_led_options(&expert,&cm4,r,policy,metadata,bytes,paired,curve))return false;
            mapped=expert.source;mapped.repr.dovi=&mapped.dovi;
            nominal=expert.target;signal=expert.signal;creative=expert.creative;
        }else{
        if (!dvbridge_reference_map(&mapped, &nominal, &signal, policy, metadata, bytes, paired))
            return false;
        }
    } else if (!dvbridge_map_color(&mapped, metadata, bytes, paired)) return false;
    // Other pipelines retain their FP32 backing; native direct transport needs none.
    if((session || policy || enhanced_reconstruction || native_stage || (!packed && !direct)) &&
       !(enhanced_reconstruction && r->reuse_authored_storage && r->enhanced_authored && r->enhanced_input) &&
       !ensure_rgb(r))return false;
    struct pl_cb1_dovi_reference raw;
    /* A single P5 highlight can veto expansion for the whole picture.
     * Reconstruct its authored codes just as Master Reference does before
     * either path measures RGB. Keep scaled pictures on the scaler path. */
    const bool adaptive_p5=enhanced_reconstruction && r->enhanced_linear &&
        !source->enhancement_layer && !cropped_source &&
        !geometry.x && !geometry.y && geometry.width==target_width && geometry.height==target_height &&
        geometry.source_width==target_width && geometry.source_height==target_height &&
        dvbridge_dv_profile5_transport(metadata) &&
        dvbridge_renderer_supports_mode(r,DVBRIDGE_MODE_MASTER_REFERENCE) &&
        cb1_master_reference_map(&raw,metadata,bytes,false)==CB1_MASTER_READY && !raw.residual &&
        pl_cb1_dovi_reference_frame_supported(source,raw.bl_depth);
    if(!adaptive_p5){
        if(session || policy || r->sdr_reconstruction || enhanced_reconstruction)
            map_display_codes(&mapped,source,metadata);
        else
            mapped.dovi.cb1_native_bounds=true;
    }
    if (policy && policy->mode == DVBRIDGE_MODE_HDR10_EXPERT) {
        /* Reconstructed FEL and decoder planes use different code origins. */
        expert.source.dovi.cb1_canonical_rgb = dvbridge_dv_source_matches_output(metadata);
        mapped.dovi.cb1_canonical_rgb = expert.source.dovi.cb1_canonical_rgb;
    }
    unsigned margins[4]={0};
    float policy_area[4];
    bool inferred=false;
    if (policy) {
        if (policy->mode==DVBRIDGE_MODE_ENHANCED_DV) {
            if (!dvbridge_frame_area(margins,metadata,bytes,geometry)) return false;
            policy_area[0]=margins[0];policy_area[1]=margins[2];
            policy_area[2]=target_width-margins[1];policy_area[3]=target_height-margins[3];
        } else if (!reference_area(policy_area,metadata,geometry,policy->mode==DVBRIDGE_MODE_HDR10_EXPERT,&inferred)) return false;
    }
    if (session) {
        if (!dvbridge_frame_area(margins, metadata, bytes, geometry))
            return false;
        const AVDOVIMetadata *m = metadata;
        unsigned l1_count = 0;
        for (int i = 0; i < m->num_ext_blocks; ++i)
            if (av_dovi_get_ext(m, i)->level == 1 && ++l1_count > 1)
                return false;
    } else if (!policy) {
        if (!dvbridge_frame_area(margins,metadata,bytes,geometry))
            return false;
    }
    struct pl_frame image = *source;
    mapped.repr.bits = source->repr.bits;
    mapped.repr.alpha = source->repr.alpha;
    image.repr = mapped.repr;
    image.color = mapped.color;
    image.profile = (struct pl_icc_profile){0};
    image.icc = NULL;
    image.lut = NULL;
    struct pl_frame target = {
        .num_planes = 1,
        .planes = {{.texture = native_stage ? r->native_picture : direct ? direct->texture : packed ? packed :
                    enhanced_reconstruction && r->enhanced_input ? r->enhanced_input : r->rgb,
                    .flipped = direct ? direct->flip : packed && flip,
                    .components = 4, .component_mapping = {0, 1, 2, 3}}},
        .repr = pl_color_repr_rgb,
        .color = mapped.color,
        .crop = {destination[0], destination[1], destination[2], destination[3]},
    };
    if(direct && !direct->custom_quantize) {
        target.repr.levels=direct->limited?PL_COLOR_LEVELS_LIMITED:PL_COLOR_LEVELS_FULL;
        target.repr.bits.sample_depth=direct->bits;
        target.repr.bits.color_depth=direct->bits;
    }
    if(direct && direct->sdr_target)target.color=*direct->sdr_target;
    struct pl_render_params params = pl_render_default_params;
    params.cb1_dovi_reference=master;
    params.cb1_fast_chroma = master ? p5_standard : true;
    params.cb1_fel_filter = !master && paired && mapped.dovi.nlq_active ? r->fel_filter : 0;
    uint32_t processing=master?0:r->processing_optimizations?CB1_PROCESSING_ALL:
        enhanced_reconstruction?CB1_PROCESSING_COLOUR:0;
    /* Analytic PQ avoids decoder lookups in authored FEL reconstruction. */
    if (!master && enhanced_reconstruction && r->enhanced_linear &&
        paired && mapped.dovi.nlq_active)
        processing &= ~CB1_PROCESSING_COLOUR;
    struct pl_color_map_params color_map = pl_color_map_default_params;
    if (session) {
        params.cb1_nearest_identity = true;
        target.color = session->target;
        /* Pin the accepted Basic policy independently of upstream defaults. */
        color_map = (struct pl_color_map_params){
            .gamut_mapping = &pl_gamut_map_perceptual,
            .tone_mapping_function = &pl_tone_map_spline,
            .gamut_constants = {
                .colorimetric_gamma = 1.80f, .softclip_knee = 0.70f,
                .softclip_desat = 0.35f, .perceptual_deadzone = 0.30f,
                .perceptual_strength = 0.80f,
            },
            .tone_constants = {
                .knee_adaptation = 0.4f, .knee_minimum = 0.1f,
                .knee_maximum = 0.8f, .knee_default = 0.4f,
                .knee_offset = 1.0f, .slope_tuning = 1.5f,
                .slope_offset = 0.2f, .spline_contrast = 0.5f,
                .reinhard_contrast = 0.5f, .linear_knee = 0.3f,
                .exposure = 1.0f,
            },
            .lut3d_size = {48, 32, 256}, .lut_size = 256,
            .contrast_smoothness = 3.5f,
            .inverse_tone_mapping = false,
        };
        const AVDOVIDmData *l1 = av_dovi_find_level(metadata, 1);
        if (l1 && l1->l1.min_pq <= l1->l1.avg_pq &&
            l1->l1.avg_pq <= l1->l1.max_pq && l1->l1.max_pq <= 4095 && l1->l1.max_pq) {
            color_map.metadata = PL_HDR_METADATA_CIE_Y;
        } else {
            image.color.hdr.max_pq_y = image.color.hdr.avg_pq_y = 0;
            color_map.metadata = PL_HDR_METADATA_HDR10;
        }
        params.color_map_params = &color_map;
    }
    if (policy) {
        target.color = nominal;
        params.cb1_nearest_identity = true;
        params.cb1_stable_pq = policy->mode != DVBRIDGE_MODE_HDR10_EXPERT;
        params.cb1_fp32_scaler_lut = true;
        params.sigmoid_params = NULL;
        color_map = (struct pl_color_map_params){
            .gamut_mapping=&pl_gamut_map_perceptual,.tone_mapping_function=&pl_tone_map_spline,
            .gamut_constants={.colorimetric_gamma=1.8f,.softclip_knee=.7f,.softclip_desat=.35f,
                .perceptual_deadzone=.3f,.perceptual_strength=.8f},
            .tone_constants={.knee_adaptation=.4f,.knee_minimum=.1f,.knee_maximum=.8f,.knee_default=.4f,
                .knee_offset=1,.slope_tuning=1.5f,.slope_offset=.2f,.spline_contrast=.5f,
                .reinhard_contrast=.5f,.linear_knee=.3f,.exposure=1},
            .lut3d_size={48,32,256},.lut_size=256,.contrast_smoothness=3.5f,
            .metadata=PL_HDR_METADATA_CIE_Y,.inverse_tone_mapping=false,
            .gamut_expansion=true,.cb1_fp32_tone_lut=true,
        };
        params.color_map_params = &color_map;
    }
    if(policy && policy->mode==DVBRIDGE_MODE_HDR10_EXPERT){
        color_map.metadata=PL_HDR_METADATA_HDR10;
        color_map.gamut_mapping=&pl_gamut_map_relative;
        color_map.gamut_expansion=false;
        color_map.lut_size=expert.tone.lut_size;
        color_map.force_tone_mapping_lut=true;
    }
    if(enhanced_reconstruction && r->enhanced_linear){
        params.cb1_nearest_identity=paired && mapped.dovi.nlq_active;
        /* Explicit luminance prevents an intermediate linear surface from
         * being inferred as an SDR target. Storage is normalized to 10000 nits. */
        image.color.transfer=PL_COLOR_TRC_LINEAR;
        image.color.hdr.min_luma=PL_COLOR_HDR_BLACK;image.color.hdr.max_luma=10000;
        target.color=image.color;
    }
    r->reconstructed_color = target.color;
    params.min_fbo_precision = 32;
    params.peak_detect_params = NULL;
    params.dither_params = NULL;
    if(direct && !direct->custom_quantize)params.dither_params=&pl_dither_default_params;
    params.frame_mixer = NULL;
    params.skip_caching_single_frame = true;
    struct pl_cb1_luminance_curve resolved;
    if (curve) {
        resolved = *curve;
        resolve_hdr_base(&resolved,source,metadata,bytes);
        resolve_dynamic_peak(r,&resolved,source,metadata,bytes,0,pts);
        curve = &resolved;
    } else if (!r->sdr_reconstruction && (!direct || !direct->curve) && !r->hdr10plus_profile_probe) {
        resolve_dynamic_peak(r,NULL,NULL,NULL,0,0,0);
    }
    if (session && curve && curve->hdr_mapping.target_peak) {
        target.color.hdr.max_luma = dvbridge_hdr10_output_peak(session->target.hdr.max_luma, curve->hdr_mapping);
        r->reconstructed_color = target.color;
    }
    const struct pl_cb1_luminance_curve *video_curve = session || (!policy && !direct && !packed && !master && !enhanced_reconstruction) ? curve : NULL;
    if(direct && direct->sdr_target) {
        sdr_final_params(&params,&image);
        video_curve=direct->curve;
    }
    // Own exact PQ-zero borders below. Do not translate an sRGB clear color
    // through the output transfer function or clear a full-raster frame twice.
    params.border = PL_CLEAR_SKIP;
    struct active_mask mask = {.rect = {margins[0], margins[2],
                                       target_width - margins[1], target_height - margins[3]}};
    mask.linear_output=enhanced_reconstruction && r->enhanced_linear;
    if(direct && direct->flip){
        float top=mask.rect[1],bottom=mask.rect[3];
        mask.rect[1]=target_height-bottom;mask.rect[3]=target_height-top;
    }
    mask.overlay=overlay;
    mask.gui_quad=overlay && overlay->optimized && !overlay->input_pq && r->fragment_quad;
    mask.reference_transport=master!=NULL;
    mask.exact_reference=master && !p5_standard;
    mask.profile5_transport=master && dvbridge_dv_profile5_transport(metadata);
    mask.ipt=ipt;
    mask.ipt_pq=r->ipt_pq;
    mask.straight_overlay=r->optimized_dv && overlay && !overlay->input_pq;
    bool full_transport=packed && !cropped_source && (!ipt || r->fragment_quad) && !session && !policy && !source->num_overlays &&
        (!el || !el->num_overlays) &&
        geometry.source_width==target_width && geometry.source_height==target_height && !geometry.x && !geometry.y &&
        geometry.width==target_width && geometry.height==target_height;
    bool placed_reference=master && !cropped_source && !ipt && !full_transport && !source->num_overlays &&
        (!el || !el->num_overlays) && geometry.width==geometry.source_width &&
        geometry.height==geometry.source_height && !(geometry.x&1);
    bool direct_reference=master && (full_transport || placed_reference);
    mask.ipt_quad=ipt && direct_reference;
    /* Keep the same FP32 scaler; exchange its neighbour before packing. */
    mask.scaled_quad=master && !direct_reference && r->fragment_quad;
    mask.reference_target=placed_reference?packed:NULL;
    bool packed_picture=packed && !session && !policy && !source->num_overlays &&
        (!el || !el->num_overlays);
    mask.linear_zoom=geometry.linear_zoom && mask.scaled_quad && master->contract==2 &&
        packed_picture && dvbridge_geometry_native_zoom(geometry) &&
        r->gpu->glsl.version>=(r->gpu->glsl.gles?320:400);
    /* A clipped reconstruction must never back a later full-frame Profile 5 redraw. */
    bool reuse_p5=mask.profile5_transport && !mask.linear_zoom && r->fragment_quad &&
        !direct_reference && !geometry.x && !geometry.y &&
        geometry.width==target_width && geometry.height==target_height &&
        target_width>=geometry.source_width && target_height>=geometry.source_height &&
        geometry.source_width*9==geometry.source_height*16 && !source->num_overlays;
    if(r->p5_native_pending && (!reuse_p5 || r->p5_native->params.w!=geometry.source_width ||
        r->p5_native->params.h!=geometry.source_height)){
        if(!p5_preserve_backing(r))return false;
    }
    bool source_transport=packed_picture && r->optimized_dv && !mapped.dovi.nlq_active &&
        dvbridge_dv_source_transport(metadata);
    bool canonical_transport=packed_picture && paired && mapped.dovi.nlq_active &&
        dvbridge_dv_source_matches_output(metadata);
    if(master){
        if(!packed || !cb1_master_reference_transport(metadata,bytes))return false;
        source_transport=true;
    }
    mask.source_domain=source_transport || canonical_transport;
    if(overlay && mask.source_domain) {
        struct pl_color_repr post=mapped.repr;
        pl_color_repr_normalize(&post);
        pl_transform3x3 tr=pl_color_repr_decode(&post,NULL);
        pl_matrix3x3 linear={{{3.06441879f,-2.16597676f,.10155818f},
            {-.65612108f,1.78554118f,-.12943749f},{.01736321f,-.04725154f,1.03004253f}}};
        pl_matrix3x3_mul(&linear,&mapped.dovi.linear);
        for(int i=0;i<3;i++) {
            mask.offset[i]=tr.c[i];
            for(int j=0;j<3;j++) {
                mask.nonlinear[j*3+i]=tr.mat.m[i][j];
                mask.linear[j*3+i]=linear.m[i][j];
            }
        }
        if(master || (r->optimized_dv && !overlay->input_pq))
            mask.source_overlay=source_overlay_coefficients(&mask,&mapped);
        /* A canonical RGB GUI cannot be mixed into a noncanonical source tunnel. */
        if(source_transport && !mask.source_overlay) {
            if(master)return false;
            source_transport=false;
            mask.source_domain=canonical_transport;
        }
    }
    bool native_standard=r->optimized_dv && !master && !session && !policy && !enhanced_reconstruction && !native_stage &&
        !source->num_overlays && (!el || !el->num_overlays) &&
        (cropped_source || geometry.source_width!=target_width || geometry.source_height!=target_height ||
         geometry.width!=geometry.source_width || geometry.height!=geometry.source_height);
    if((master && !direct_reference) || native_standard){
        /* Reconstruct on the original sampling grid before fitting the carrier. */
        struct pl_frame native=target;
        native.planes[0].flipped=false;
        if(native_standard){
            pl_fmt fmt=pl_find_fmt(r->gpu,PL_FMT_FLOAT,4,32,32,
                PL_FMT_CAP_RENDERABLE|PL_FMT_CAP_SAMPLEABLE);
            if(!fmt || !pl_tex_recreate(r->gpu,&r->native_picture,pl_tex_params(
                    .w=geometry.source_width,.h=geometry.source_height,.format=fmt,
                    .sampleable=true,.renderable=true)))return false;
            native.planes[0].texture=r->native_picture;
            if(!geometry.x && !geometry.y && geometry.width==target_width && geometry.height==target_height)
                mask.reference_source=r->native_picture;
        }else if(reuse_p5){
            pl_fmt fmt=pl_find_fmt(r->gpu,PL_FMT_FLOAT,4,32,32,
                PL_FMT_CAP_RENDERABLE|PL_FMT_CAP_SAMPLEABLE);
            if(!fmt)return false;
            if(!pl_tex_recreate(r->gpu,&r->p5_native,pl_tex_params(
                    .w=geometry.source_width,.h=geometry.source_height,
                    .format=fmt,.sampleable=true,.renderable=true,.blit_src=true)))return false;
            native.planes[0].texture=mask.reference_source=r->p5_native;
        }else{
            /* Every integer Master code round-trips through UNORM16. Recover
             * the original lattice before filtering, never interpolate storage. */
            const unsigned caps=PL_FMT_CAP_RENDERABLE|PL_FMT_CAP_SAMPLEABLE;
            pl_fmt fmt=mask.linear_zoom && master->output_depth==12 ?
                pl_find_fmt(r->gpu,PL_FMT_UNORM,4,16,16,caps):NULL;
            if(!fmt)fmt=pl_find_fmt(r->gpu,PL_FMT_FLOAT,4,32,32,caps);
            if(!fmt || !pl_tex_recreate(r->gpu,&r->native_picture,pl_tex_params(
                    .w=geometry.source_width,.h=geometry.source_height,.format=fmt,
                    .sampleable=true,.renderable=true)))return false;
            native.planes[0].texture=r->native_picture;
        }
        native.crop=(struct pl_rect2df){0,0,geometry.source_width,geometry.source_height};
        struct pl_render_params reconstruction=params;
        reconstruction.cb1_dovi_transport=source_transport || canonical_transport;
        reconstruction.disable_linear_scaling=reconstruction.cb1_dovi_transport;
        reconstruction.sigmoid_params=NULL;
        if(native_standard){
            if(reconstruction.cb1_dovi_transport)processing&=~CB1_PROCESSING_COLOUR;
            if(processing && cb1_processing_prepare(&r->processing,r->gpu,
                    source,metadata,bytes,paired,processing&~r->processing_failed_groups))
                reconstruction.cb1_processing=&r->processing.view;
            processing=0;
        }
#ifdef PL_HAVE_CB1_REFERENCE_REGION
        if(mask.linear_zoom && geometry.source_width==3840 && geometry.source_height==2160){
            /* Keep the native sampling phase and both bilinear taps at fractional crop edges. */
            const double dy=(visible_source[3]-visible_source[1])/2160.;
            const pl_rect2d footprint={
                (int)fmax(0,floor(visible_source[0])-1),
                (int)fmax(0,floor(visible_source[1]+mask.rect[1]*dy)-1),
                (int)fmin(3840,ceil(visible_source[2])+1),
                (int)fmin(2160,ceil(visible_source[1]+mask.rect[3]*dy)+1)};
            if(!pl_render_image_cb1_reference_region(r->renderer,&image,&native,&reconstruction,
                                                     footprint))return false;
        }else
#endif
        if(!pl_render_image(r->renderer,&image,&native,&reconstruction))return false;
        if(reuse_p5)r->p5_native_pending=true;
        image=native;image.repr=pl_color_repr_rgb;
        if(mask.profile5_transport || native_standard)image.repr.alpha=PL_ALPHA_NONE;
        /* Preserve the reconstructed codes when libplacebo confirms an
         * integer-aligned 1:1 read. Real scaling still uses its sampler. */
        if(mask.profile5_transport || ipt)params.cb1_nearest_identity=true;
        params.cb1_quad_scaler=(native_standard || p5_standard) && r->fragment_quad &&
            r->gpu->glsl.subgroup_size;
        if(!picture_crop(&image.crop,geometry,image.planes[0].texture))return false;
        if(mask.linear_zoom){
            mask.reference_source=image.planes[0].texture;
            mask.zoom_crop=image.crop;
            /* Both pixels are available in this fragment quad after fitting. */
            mask.ipt_quad=ipt!=NULL;
        }
        target.crop=(struct pl_rect2df){0,0,target_width,target_height};
        params.cb1_dovi_reference=NULL;
    }
    if(packed_picture && !master && !native_standard &&
       (cropped_source || geometry.x || geometry.y || geometry.width!=target_width || geometry.height!=target_height)){
        /* Fit the picture, then pack the complete carrier, including its borders. */
        /* Decoded planes are sampled before they can enter the native scaler. */
        double sx=(visible_source[2]-visible_source[0])/(double)geometry.width;
        double sy=(visible_source[3]-visible_source[1])/(double)geometry.height;
        image.crop=(pl_rect2df){visible_source[0]-geometry.x*sx,visible_source[1]-geometry.y*sy,
            visible_source[0]+(target_width-geometry.x)*sx,
            visible_source[1]+(target_height-geometry.y)*sy};
        target.crop=(struct pl_rect2df){0,0,target_width,target_height};
    }
    params.cb1_dovi_transport=mask.source_domain;
    if(adaptive_p5){
        raw.contract=2;
        params.cb1_dovi_reference=&raw;
        params.cb1_dovi_transport=true;
        params.cb1_fast_chroma=false;
        params.disable_linear_scaling=true;
        params.sigmoid_params=NULL;
        processing=0;
        mask.adaptive_codes=&mapped.dovi;
        mask.adaptive_depth=raw.output_depth;
        mask.adaptive_bounds[0]=r->dv.enhanced_plan.master;
        mask.adaptive_bounds[1]=r->dv.enhanced_plan.envelope;
        r->dv.source_bound_alpha=true;
        image.repr=source->repr;
        image.color=source->color;
    }
    bool authored_fel=false;
    if(policy && policy->mode==DVBRIDGE_MODE_HDR10_EXPERT){
        /* Reconstruct FEL on its authored grids before decoding to linear RGB. */
        const struct cb1_master_el_source hint={.filter=r->fel_filter==DVBRIDGE_FEL_BILINEAR ?
            PL_CB1_DOVI_EL_BILINEAR : PL_CB1_DOVI_EL_MASTER};
        if(paired && mapped.dovi.nlq_active && !cropped_source && !source->num_overlays &&
           !geometry.x && !geometry.y && geometry.width==target_width && geometry.height==target_height &&
           geometry.source_width==target_width && geometry.source_height==target_height &&
           cb1_master_reference_map(&raw,metadata,bytes,paired)==CB1_MASTER_READY && raw.residual &&
           pl_cb1_dovi_reference_frame_supported(source,raw.bl_depth) &&
           cb1_master_reference_select_el(&raw,source,metadata,
               r->reference_el.filter==PL_CB1_DOVI_EL_PREFILTERED ? &r->reference_el : &hint)){
            raw.contract=2;
            params.cb1_dovi_reference=&raw;
            params.cb1_dovi_transport=true;
            params.cb1_fast_chroma=false;
            params.disable_linear_scaling=true;
            params.sigmoid_params=NULL;
            processing=0;
            authored_fel=true;
            image.color.transfer=PL_COLOR_TRC_LINEAR;
        }else if(paired && inferred){
            /* The fallback does not share the probe's FEL reconstruction. */
            memset(geometry.picture_bars,0,sizeof(geometry.picture_bars));
            if(!reference_area(policy_area,metadata,geometry,true,&inferred))return false;
        }
    }
    /* Source-domain transport reshapes without PQ decoding or encoding. */
    if(mask.source_domain)processing &= ~CB1_PROCESSING_COLOUR;
    if(processing && cb1_processing_prepare(&r->processing,r->gpu,
            source,metadata,bytes,paired,processing&~r->processing_failed_groups))
        params.cb1_processing=&r->processing.view;
    /* Preserve out-of-gamut highlights until display mapping. An
     * intermediate PQ encoding can clip a reconstructed RGB component. */
    const bool native_edid=policy && policy->mode==DVBRIDGE_MODE_HDR10_EXPERT &&
        policy->lldv_edid_version && !cropped_source && !geometry.x && !geometry.y &&
        geometry.width==geometry.source_width && geometry.height==geometry.source_height;
    params.cb1_dovi_linear=(enhanced_reconstruction && r->enhanced_linear) ||
        ((session || (policy && policy->mode==DVBRIDGE_MODE_HDR10_EXPERT)) &&
         (native_edid || native_stage || (geometry.source_width==3840 && geometry.source_height==2160 &&
         !geometry.x && !geometry.y && geometry.width==3840 && geometry.height==2160)));
    if(enhanced_reconstruction && r->enhanced_input)
        params.min_fbo_precision=r->enhanced_input->params.format->component_depth[0];
    params.cb1_exact_scaler_cache=mask.source_domain && r->exact_scaler_cache;
    if(!session && !policy && !r->sdr_reconstruction) {
        r->pending=prepare_picture_candidate(r,metadata,bytes,pts,geometry,
            paired && mapped.dovi.nlq_active,force_refresh,master!=NULL,source_transport,ipt!=NULL,
            !enhanced_reconstruction && r->l2_trims_disabled);
        if(!r->pending)return false;
    }
    if(mask.source_domain) {
        params.disable_linear_scaling=true;
        params.sigmoid_params=NULL;
    }
    mask.flip = flip;
    // The final video stage measures only the selected picture. SDR's staged
    // reconstruction is measured by its resolve, not before tone mapping.
    if(!policy && (!r->sdr_reconstruction || (direct && direct->sdr_target)))
        mask.studio_peak=r->studio_peak;
    if(mask.studio_peak && mask.source_domain){
        mask.peak_depth=av_dovi_get_header(metadata)->vdr_bit_depth;
        if(mask.peak_depth<8 || mask.peak_depth>16)mask.studio_peak=NULL;
        mask.peak_dovi=&mapped.dovi;
        memcpy(mask.peak_rect,mask.rect,sizeof(mask.peak_rect));
        if(mask.flip){
            mask.peak_rect[1]=target_height-mask.rect[3];
            mask.peak_rect[3]=target_height-mask.rect[1];
        }
    }
    mask.packets = dvbridge_packets(r->pending, &mask.count);
    bool authored_linear = enhanced_reconstruction && r->enhanced_linear &&
                           paired && mapped.dovi.nlq_active;
    mask.early_mask = (!ipt || mask.ipt_quad) && !(master && !full_transport) && (packed || authored_linear) && geometry.source_width == 3840 && geometry.source_height == 2160 &&
                      (margins[0] || margins[1] || margins[2] || margins[3]);
    const struct pl_hook hook = {
        .stages = PL_HOOK_OUTPUT | (mask.early_mask || placed_reference ? PL_HOOK_NATIVE : 0) |
            (mask.reference_source?PL_HOOK_RGB:0),
        .input = master && !direct_reference && !mask.scaled_quad ? PL_HOOK_SIG_TEX : PL_HOOK_SIG_COLOR,
        .priv = &mask, .hook = placed_reference ? pack_placed_reference :
            master && !direct_reference && !mask.scaled_quad ? pack_scaled_reference : packed ? pack_active_area : mask_active_area,
        .signature = ipt ? 0x4342314950540001ULL : packed ? 0x4456425246555302ULL : 0x445642524c350001ULL};
    const struct pl_hook peak_hook={.stages=PL_HOOK_PRE_OUTPUT,.input=PL_HOOK_SIG_COLOR,
        .priv=&mask,.hook=raw_studio_peak,.signature=0x4342315045414b01ULL};
    const struct pl_hook *hooks[] = {&hook,&peak_hook};
    params.hooks = hooks;
    params.num_hooks = mask.peak_dovi?2:1;
    struct reference_hook reference = {
        .master_codes=authored_fel ? &expert.source.dovi : NULL,
        .master_depth=authored_fel ? raw.output_depth : 0,
        .to_xyz=pl_get_rgb2xyz_matrix(pl_raw_primaries_get(target.color.primaries)),
        .to_bt2020=pl_get_xyz2rgb_matrix(pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020)),
    };
    params.cb1_hook_color_space=params.cb1_dovi_linear;
    float native_detail=0;
    if(policy && policy->mode==DVBRIDGE_MODE_HDR10_EXPERT){
        params.cb1_hook_color_space=true;
        reference.expert=true;reference.expert_tone=expert.tone;
        reference.expert_scene=expert.scene;
        reference.shadow_offset=expert.shadow_offset;
        reference.mid_contrast_bias=expert.mid_contrast_bias;
        native_detail=player_led_detail_strength(&expert.tone,&creative,&cm4);
        if(!(curve && pl_cb1_hdr_mapping_active(curve->hdr_mapping))){
            reference.detail=native_detail;
            reference.inferred=inferred;
            // The scaled hook sees the video-local texture before placement.
            for(unsigned i=0;i<4;i++)
                reference.detail_area[i]=policy_area[i]-destination[i%2];
        }
        reference.curve=curve;
        reference.process_black=curve && !expert.tone.output_min && profile_processes_black(curve->processing);
        reference.studio_peak=r->studio_peak;
        memcpy(reference.expert_shape,expert.tone_shape,sizeof(reference.expert_shape));
        reference.expert_pq_cap=cb1_hdr10_expert_ceiling(policy);
        reference.creative_plan=creative;
        if(creative.backend==DVBRIDGE_CREATIVE_CM4)reference.cm4=&cm4;
        reference.creative_source=mapped.color;reference.creative_target=nominal;
        reference.creative_mapper=color_map;reference.creative_state=&r->creative_state;
        /* The hook owns the only tone/gamut map. The remaining native stage is
         * an identity carrier, followed by the existing BT2020/PQ adapter. */
        image.color.hdr=nominal.hdr;
        color_map.tone_mapping_function=&pl_tone_map_clip;
    }
    reference.quantize=direct && direct->custom_quantize ? &direct->quantize : NULL;
    if(policy && policy->mode==DVBRIDGE_MODE_HDR10_EXPERT){
        if(target.color.primaries==PL_COLOR_PRIM_BT_2020)
            reference.to_bt2020=pl_matrix3x3_identity;
        else
            pl_matrix3x3_mul(&reference.to_bt2020,&reference.to_xyz);
        reference.composed_matrix=true;
    }
    /* Public matrices are row-major; shader uniforms consume column-major. */
    for (int i=0;i<3;i++) for (int j=i+1;j<3;j++) {
        float v=reference.to_xyz.m[i][j];reference.to_xyz.m[i][j]=reference.to_xyz.m[j][i];reference.to_xyz.m[j][i]=v;
        v=reference.to_bt2020.m[i][j];reference.to_bt2020.m[i][j]=reference.to_bt2020.m[j][i];reference.to_bt2020.m[j][i]=v;
    }
    if(native_stage && native_stage->fit_peak>0){
        reference.fit_peak=native_stage->fit_peak;
        native_stage->fit_to_bt2020=reference.to_bt2020;
    }
    const struct pl_hook ref_hook = {.stages=PL_HOOK_SCALED|PL_HOOK_PRE_OUTPUT,
        .input=PL_HOOK_SIG_COLOR,.priv=&reference,.hook=reference_output,.signature=reference_output_signature};
    const struct pl_hook detail_hook={.stages=PL_HOOK_SCALED,.input=PL_HOOK_SIG_TEX,
        .priv=&reference,.hook=reference_detail,.signature=reference_detail_signature};
    const struct pl_hook *ref_hooks[] = {&ref_hook,&detail_hook};
    if (policy) {
        memcpy(reference.rect,policy_area,sizeof(policy_area));
        if(direct && direct->flip){
            reference.rect[1]=target_height-policy_area[3];
            reference.rect[3]=target_height-policy_area[1];
        }
        memcpy(reference.dynamic_area,reference.rect,sizeof(reference.rect));
        intersect_analysis_area(reference.dynamic_area,analysis_crop);
        reference.enhanced=policy->mode==DVBRIDGE_MODE_ENHANCED_DV;
        if (reference.enhanced) {
            /* Decode immutable source hints with the pinned public API, divide
             * in binary64. This is a scene proxy, not measured luminance/FALL. */
            double maximum=pl_hdr_rescale(PL_HDR_PQ,PL_HDR_NITS,mapped.color.hdr.max_pq_y);
            double average=pl_hdr_rescale(PL_HDR_PQ,PL_HDR_NITS,mapped.color.hdr.avg_pq_y);
            if (!isfinite(maximum) || maximum<=0 || !isfinite(average)) return false;
            double x=fmax(0,fmin(1,(average/maximum-.1)/.4));
            reference.enhancement[0]=policy->tv.peak_nits/203.0;
            reference.enhancement[1]=.35f;
            reference.enhancement[2]=.08f;
            reference.enhancement[3]=1-.5*x*x*(3-2*x);
        }
        params.hooks=ref_hooks;
        params.num_hooks=reference.detail?2:1;
    }
    const struct pl_hook *direct_hooks[4];
    const struct pl_hook sdr_intermediate_hook={.stages=PL_HOOK_SCALED,.input=PL_HOOK_SIG_COLOR,
        .hook=sdr_intermediate,.signature=0x4342315344520002ULL};
    if (direct) {
        unsigned count=0;
        if(policy) {
            for(unsigned i=0;i<params.num_hooks;i++)direct_hooks[count++]=params.hooks[i];
        } else {
            direct_hooks[count++]=&hook;
        }
        if(direct->sdr_target)direct_hooks[count++]=&sdr_intermediate_hook;
        if(direct->custom_quantize)direct_hooks[count++]=&direct->hook;
        if(direct->custom_gamma)direct_hooks[count++]=&direct->hook;
        params.hooks=direct_hooks;
        params.num_hooks=count;
    }
    if (!packed && (geometry.x || geometry.y || geometry.width != target.planes[0].texture->params.w ||
                    geometry.height != target.planes[0].texture->params.h)) {
        float black=direct?direct->quantize.offset/direct->quantize.maximum:0.0f;
        pl_tex_clear(r->gpu, target.planes[0].texture, (float[4]){black,black,black,1});
    }
    /* Skip only whole L5 rows. Detail reads adjacent pixels and direct targets
     * need their own black code, so both keep the full render. */
    const bool prune=reference.master_codes && !reference.detail && !direct &&
        geometry.source_width==3840 && geometry.source_height==2160 &&
        (policy_area[1]>0 || policy_area[3]<2160);
    if(prune)memcpy(mask.rect,policy_area,sizeof(policy_area));
    r->ready=render_image(r,&image,&target,&params,&mask,policy?&reference:NULL,
        prune || (mask.source_domain && mask.early_mask),video_curve);
    if(r->ready && direct && direct->custom_quantize)
        r->ready=direct->quantize.called && !direct->quantize.failed;
    if (!r->ready) {
        dvbridge_candidate_destroy(r->pending);
        r->pending = NULL;
    }
    if (r->ready && policy) {
        if(reference.detail_applied)player_led_detail_receipt(&creative);
        player_led_profile_receipt(&creative, reference.cm4, reference.base_replaced);
        const bool l2_bypassed_by_profile=policy->mode==DVBRIDGE_MODE_HDR10_EXPERT &&
            player_led_l2_receipt(&creative,reference.base_replaced,native_detail!=0);
        r->reconstructed_color = (struct pl_color_space){.primaries=PL_COLOR_PRIM_BT_2020,.transfer=PL_COLOR_TRC_PQ,
            .hdr={.prim=*pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020),.min_luma=PL_COLOR_HDR_BLACK,.max_luma=nominal.hdr.max_luma}};
        r->policy_pending = (struct dvbridge_hdr10_policy_output){.policy=*policy,.nominal_target=nominal,
            .container=r->reconstructed_color,.hdr10=signal,.geometry=geometry,.creative=creative,
            .fel_reconstructed=paired&&mapped.dovi.nlq_active,
            .l2_bypassed_by_profile=l2_bypassed_by_profile};
        r->cmv40_status=creative.cmv40_status;
        r->policy_ready = true;
    }
    if(r->ready && direct)r->direct_output=true;
    return r->ready;
}

static bool render(struct dvbridge_renderer *r, const struct pl_frame *source,
    const void *metadata,size_t bytes,double pts,double el_pts,
    struct dvbridge_geometry geometry,pl_tex packed,bool flip,
    const struct dvbridge_hdr10_session *session,const struct dvbridge_policy *policy,
    const struct dvbridge_native_overlay *overlay,bool force_refresh,
    struct direct_output *direct,bool enhanced_reconstruction,
    const struct pl_cb1_dovi_reference *master,bool p5_standard,const struct cb1_master_ipt *ipt,
    const struct pl_cb1_luminance_curve *curve)
{
    if(r && r->dv.active){dvbridge_render_dv_policy_cancel(r);return false;}
    if(r)r->ready=r->direct_output=r->policy_ready=false;
    int target_width,target_height;
    if(!configure_target(r,geometry) ||
       !dvbridge_geometry_raster(geometry,&target_width,&target_height))return false;
    if(direct && (direct->texture->params.w!=target_width ||
        direct->texture->params.h!=target_height))return false;
    bool hdr10=session || (policy && policy->mode==DVBRIDGE_MODE_HDR10_EXPERT);
    float destination[4];
    if(!dvbridge_geometry_destination(geometry,destination))return false;
    bool scaled=destination[0]!=geometry.x || destination[1]!=geometry.y ||
        destination[2]!=geometry.x+geometry.width || destination[3]!=geometry.y+geometry.height ||
        geometry.width!=geometry.source_width || geometry.height!=geometry.source_height ||
        geometry.crop[0] || geometry.crop[1] ||
        (geometry.crop[2] && geometry.crop[2]!=geometry.source_width) ||
        (geometry.crop[3] && geometry.crop[3]!=geometry.source_height);
    if(!hdr10 || !scaled || master || enhanced_reconstruction || (r && r->dv.active))
        return render_picture(r,source,metadata,bytes,pts,el_pts,geometry,packed,flip,
            session,policy,overlay,force_refresh,direct,enhanced_reconstruction,master,p5_standard,ipt,NULL,curve,NULL);
    if(!r)return false;
    r->ready=r->direct_output=r->policy_ready=false;
    unsigned margins[4]={0};float area[4];
    if(!source || !dvbridge_metadata_bounds(metadata,bytes) ||
       !(policy?reference_area(area,metadata,geometry,policy->mode==DVBRIDGE_MODE_HDR10_EXPERT,NULL):dvbridge_frame_area(margins,metadata,bytes,geometry)) ||
       geometry.source_width<=0 || geometry.source_width>3840 ||
       geometry.source_height<=0 || geometry.source_height>2160)return false;
    struct active_mask mask={.rect={margins[0],margins[2],target_width-margins[1],target_height-margins[3]}};
    if(policy && policy->mode==DVBRIDGE_MODE_HDR10_EXPERT && r->spatial_fit){
        mask.fit_peak=policy->tv.peak_nits/PL_COLOR_SDR_WHITE;
        mask.display_linear=true;
        mask.fit_limit=spatial_limit(curve?&curve->hdr_mapping:NULL,policy->tv.peak_nits);
        mask.exact_reference=true;
    }
    /* Linear light needs float storage to retain the first non-black codes. */
    pl_fmt fmt=mask.fit_peak>0?NULL:pl_find_fmt(r->gpu,PL_FMT_UNORM,4,16,16,
        PL_FMT_CAP_SAMPLEABLE|PL_FMT_CAP_RENDERABLE);
    if(!fmt)fmt=pl_find_fmt(r->gpu,PL_FMT_FLOAT,4,32,32,
        PL_FMT_CAP_SAMPLEABLE|PL_FMT_CAP_RENDERABLE);
    if(!fmt || !pl_tex_recreate(r->gpu,&r->native_picture,pl_tex_params(
        .w=geometry.source_width,.h=geometry.source_height,.format=fmt,
        .sampleable=true,.renderable=true)))return false;
    struct dvbridge_geometry native=source_geometry(geometry);
    float analysis_crop[4];
    if(!dvbridge_geometry_source(geometry,analysis_crop))return false;
    if(!render_picture(r,source,metadata,bytes,pts,el_pts,native,NULL,false,
        session,policy,NULL,force_refresh,NULL,false,NULL,false,NULL,&mask,curve,analysis_crop))return false;
    struct pl_frame image={.num_planes=1,
        .planes={{.texture=r->native_picture,.components=4,.component_mapping={0,1,2,3}}},
        .repr=pl_color_repr_rgb,.color=r->reconstructed_color,
        .crop={0,0,geometry.source_width,geometry.source_height}};
    if(mask.fit_peak>0){
        image.color=r->policy_pending.nominal_target;
        image.color.transfer=PL_COLOR_TRC_LINEAR;
    }
    struct pl_frame target=image;
    target.planes[0].texture=direct?direct->texture:r->rgb;
    target.planes[0].flipped=direct && direct->flip;
    if(!picture_crop(&image.crop,geometry,image.planes[0].texture))return false;
    target.crop=(pl_rect2df){0,0,target_width,target_height};
    if(direct && !direct->custom_quantize){
        target.repr.levels=direct->limited?PL_COLOR_LEVELS_LIMITED:PL_COLOR_LEVELS_FULL;
        target.repr.bits.sample_depth=target.repr.bits.color_depth=direct->bits;
    }
    if(policy)memcpy(mask.rect,area,sizeof(area));
    mask.maximum_pq=policy?cb1_hdr10_expert_ceiling(policy):dv_ideal_pq(r->reconstructed_color.hdr.max_luma);
    /* Flipping a half-open interval would exchange its inclusive edge. */
    if(direct && direct->flip){
        if(mask.display_linear)mask.flip=true;
        else {float top=mask.rect[1];mask.rect[1]=target_height-mask.rect[3];mask.rect[3]=target_height-top;}
    }
    const struct pl_hook blank={.stages=PL_HOOK_OUTPUT,.input=PL_HOOK_SIG_COLOR,
        .priv=&mask,.hook=mask_active_area,.signature=0x4342314853430001ULL};
    const struct pl_hook *hooks[]={&blank,direct?&direct->hook:NULL};
    struct pl_render_params params=pl_render_default_params;
    params.min_fbo_precision=32;params.peak_detect_params=NULL;
    params.dither_params=direct && !direct->custom_quantize?&pl_dither_default_params:NULL;
    params.frame_mixer=NULL;params.sigmoid_params=NULL;params.cb1_nearest_identity=true;
    params.cb1_stable_pq=true;
    params.cb1_fp32_scaler_lut=policy!=NULL;params.hooks=hooks;
    params.num_hooks=direct && direct->custom_quantize?2:1;
    if(!p5_preserve_backing(r))return false;
    r->ready=render_image(r,&image,&target,&params,&mask,NULL,false,NULL);
    if(direct && direct->custom_quantize)
        r->ready=r->ready && direct->quantize.called && !direct->quantize.failed;
    r->direct_output=r->ready && direct;
    if(policy){r->policy_pending.geometry=geometry;r->policy_ready=r->ready;}
    return r->ready;
}

bool dvbridge_render_rgb(struct dvbridge_renderer *r, const struct pl_frame *source,
                        const void *metadata, size_t bytes, double pts, double el_pts,
                        struct dvbridge_geometry geometry)
{
    return render(r, source, metadata, bytes, pts, el_pts, geometry, NULL, false, NULL, NULL, NULL,false,NULL,false,NULL,false,NULL,NULL);
}

bool dvbridge_render_hdr10plus_probe(struct dvbridge_renderer *r, const struct pl_frame *source,
    const void *metadata, size_t bytes, double pts, double el_pts, struct dvbridge_geometry geometry)
{
    if (!r) return false;
    const pl_buf peak = r->studio_peak;
    r->studio_peak = NULL;
    r->hdr10plus_profile_probe = true;
    const bool ready = dvbridge_render_rgb(r,source,metadata,bytes,pts,el_pts,geometry);
    r->hdr10plus_profile_probe = false;
    r->studio_peak = peak;
    return ready;
}

void dvbridge_hdr10plus_probe_rejected(struct dvbridge_renderer *r)
{
    if (r) resolve_dynamic_peak(r,NULL,NULL,NULL,0,0,0);
}

bool dvbridge_render_hdr10plus_rgb_curve(struct dvbridge_renderer *r, const struct pl_frame *source,
    const void *metadata, size_t bytes, double pts, double el_pts, struct dvbridge_geometry geometry,
    const struct dvbridge_curve_config *config)
{
    if (!dvbridge_curve_active(config) || !processing_supported(config) ||
        !config->source_hdr || !config->output_hdr10 ||
        !config->profile_id || !config->profile_revision || !dvbridge_curve_controls_validate(config))
        return false;
    const struct pl_cb1_luminance_curve points = luminance_curve(config,1);
    return render(r, source, metadata, bytes, pts, el_pts, geometry, NULL, false, NULL,
                  NULL, NULL, false, NULL, false, NULL, false, NULL, &points);
}

static bool basic_curve_valid(const struct dvbridge_hdr10_session *session,
                              const struct dvbridge_curve_config *curve)
{
    return processing_supported(curve) && (!dvbridge_curve_active(curve) ||
        (session && curve->source_hdr && curve->output_hdr10 && curve->revision &&
         (curve->target_nits==session->target.hdr.max_luma || curve->hdr_mapping.target_peak) &&
         dvbridge_curve_controls_validate(curve)));
}

bool dvbridge_render_hdr10_rgb_curve(struct dvbridge_renderer *r,
                              const struct dvbridge_hdr10_session *session,
                              const struct pl_frame *source,
                              const void *metadata, size_t bytes, double pts, double el_pts,
    struct dvbridge_geometry geometry,const struct dvbridge_curve_config *config)
{
    if (!session) {
        dvbridge_renderer_reset(r);
        return false;
    }
    if (!basic_curve_valid(session,config)) {
        dvbridge_render_policy_cancel(r);
        return false;
    }
    const struct pl_cb1_luminance_curve points = dvbridge_curve_active(config) ? luminance_curve(config,1) :
        (struct pl_cb1_luminance_curve){0};
    return render(r, source, metadata, bytes, pts, el_pts, geometry, NULL, false, session, NULL, NULL,false,NULL,false,NULL,false,NULL,local_curve_active(&points) ? &points : NULL);
}

bool dvbridge_render_packed(struct dvbridge_renderer *r, const struct pl_frame *source,
                           const void *metadata, size_t bytes, double pts, double el_pts,
                           struct dvbridge_geometry geometry, pl_tex target, bool flip)
{
    return dvbridge_render_packed_overlay(r,source,metadata,bytes,pts,el_pts,geometry,target,flip,NULL);
}
bool dvbridge_render_hdr10_rgb(struct dvbridge_renderer *r,
                              const struct dvbridge_hdr10_session *session,
                              const struct pl_frame *source,
                              const void *metadata, size_t bytes, double pts, double el_pts,
                              struct dvbridge_geometry geometry)
{
    return dvbridge_render_hdr10_rgb_curve(r,session,source,metadata,bytes,pts,el_pts,geometry,NULL);
}


static bool packed_transport_supported(const struct dvbridge_renderer *r,pl_tex target,bool reference)
{
    if(!r || !target || (!reference && !r->fragment_quad) || target->params.w<=0 || target->params.h<=0 ||
       (target->params.w&1) || (uint64_t)target->params.w*target->params.h<5*3072u ||
       !target->params.renderable || target->params.format->type!=PL_FMT_UNORM ||
       target->params.format->num_components!=4)return false;
    for(int c=0;c<4;c++)if(target->params.format->component_depth[c]!=8)return false;
    return true;
}

static bool overlay_valid(const struct dvbridge_native_overlay *overlay,int width,int height)
{
    if(!overlay)return true;
    if(!overlay->texture || !overlay->texture->params.sampleable || !overlay->degamma ||
       !overlay->pq || !overlay->degamma->params.sampleable || !overlay->pq->params.sampleable ||
       width<=0 || height<=0 || (width&1) ||
       overlay->texture->params.w!=width || overlay->texture->params.h!=height)return false;
    /* libplacebo requires distinct sampled objects in one dispatch. */
    if(overlay->texture==overlay->degamma || overlay->texture==overlay->pq ||
       overlay->degamma==overlay->pq)return false;
    for(int i=0;i<4;i++)if(!isfinite(overlay->rect[i]))return false;
    return overlay->rect[0]>=0 && overlay->rect[1]>=0 && overlay->rect[2]<=width &&
        overlay->rect[3]<=height && overlay->rect[0]<=overlay->rect[2] &&
        overlay->rect[1]<=overlay->rect[3] && !fmodf(overlay->rect[0],2) && !fmodf(overlay->rect[2],2);
}

/* The GUI's write state must never alter a byte of either DV carrier. */
static const GLenum transport_caps[] = {
    GL_BLEND, GL_DEPTH_TEST, GL_STENCIL_TEST, GL_SCISSOR_TEST, GL_DITHER,
    GL_CULL_FACE, GL_RASTERIZER_DISCARD, GL_SAMPLE_ALPHA_TO_COVERAGE, GL_SAMPLE_COVERAGE,
};
struct transport_write_state {
    GLboolean enabled[sizeof(transport_caps) / sizeof(*transport_caps)], mask[4];
};

static void transport_write_begin(struct transport_write_state *state)
{
    glGetBooleanv(GL_COLOR_WRITEMASK, state->mask);
    for (size_t i = 0; i < sizeof(state->enabled) / sizeof(*state->enabled); i++) {
        state->enabled[i] = glIsEnabled(transport_caps[i]);
        glDisable(transport_caps[i]);
    }
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
}

static void transport_write_end(const struct transport_write_state *state)
{
    glColorMask(state->mask[0], state->mask[1], state->mask[2], state->mask[3]);
    for (size_t i = 0; i < sizeof(state->enabled) / sizeof(*state->enabled); i++) {
        if (state->enabled[i])
            glEnable(transport_caps[i]);
        else
            glDisable(transport_caps[i]);
    }
}

static bool render_packed_overlay(struct dvbridge_renderer *r,const struct pl_frame *source,
    const void *metadata,size_t bytes,double pts,double el_pts,struct dvbridge_geometry geometry,
    pl_tex target,bool flip,const struct dvbridge_native_overlay *overlay,bool force_refresh,
    const struct pl_cb1_dovi_reference *master,bool p5_standard,const struct cb1_master_ipt *ipt)
{
    if (r && r->dv.active)
        dvbridge_render_dv_policy_cancel(r);
    if (r)
        r->ready = false;
    if (!r || !source || !packed_transport_supported(r,target,master!=NULL) ||
        source->num_overlays || (source->enhancement_layer && source->enhancement_layer->num_overlays))
        return false;
    if(!overlay_valid(overlay,target->params.w,target->params.h))return false;
    // Transport bytes must not inherit GUI blending, dithering or write masks.
    // libplacebo owns viewport/scissor while rendering; preserve the caller's
    // enable state, just as the separate transport packer does.
    if (glGetError() != GL_NO_ERROR)
        return false;
    struct transport_write_state state;
    transport_write_begin(&state);
    bool ok = render(r, source, metadata, bytes, pts, el_pts, geometry, target, flip, NULL, NULL, overlay,force_refresh,NULL,false,master,p5_standard,ipt,NULL);
    ok = glGetError() == GL_NO_ERROR && ok;
    transport_write_end(&state);
    r->ready = ok && glGetError() == GL_NO_ERROR;
    return r->ready;
}


bool dvbridge_render_packed_overlay(struct dvbridge_renderer *r,const struct pl_frame *source,
    const void *metadata,size_t bytes,double pts,double el_pts,struct dvbridge_geometry geometry,
    pl_tex target,bool flip,const struct dvbridge_native_overlay *overlay)
{
    struct pl_cb1_dovi_reference raw;
    unsigned margins[4];
    /* Only Standard P5 admits the approximate IPT recipe. Master keeps its exact recipe. */
    if(r && source && r->optimized_dv && cb1_master_chroma_phase(source)==0 &&
       pl_cb1_dovi_reference_frame_supported(source,10) &&
       cb1_master_reference_transport(metadata,bytes) && dvbridge_dv_profile5_transport(metadata) &&
       cb1_master_reference_map(&raw,metadata,bytes,false)==CB1_MASTER_READY &&
       raw.bl_depth==10 && raw.output_depth==12 && !raw.residual &&
       dvbridge_frame_area(margins,metadata,bytes,geometry) && !(margins[0]&1) && !(margins[1]&1) &&
       pl_find_fmt(r->gpu,PL_FMT_UNORM,2,16,16,
                   PL_FMT_CAP_RENDERABLE|PL_FMT_CAP_SAMPLEABLE|PL_FMT_CAP_LINEAR) &&
       dvbridge_renderer_supports_mode(r,DVBRIDGE_MODE_MASTER_REFERENCE))
        return render_packed_overlay(r,source,metadata,bytes,pts,el_pts,geometry,target,flip,overlay,false,&raw,true,NULL);
    return render_packed_overlay(r,source,metadata,bytes,pts,el_pts,geometry,target,flip,overlay,false,NULL,false,NULL);
}


static enum cb1_master_status render_master_reference(struct dvbridge_renderer *r,
    const struct pl_frame *source,const void *metadata,size_t bytes,double pts,double el_pts,
    struct dvbridge_geometry geometry,pl_tex target,bool flip,
    const struct dvbridge_native_overlay *overlay,bool ipt_output,bool compact)
{
    if(r)r->ready=false;
    if(!r || !source)return CB1_MASTER_INVALID;
    struct pl_cb1_dovi_reference raw;
    enum cb1_master_status status=cb1_master_reference_map(&raw,metadata,bytes,
        source->enhancement_layer && isfinite(pts) && pts==el_pts);
    if(status!=CB1_MASTER_READY)return status;
    /* Preserve the original BL/EL contract; a filtered EL needs explicit
     * source provenance from the decoder owner. */
    if(!target || !cb1_master_reference_transport(metadata,bytes) ||
       cb1_master_chroma_phase(source)<0 ||
       !cb1_master_reference_select_el(&raw,source,metadata,compact?&r->reference_el:NULL))
        return CB1_MASTER_UNSUPPORTED;
    if(!dvbridge_renderer_supports_mode(r,DVBRIDGE_MODE_MASTER_REFERENCE))return CB1_MASTER_GPU_UNAVAILABLE;
    /* Paired rows preserve the integer result and avoid duplicate reconstruction. */
    raw.contract=2;
    /* Profile5 is already IPT: both Master preferences retain its direct path. */
    ipt_output=ipt_output && !dvbridge_dv_profile5_transport(metadata);
    struct cb1_master_ipt ipt;
    if(ipt_output && !cb1_master_ipt_prepare(&ipt,metadata,bytes))return CB1_MASTER_UNSUPPORTED;
    if(ipt_output && !cb1_master_ipt_tables(r->gpu,r->ipt_pq,r->master_ipt_compact))return CB1_MASTER_GPU_UNAVAILABLE;
    return render_packed_overlay(r,source,metadata,bytes,pts,el_pts,geometry,target,flip,overlay,false,&raw,false,ipt_output?&ipt:NULL)?
        CB1_MASTER_READY:CB1_MASTER_FAILED;
}

enum cb1_master_status dvbridge_render_master_reference(struct dvbridge_renderer *r,
    const struct pl_frame *source,const void *metadata,size_t bytes,double pts,double el_pts,
    struct dvbridge_geometry geometry,pl_tex target,bool flip,
    const struct dvbridge_native_overlay *overlay)
{
    return render_master_reference(r,source,metadata,bytes,pts,el_pts,geometry,target,flip,overlay,false,false);
}

enum cb1_master_status dvbridge_render_reference_compact(struct dvbridge_renderer *r,
    const struct pl_frame *source,const void *metadata,size_t bytes,double pts,double el_pts,
    struct dvbridge_geometry geometry,pl_tex target,bool flip,
    const struct dvbridge_native_overlay *overlay)
{
    return render_master_reference(r,source,metadata,bytes,pts,el_pts,geometry,target,flip,overlay,false,true);
}

enum cb1_master_status dvbridge_render_master_reference_ipt(struct dvbridge_renderer *r,
    const struct pl_frame *source,const void *metadata,size_t bytes,double pts,double el_pts,
    struct dvbridge_geometry geometry,pl_tex target,bool flip,
    const struct dvbridge_native_overlay *overlay)
{
    return render_master_reference(r,source,metadata,bytes,pts,el_pts,geometry,target,flip,overlay,true,false);
}

static const uint64_t player_led_hook_signature=0x434231504c440001ULL;

struct player_led_render {
    const struct pl_cb1_luminance_curve *curve;
    pl_buf studio_peak;
    struct cb1_hdr10_expert_plan plan;
    struct dvbridge_cm4_coefficients cm4;
    float area[4], dynamic_area[4], source_limit;
    pl_shader_obj *state;
    unsigned depth;
    const struct dvbridge_native_overlay *gui;
    float detail;
    bool masked, inferred, rendered, detail_applied, curve_rejected;
};

/* An RGB to XYZ round trip can lift zero channels before PQ encoding. */
static pl_matrix3x3 player_led_matrix(const struct pl_raw_primaries *from,
                                     const struct pl_raw_primaries *to)
{
    return pl_raw_primaries_equal(from,to) ? pl_matrix3x3_identity :
        pl_get_color_mapping_matrix(from,to,PL_INTENT_RELATIVE_COLORIMETRIC);
}

static bool player_led_convert(pl_shader shader,const struct pl_raw_primaries *from,
                               const struct pl_raw_primaries *to, const char *uniform)
{
    if(pl_raw_primaries_equal(from,to))return true;
    const pl_matrix3x3 m=pl_get_color_mapping_matrix(from,to,PL_INTENT_RELATIVE_COLORIMETRIC);
    float columns[3][3];
    for(int i=0;i<3;i++)for(int j=0;j<3;j++)columns[j][i]=m.m[i][j];
    const struct pl_shader_var matrix={.var=pl_var_mat3(uniform),
        .data=columns,.dynamic=true};
    char body[80];
    const int len=snprintf(body,sizeof(body),"color.rgb=%s*color.rgb;\n",uniform);
    if(len<0 || (size_t)len>=sizeof(body))return false;
    return pl_shader_custom(shader,&(struct pl_custom_shader){.input=PL_SHADER_SIG_COLOR,
        .output=PL_SHADER_SIG_COLOR,.variables=&matrix,.num_variables=1,
        .body=body,.description="LLDV linear RGB basis"});
}

static bool player_led_gui(pl_shader shader, const struct player_led_render *r)
{
    const struct dvbridge_policy *policy = &r->plan.creative.policy;
    const struct pl_raw_primaries gamut = cb1_display_primaries(policy);
    const bool pq = r->gui->input_pq;
    const pl_matrix3x3 matrix = player_led_matrix(
        pl_raw_primaries_get(pq ? PL_COLOR_PRIM_BT_2020 : PL_COLOR_PRIM_BT_709), &gamut);
    float columns[3][3];
    for (int row=0; row<3; row++)
        for (int column=0; column<3; column++)
            columns[column][row] = matrix.m[row][column];
    const float scale = (pq ? 10000.0f : 203.0f) / policy->tv.peak_nits;
    const struct pl_shader_var vars[] = {
        {.var=pl_var_vec4("ll_gui_rect"), .data=r->gui->rect, .dynamic=true},
        {.var=pl_var_mat3("ll_gui_matrix"), .data=columns, .dynamic=true},
        {.var=pl_var_float("ll_gui_scale"), .data=&scale, .dynamic=true},
    };
    const struct pl_shader_desc desc[] = {
        {.desc={.name="ll_gui_input",.type=PL_DESC_SAMPLED_TEX},
         .binding={.object=r->gui->texture,.sample_mode=PL_TEX_SAMPLE_NEAREST}},
        {.desc={.name="ll_gui_degamma",.type=PL_DESC_SAMPLED_TEX},
         .binding={.object=r->gui->degamma,.sample_mode=PL_TEX_SAMPLE_LINEAR}},
    };
    return pl_shader_custom(shader,&(struct pl_custom_shader){
        .input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
        .variables=vars,.num_variables=3,.descriptors=desc,.num_descriptors=2,
        .description="Blend Kodi GUI in display-linear RGB",
        .prelude=pq ? "#define CB1_LLDV_GUI_PQ 1\n" :
            r->gui->sdr_premultiplied ? "#define CB1_LLDV_GUI_PREMULTIPLIED 1\n" : NULL,
        .header="vec4 ll_gui_blend(vec4 video,ivec2 pix){\n"
                "  if(all(lessThan(ll_gui_rect.xy,ll_gui_rect.zw)) &&\n"
                "     (any(lessThan(vec2(pix),ll_gui_rect.xy)) ||\n"
                "      any(greaterThanEqual(vec2(pix),ll_gui_rect.zw))))return video;\n"
                "  pix.y=textureSize(ll_gui_input,0).y-1-pix.y;\n"
                "  vec4 ui=texelFetch(ll_gui_input,pix,0);\n"
                "  if(ui.a==0.0)return video;\n"
                "#ifdef CB1_LLDV_GUI_PQ\n"
                "  vec3 q=pow(clamp(ui.rgb/ui.a,0.0,1.0),vec3(32.0/2523.0));\n"
                "  vec3 rgb=pow(max(q-3424.0/4096.0,0.0)/(2413.0/128.0-(2392.0/128.0)*q),\n"
                "               vec3(16384.0/2610.0));\n"
                "#else\n"
                "#ifdef CB1_LLDV_GUI_PREMULTIPLIED\n"
                "  ui.rgb=clamp(ui.rgb/ui.a,0.0,1.0);\n"
                "#endif\n"
                "  float width=float(textureSize(ll_gui_degamma,0).x);\n"
                "  vec3 coord=(ui.rgb*(width-1.0)+0.5)/width;\n"
                "  float red=textureLod(ll_gui_degamma,vec2(coord.r,.5),0.0).r;\n"
                "  vec3 rgb=vec3(red);\n"
                "  if(ui.r!=ui.g || ui.r!=ui.b){\n"
                "    rgb.g=textureLod(ll_gui_degamma,vec2(coord.g,.5),0.0).r;\n"
                "    rgb.b=textureLod(ll_gui_degamma,vec2(coord.b,.5),0.0).r;\n"
                "  }\n"
                "#endif\n"
                "  rgb=clamp(ll_gui_matrix*rgb*ll_gui_scale,0.0,1.0);\n"
                "#ifdef CB1_LLDV_GUI_PQ\n"
                "  return vec4(mix(video.rgb,rgb,ui.a),video.a);\n"
                "#else\n"
                "  return vec4(mix(clamp(video.rgb,0.0,1.0),rgb,ui.a),video.a);\n"
                "#endif\n"
                "}\n"
                "#define CB1_LLDV_FINISH(color) ll_gui_blend((color),ivec2(gl_FragCoord.xy))\n",
    });
}

static bool decode_master_codes(pl_shader sh, const struct pl_dovi_metadata *mapping, unsigned depth)
{
    struct pl_dovi_metadata dovi=*mapping;
    struct pl_color_repr repr={.sys=PL_COLOR_SYSTEM_DOLBYVISION,.levels=PL_COLOR_LEVELS_FULL,
        .bits={.sample_depth=depth,.color_depth=depth},.dovi=&dovi};
    /* Raw storage is code/(2^depth-1). RPU matrices work in code/2^depth,
     * and libplacebo normally scales RPU offsets to the storage domain. */
    /* Center first so a contracted scale and subtraction cannot leave
     * residual chroma on an exactly neutral code. */
    const float scale=1-ldexpf(1,-(int)depth);
    float storage[4]={[3]=scale};
    for(int i=0;i<3;i++){
        dovi.comp[i].num_pivots=0;
        storage[i]=dovi.nonlinear_offset[i]/scale;
        dovi.nonlinear_offset[i]=0;
    }
    dovi.nlq_active=false;
    const struct pl_shader_var transform={.var=pl_var_vec4("player_led_codes"),.data=storage,.dynamic=true};
    const struct pl_custom_shader normalize={.input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
        .variables=&transform,.num_variables=1,
        .body="color.rgb=(color.rgb-player_led_codes.xyz)*player_led_codes.w;\n",
        .description="Normalize reconstructed Dolby Vision codes"};
    if(!pl_shader_custom(sh,&normalize))return false;
    pl_shader_decode_color_ex(sh,&(struct pl_color_decode_args){.repr=&repr,.cb1_dovi_linear=true});
    return true;
}

static struct pl_hook_res player_led_map(void *priv,const struct pl_hook_params *p)
{
    struct player_led_render *render=priv;
    const struct pl_custom_shader without_gui = {
        .input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
        .prelude="#define CB1_LLDV_FINISH(color) (color)\n",
    };
    if (!(render->gui && !render->detail ? player_led_gui(p->sh,render) : pl_shader_custom(p->sh,&without_gui)))
        return (struct pl_hook_res){.failed=true};
    if(render->masked && !(render->detail && render->inferred)){
        const struct pl_shader_var area={.var=pl_var_vec4("player_led_area"),
            .data=render->area,.dynamic=true};
        const struct pl_custom_shader mask={.input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
            .variables=&area,.num_variables=1,
            .body="vec2 pos=gl_FragCoord.xy;\n"
                  "if(any(lessThan(pos,player_led_area.xy)) || "
                  "any(greaterThanEqual(pos,player_led_area.zw)))"
                  "return CB1_LLDV_FINISH(vec4(0.0,0.0,0.0,1.0));\n",
            .description="Blank outside the Dolby Vision active picture"};
        if(!pl_shader_custom(p->sh,&mask))return (struct pl_hook_res){.failed=true};
    }
    const struct cb1_hdr10_expert_plan *plan=&render->plan;
    if(!decode_master_codes(p->sh,&plan->source.dovi,render->depth))
        return (struct pl_hook_res){.failed=true};
    const float *scope_area = render->studio_peak &&
        render->studio_peak->params.size == PL_CB1_SCOPE_WORDS * sizeof(uint32_t) ? render->area : NULL;
    pl_shader_cb1_sample_source_peak(p->sh,render->studio_peak,&plan->source.color,true,scope_area);
    /* Count active black samples before the exact-black fast path, even
     * when Studio isn't collecting a separate peak. */
    if(render->curve && render->curve->dynamic_peak)
        pl_shader_cb1_sample_dynamic_peak(p->sh,render->curve->dynamic_peak,&plan->source.color,true,render->dynamic_area);
    const bool preserve_black=!plan->tone.output_min;
    const struct pl_cb1_processing *processing = render->curve ? render->curve->processing : NULL;
    const bool lift_black=preserve_black && profile_processes_black(processing);
    /* Exact signal black only needs the mapper when a calibrated floor is set.
     * With an optional peak sample, defer the same exact-black return until
     * the reduction: black is a real zero-nit sample, not a missing value. */
    const bool sample_black=preserve_black && !lift_black && render->studio_peak;
    const struct pl_custom_shader capture={.input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
        .header=lift_black || sample_black?"bool player_led_black;\n":NULL,
        .body=lift_black || sample_black?"player_led_black=all(lessThanEqual(color.rgb,vec3(0.0)));\n":
            "if(all(lessThanEqual(color.rgb,vec3(0.0))))"
            "return CB1_LLDV_FINISH(vec4(0.0,0.0,0.0,1.0));\n",
        .description="Preserve exact signal black"};
    if(preserve_black && !pl_shader_custom(p->sh,&capture))return (struct pl_hook_res){.failed=true};
    struct pl_color_map_params mapper=pl_color_map_default_params;
    mapper.metadata=PL_HDR_METADATA_HDR10;
    mapper.gamut_mapping=&pl_gamut_map_relative;
    mapper.gamut_expansion=false;
    mapper.force_tone_mapping_lut=true;
    mapper.lut_size=plan->tone.lut_size;
    mapper.cb1_fp32_tone_lut=true;
    const bool replace = render->curve && pl_cb1_hdr_mapping_active(render->curve->hdr_mapping);
    struct pl_color_map_args args = {.src=plan->source.color,.dst=plan->target,
        .state=render->state,.prelinearized=true,.cb1_tone_map=replace ? NULL : &plan->tone};
    /* Mid Contrast also leaves the display floor fixed. Keep the
     * shared endpoint exact through PQ and gain LUT interpolation. L8
     * colour-only trims preserve neutrals, L2 can also affect their gain. */
    const float floor_nits=plan->creative.policy.expert_black_nits;
    const bool shared_floor=!render->curve || !render->curve->count || render->curve->output[0]<=floor_nits;
    /* The shadow warp only resamples interior LUT cells, never the first. */
    const bool plateau=floor_nits>0 && shared_floor && !replace &&
        !(plan->creative.applied_levels&(1u<<2)) &&
        !plan->tone_shape[0] && !plan->tone_shape[1] && !plan->tone_shape[2];
    const float floor_linear=floor_nits/PL_COLOR_SDR_WHITE;
    const struct pl_shader_var floor_var={.var=pl_var_float("player_led_floor"),.data=&floor_linear,.dynamic=true};
    if(plateau && !pl_shader_custom(p->sh,&(struct pl_custom_shader){
        .input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,.variables=&floor_var,.num_variables=1,
        .header="bool player_led_at_floor;\n",
        .body="player_led_at_floor=color.r<=player_led_floor && color.r==color.g && color.r==color.b;\n"}))
        return (struct pl_hook_res){.failed=true};
    if(plan->creative.backend==DVBRIDGE_CREATIVE_CM4 &&
       !l8_source(p->sh,&render->cm4,pl_raw_primaries_get(args.src.primaries),args.prelinearized))
        return (struct pl_hook_res){.failed=true};
    if (replace) {
        args.dst.hdr.min_luma = plan->creative.policy.expert_black_nits;
        const struct pl_cb1_luminance_curve base = {.hdr_mapping=render->curve->hdr_mapping};
        pl_shader_color_map_cb1_curve(p->sh,&mapper,&args,&base);
    } else {
        args.cb1_tone_black_nits=floor_nits;
        if (plan->tone.function==&pl_tone_map_clip && floor_nits>0)
            args.dst.hdr.min_luma=floor_nits;
        args.cb1_cm4 = plan->scene;
        memcpy(args.cb1_tone_shape,plan->tone_shape,sizeof(args.cb1_tone_shape));
        pl_shader_color_map_cb1_expert_mid_contrast(p->sh, &mapper, &args, NULL,
                                                  plan->shadow_offset, plan->mid_contrast_bias);
    }
    const struct pl_custom_shader zero={.input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
        .body="if(player_led_black)color.rgb=vec3(0.0);\n",
        .description="Restore signal black before creative grading"};
    if(preserve_black && lift_black && !pl_shader_custom(p->sh,&zero))
        return (struct pl_hook_res){.failed=true};
    const bool edid=plan->creative.policy.lldv_edid_version;
    const struct pl_raw_primaries *basis=pl_raw_primaries_get(plan->target.primaries);
    const struct pl_raw_primaries *target=&plan->target.hdr.prim;
    if(edid && !player_led_convert(p->sh,basis,target,"player_led_edid"))return (struct pl_hook_res){.failed=true};
    if(plan->creative.backend==DVBRIDGE_CREATIVE_CM4 &&
       !creative_cm4_shader(p->sh,&render->cm4,target,&plan->creative.cm4_output.primaries,replace))
        return (struct pl_hook_res){.failed=true};
    /* libplacebo's final plane swizzle clips to [0,1], even on float targets. */
    /* Divide by the packer's scale. Rounding its reciprocal independently
     * can move a neutral sample across a 12-bit half-step. */
    const float peak=plan->creative.policy.tv.peak_nits/PL_COLOR_SDR_WHITE;
    struct pl_shader_var output_scale={.var=pl_var_float("player_led_peak"),.data=&peak,.dynamic=true};
    const struct pl_custom_shader output={.input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
        .variables=&output_scale,.num_variables=1,
        .body="color.rgb/=player_led_peak;\n"
              "color=CB1_LLDV_FINISH(color);\n",
        .description="Store linear RGB relative to target peak"};
    const bool trimmed=player_led_grade(p->sh,render->state,&plan->creative,&plan->tone,
        &plan->target,render->curve,&render->curve_rejected);
    if(trimmed && sample_black && !pl_shader_custom(p->sh,&zero))
        return (struct pl_hook_res){.failed=true};
    if(trimmed && plateau && !pl_shader_custom(p->sh,&(struct pl_custom_shader){
        .input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
        .body="if(player_led_at_floor)color.rgb=vec3(player_led_floor);\n"}))
        return (struct pl_hook_res){.failed=true};
    if (trimmed && render->studio_peak)
        pl_shader_cb1_sample_peak(p->sh,render->studio_peak,target,NULL);
    render->rendered=trimmed && player_led_processing(p->sh,render->state,processing,target,
        &plan->creative.policy,replace?&render->curve->hdr_mapping:NULL);
    if (render->rendered && sample_black)
        render->rendered=pl_shader_custom(p->sh,&zero);
    if (render->rendered && render->studio_peak && !render->detail)
        pl_shader_cb1_sample_output_peak(p->sh,render->studio_peak,target,scope_area);
    render->rendered=render->rendered && pl_shader_custom(p->sh,&output);
    return (struct pl_hook_res){.failed=!render->rendered,.output=PL_HOOK_SIG_NONE};
}

static struct pl_hook_res player_led_detail(void *priv,const struct pl_hook_params *p)
{
    struct player_led_render *r=priv;
    pl_shader sh=pl_dispatch_begin(p->dispatch);
    r->detail_applied=player_led_detail_shader(sh,p,r->area,1,r->detail,r->inferred);
    if(r->detail_applied && r->studio_peak){
        const float scale=r->plan.creative.policy.tv.peak_nits/PL_COLOR_SDR_WHITE;
        const struct pl_shader_var var={.var=pl_var_float("detail_sample_units"),.data=&scale,.dynamic=true};
        r->detail_applied=pl_shader_custom(sh,&(struct pl_custom_shader){.input=PL_SHADER_SIG_COLOR,
            .output=PL_SHADER_SIG_COLOR,.variables=&var,.num_variables=1,
            .header="vec3 detail_sample_rgb;\n",
            .body="detail_sample_rgb=color.rgb;color.rgb*=detail_sample_units;\n"});
        if(r->detail_applied)
            pl_shader_cb1_sample_output_peak(sh,r->studio_peak,&r->plan.target.hdr.prim,r->area);
        r->detail_applied=r->detail_applied && pl_shader_custom(sh,&(struct pl_custom_shader){
            .input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,.body="color.rgb=detail_sample_rgb;\n"});
    }
    if(r->gui)
        r->detail_applied=r->detail_applied && player_led_gui(sh,r) &&
            pl_shader_custom(sh,&(struct pl_custom_shader){.input=PL_SHADER_SIG_COLOR,
                .output=PL_SHADER_SIG_COLOR,.body="color=CB1_LLDV_FINISH(color);\n"});
    if(!r->detail_applied){
        pl_dispatch_abort(p->dispatch,&sh);
        return (struct pl_hook_res){.failed=true};
    }
    return (struct pl_hook_res){.output=PL_HOOK_SIG_COLOR,.sh=sh,.color=p->color,
        .repr=p->repr,.components=p->components,.rect=p->rect};
}

enum cb1_master_status dvbridge_render_player_led_frame(struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy,const struct pl_frame *source,const void *metadata,
    size_t bytes,double pts,double el_pts,pl_tex target,pl_buf host,struct dvbridge_creative_plan *applied,
    unsigned rendered_rows[2],const struct dvbridge_native_overlay *gui,
    const struct dvbridge_curve_config *config,const struct dvbridge_geometry *picture)
{
    if(!r || !policy || !source || !target)return CB1_MASTER_INVALID;
    if(!processing_supported(config))return CB1_MASTER_UNSUPPORTED;
    if(dvbridge_curve_active(config) &&
       (policy->mode!=DVBRIDGE_MODE_PLAYER_LED || !policy->lldv_edid_version ||
        config->revision!=policy->revision || !config->source_hdr || !config->output_hdr10 ||
        config->target_nits!=(float)policy->tv.peak_nits || !dvbridge_curve_controls_validate(config) ||
        !quick_matches_display(config,policy)))
        return CB1_MASTER_INVALID;
    if(gui && (!gui->texture || !gui->degamma ||
        gui->texture->params.w != target->params.w || gui->texture->params.h != target->params.h))
        return CB1_MASTER_UNSUPPORTED;
    struct pl_cb1_luminance_curve points = dvbridge_curve_active(config) ? luminance_curve(config,1) :
        (struct pl_cb1_luminance_curve){0};
    resolve_hdr_base(&points,source,metadata,bytes);
    resolve_dynamic_peak(r,&points,source,metadata,bytes,0,pts);
    struct player_led_render render={.state=&r->creative_state,.gui=gui,.curve=local_curve_active(&points) ? &points : NULL,.studio_peak=r->studio_peak};
    const bool paired=source->enhancement_layer && pts==el_pts;
    const int w=target->params.w,h=target->params.h;
    if (picture && (picture->source_width != w || picture->source_height != h))
        return CB1_MASTER_INVALID;
    const struct dvbridge_geometry geometry=picture ? source_geometry(*picture) :
        (struct dvbridge_geometry){w,h,0,0,w,h,w,h};
    if(!player_led_options(&render.plan,&render.cm4,r,policy,metadata,bytes,paired,render.curve) ||
       !reference_area(render.area,metadata,geometry,true,&render.inferred))
        return CB1_MASTER_INVALID;
    render.plan.source.dovi.cb1_canonical_rgb = dvbridge_dv_source_matches_output(metadata);
    const float *area=render.area;
    memcpy(render.dynamic_area,area,sizeof(render.dynamic_area));
    if(config)
        intersect_analysis_area(render.dynamic_area,config->dynamic_source_crop);
    render.masked=area[0]!=0 || area[1]!=0 || area[2]!=w || area[3]!=h;
    render.depth=av_dovi_get_header(metadata)->vdr_bit_depth;
    const struct pl_hook hook={.stages=PL_HOOK_OUTPUT,.input=PL_HOOK_SIG_COLOR,
        .priv=&render,.hook=player_led_map,
        .signature=player_led_hook_signature+(gui?2:0)};
    const struct pl_hook detail_hook={.stages=PL_HOOK_OUTPUT,.input=PL_HOOK_SIG_TEX,
        .priv=&render,.hook=player_led_detail,.signature=player_led_detail_signature};
    const struct pl_hook *hooks[]={&hook,&detail_hook};
    const float native_detail=player_led_detail_strength(&render.plan.tone,&render.plan.creative,&render.cm4);
    if(!(render.curve && pl_cb1_hdr_mapping_active(render.curve->hdr_mapping)))
        render.detail=native_detail;
    int active_rows[]={area[1],area[3]};
    if(host && gui){
        // The CPU packer treats rows outside this range as black.
        const bool bounded=gui->rect[1]<gui->rect[3];
        active_rows[0]=bounded?(int)fminf(active_rows[0],gui->rect[1]):0;
        active_rows[1]=bounded?(int)fmaxf(active_rows[1],gui->rect[3]):h;
    }
    int count=render.detail?2:1;
    const bool full_gui=gui && !host;
    const int *prune=full_gui || render.detail?NULL:active_rows;
    enum cb1_master_status status=cb1_master_reconstruct_hooks(r->renderer,source,metadata,bytes,
        pts,el_pts,target,hooks,count,prune,host);
    if(render.curve_rejected){
        reset_rejected_curve(r->renderer,hook.signature);
        return CB1_MASTER_FAILED;
    }
    if (r->studio_scope_active) {
        const struct pl_render_errors errors = pl_renderer_get_errors(r->renderer);
        if ((status != CB1_MASTER_READY || !render.rendered || errors.errors ||
             errors.num_disabled_hooks) && retire_failed_studio_peak(r)) {
            render.studio_peak = NULL;
            render.rendered = render.detail_applied = false;
            status = cb1_master_reconstruct_hooks(r->renderer,source,metadata,bytes,
                pts,el_pts,target,hooks,count,prune,host);
        }
    }
    if(render.detail && (!render.detail_applied ||
       detail_hook_failed(pl_renderer_get_errors(r->renderer),player_led_detail_signature)) &&
       !pl_gpu_is_failed(r->gpu)){
        render.detail=0;
        render.detail_applied=render.rendered=false;
        count=1;
        prune=full_gui?NULL:active_rows;
        pl_renderer_reset_errors(r->renderer,NULL);
        status=cb1_master_reconstruct(r->renderer,source,metadata,bytes,
            pts,el_pts,target,&hook,prune,host);
    }
    struct pl_cb1_luminance_curve fallback;
    if (points.dynamic_peak) {
        const struct pl_render_errors errors=pl_renderer_get_errors(r->renderer);
        if ((status!=CB1_MASTER_READY || !render.rendered || errors.errors || errors.num_disabled_hooks) && retire_dynamic_peak(r)) {
            fallback=dynamic_fallback(&points);
            render.curve=&fallback;
            render.rendered=false;
            render.detail_applied=false;
            status=cb1_master_reconstruct_hooks(r->renderer,source,metadata,bytes,
                pts,el_pts,target,hooks,count,prune,host);
        }
    }
    if (render.studio_peak) {
        const struct pl_render_errors errors=pl_renderer_get_errors(r->renderer);
        if ((status!=CB1_MASTER_READY || !render.rendered || errors.errors || errors.num_disabled_hooks) && retire_failed_studio_peak(r)) {
            render.studio_peak=NULL;render.rendered=false;
            render.detail_applied=false;
            status=cb1_master_reconstruct_hooks(r->renderer,source,metadata,bytes,
                pts,el_pts,target,hooks,count,prune,host);
        }
    }
    if(status!=CB1_MASTER_READY)return status;
    if(!render.rendered || (render.detail && !render.detail_applied))return CB1_MASTER_FAILED;
    if(render.detail_applied)player_led_detail_receipt(&render.plan.creative);
    const bool base_replaced = render.curve && pl_cb1_hdr_mapping_active(render.curve->hdr_mapping);
    player_led_profile_receipt(&render.plan.creative, &render.cm4, base_replaced);
    player_led_l2_receipt(&render.plan.creative, base_replaced, native_detail!=0);
    if(applied)*applied=render.plan.creative;
    if(rendered_rows){
        rendered_rows[0]=active_rows[0];
        rendered_rows[1]=active_rows[1];
    }
    return CB1_MASTER_READY;
}

enum cb1_master_status dvbridge_render_player_led_curve(struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy,const struct pl_frame *source,const void *metadata,
    size_t bytes,double pts,double el_pts,pl_tex target,struct dvbridge_creative_plan *applied,
    const struct dvbridge_curve_config *curve)
{
    return dvbridge_render_player_led_frame(r,policy,source,metadata,bytes,pts,el_pts,target,NULL,applied,NULL,NULL,curve,NULL);
}

enum cb1_master_status dvbridge_render_player_led(struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy,const struct pl_frame *source,const void *metadata,
    size_t bytes,double pts,double el_pts,pl_tex target,struct dvbridge_creative_plan *applied)
{
    return dvbridge_render_player_led_curve(r,policy,source,metadata,bytes,pts,el_pts,target,applied,NULL);
}

enum cb1_master_status dvbridge_render_player_led_gui_curve(struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy,const struct pl_frame *source,const void *metadata,
    size_t bytes,double pts,double el_pts,pl_tex target,const struct dvbridge_native_overlay *gui,
    struct dvbridge_creative_plan *applied,const struct dvbridge_curve_config *curve)
{
    return dvbridge_render_player_led_frame(r,policy,source,metadata,bytes,pts,el_pts,target,NULL,applied,NULL,gui,curve,NULL);
}

enum cb1_master_status dvbridge_render_player_led_gui(struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy,const struct pl_frame *source,const void *metadata,
    size_t bytes,double pts,double el_pts,pl_tex target,const struct dvbridge_native_overlay *gui,
    struct dvbridge_creative_plan *applied)
{
    return dvbridge_render_player_led_gui_curve(r,policy,source,metadata,bytes,pts,el_pts,target,gui,applied,NULL);
}

enum cb1_master_status dvbridge_render_player_led_host_curve(struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy,const struct pl_frame *source,const void *metadata,
    size_t bytes,double pts,double el_pts,pl_tex scratch,pl_buf host,struct dvbridge_creative_plan *applied,
    unsigned active_rows[2],const struct dvbridge_native_overlay *gui,const struct dvbridge_curve_config *curve)
{
    if(!host)return CB1_MASTER_INVALID;
    return dvbridge_render_player_led_frame(r,policy,source,metadata,bytes,pts,el_pts,scratch,host,applied,active_rows,gui,curve,NULL);
}

enum cb1_master_status dvbridge_render_player_led_host(struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy,const struct pl_frame *source,const void *metadata,
    size_t bytes,double pts,double el_pts,pl_tex scratch,pl_buf host,struct dvbridge_creative_plan *applied,
    unsigned active_rows[2])
{
    return dvbridge_render_player_led_host_curve(r,policy,source,metadata,bytes,pts,el_pts,scratch,host,
        applied,active_rows,NULL,NULL);
}

static struct pl_hook_res player_led_source_input(void *priv,const struct pl_hook_params *p)
{
    struct player_led_render *render=priv;
    const float area[4]={p->rect.x0,p->rect.y0,p->rect.x1,p->rect.y1};
    pl_shader_cb1_sample_source_peak(p->sh,render->studio_peak,&render->plan.source.color,
        p->color.transfer==PL_COLOR_TRC_LINEAR,area);
    return (struct pl_hook_res){.output=PL_HOOK_SIG_NONE};
}

static struct pl_hook_res player_led_source_output(void *priv,const struct pl_hook_params *p)
{
    struct player_led_render *render=priv;
    const struct dvbridge_policy *policy=&render->plan.creative.policy;
    struct pl_raw_primaries gamut=cb1_display_primaries(policy);
    pl_shader_linearize(p->sh,&pl_color_space_hdr10);
    const float relative=PL_COLOR_SDR_WHITE/policy->tv.peak_nits;
    const struct pl_shader_var scale={.var=pl_var_float("lldv_source_relative"),
        .data=&relative,.dynamic=true};
    render->rendered=player_led_convert(p->sh,pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020),
        &gamut,"lldv_source_gamut") &&
        pl_shader_custom(p->sh,&(struct pl_custom_shader){.input=PL_SHADER_SIG_COLOR,
            .output=PL_SHADER_SIG_COLOR,.variables=&scale,.num_variables=1,
            .body="color=vec4(clamp(color.rgb*lldv_source_relative,0.0,1.0),1.0);\n"});
    if(render->rendered && render->source_limit>0)
        render->rendered=limit_converted_peak(p->sh,render->source_limit,&gamut);
    if(render->rendered && render->studio_peak) {
        // The mapper has resolved the actual EDID gamut and clipped normalized
        // display samples. Recover light units for the scopes before GUI.
        const float units=1.0f/relative;
        const float area[4]={p->rect.x0,p->rect.y0,p->rect.x1,p->rect.y1};
        const struct pl_shader_var scale_scope={.var=pl_var_float("lldv_scope_units"),
            .data=&units,.dynamic=true};
        render->rendered=pl_shader_custom(p->sh,&(struct pl_custom_shader){
            .input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
            .variables=&scale_scope,.num_variables=1,
            .header="vec4 cb1_lldv_scope_signal;\n",
            .body="cb1_lldv_scope_signal=color;color.rgb*=lldv_scope_units;\n"});
        if(render->rendered){
            pl_shader_cb1_sample_peak(p->sh,render->studio_peak,&gamut,area);
            pl_shader_cb1_sample_output_peak(p->sh,render->studio_peak,&gamut,area);
            render->rendered=pl_shader_custom(p->sh,&(struct pl_custom_shader){
                .input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
                .body="color=cb1_lldv_scope_signal;\n"});
        }
    }
    if(render->rendered && render->gui)
        render->rendered=player_led_gui(p->sh,render) &&
            pl_shader_custom(p->sh,&(struct pl_custom_shader){.input=PL_SHADER_SIG_COLOR,
                .output=PL_SHADER_SIG_COLOR,.body="color=CB1_LLDV_FINISH(color);\n"});
    return (struct pl_hook_res){.failed=!render->rendered,.output=PL_HOOK_SIG_NONE};
}

bool dvbridge_render_player_led_source_curve(struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy,const struct pl_frame *source,pl_tex target,
    const struct dvbridge_native_overlay *gui,const struct dvbridge_curve_config *config,
    uint64_t stream,double pts)
{
    if(!r || !policy || policy->mode!=DVBRIDGE_MODE_PLAYER_LED || !policy->lldv_edid_generation ||
       !policy->lldv_edid_version || dvbridge_policy_validate(policy)!=DVBRIDGE_POLICY_VALID ||
       !source || source->repr.dovi || source->enhancement_layer || !target ||
       (gui && (!gui->texture || !gui->degamma || gui->input_pq ||
        gui->texture->params.w!=target->params.w || gui->texture->params.h!=target->params.h)))
        return false;
    const bool profiled=dvbridge_curve_active(config);
    if(profiled && (!processing_supported(config) || !dvbridge_curve_controls_validate(config) ||
        config->source_hdr!=pl_color_transfer_is_hdr(source->color.transfer) || !config->output_hdr10 ||
        config->revision!=policy->revision || config->target_nits!=(float)policy->tv.peak_nits ||
        !quick_matches_display(config,policy)))
        return false;

    struct pl_frame image=*source;
    if(image.color.transfer==PL_COLOR_TRC_HLG)
        image.color=cb1_hlg_reference_color(PL_COLOR_TRC_HLG);
    const float sdr_white=profiled && config->hdr_mapping.target_peak ? 100 :
        profiled ? config->sdr_white_nits : PL_COLOR_SDR_WHITE;
    if(profiled && !config->source_hdr)
        image.color.hdr=(struct pl_hdr_metadata){.max_luma=sdr_white,.min_luma=PL_COLOR_HDR_BLACK};
    struct pl_frame output={.num_planes=1,.planes={{.texture=target,.components=4,
        .component_mapping={0,1,2,3}}},.repr=pl_color_repr_rgb,.color=pl_color_space_hdr10};
    output.color.hdr=(struct pl_hdr_metadata){.max_luma=policy->tv.peak_nits,
        .min_luma=fmax(policy->expert_black_nits,PL_COLOR_HDR_BLACK),
        .prim=cb1_display_primaries(policy)};
    struct player_led_render render={.gui=gui,.plan.creative.policy=*policy,.plan.source.color=image.color};
    if(profiled)
        render.source_limit=spatial_limit(&config->hdr_mapping,policy->tv.peak_nits);
    // Keep the lightweight authored-curve peak probe on its normal mapping
    // stages. Full scopes need the actual LLDV signal after gamut conversion.
    if(r->studio_peak && (!profiled || r->studio_peak->params.size==PL_CB1_SCOPE_WORDS*sizeof(uint32_t)))
        render.studio_peak=r->studio_peak;
    pl_buf *hook_peak=render.studio_peak ? &render.studio_peak : NULL;
    const struct pl_hook input_hook={.stages=PL_HOOK_SCALED,.input=PL_HOOK_SIG_COLOR,
        .priv=&render,.hook=player_led_source_input,.signature=0x434231504c530002ULL};
    const struct pl_hook hook={.stages=PL_HOOK_OUTPUT,.input=PL_HOOK_SIG_COLOR,
        .priv=&render,.hook=player_led_source_output,.signature=0x434231504c530001ULL};
    const struct pl_hook *hooks[]={&hook,&input_hook};
    struct pl_color_map_params map=pl_color_map_default_params;
    map.gamut_mapping=&pl_gamut_map_relative;
    map.gamut_expansion=false;
    map.inverse_tone_mapping=false;
    map.tone_mapping_function=&pl_tone_map_spline;
    struct pl_render_params params=pl_render_default_params;
    params.min_fbo_precision=32;
    params.color_map_params=&map;
    params.peak_detect_params=NULL;
    params.dither_params=NULL;
    params.hooks=hooks;
    params.num_hooks=hook_peak ? 2 : 1;
    if(!profiled){
        resolve_dynamic_peak(r,NULL,NULL,NULL,0,0,0);
        return render_video_retry(r,&image,&output,&params,NULL,hook_peak) && render.rendered;
    }
    struct pl_cb1_luminance_curve curve=luminance_curve(config,config->source_hdr ? 1 : sdr_white/100);
    resolve_hdr_base(&curve,&image,NULL,0);
    resolve_dynamic_peak(r,&curve,&image,NULL,0,stream,pts);
    return render_video_retry(r,&image,&output,&params,&curve,hook_peak) && render.rendered;
}

bool dvbridge_render_player_led_source(struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy,const struct pl_frame *source,pl_tex target,
    const struct dvbridge_native_overlay *gui)
{
    return dvbridge_render_player_led_source_curve(r,policy,source,target,gui,NULL,0,0);
}

pl_tex dvbridge_fit_player_led(struct dvbridge_renderer *r, pl_tex source,
    pl_tex *fitted, struct dvbridge_geometry geometry)
{
    return dvbridge_fit_player_led_frame(r,source,fitted,geometry,NULL,0,NULL,NULL);
}

pl_tex dvbridge_fit_player_led_frame(struct dvbridge_renderer *r, pl_tex source,
    pl_tex *fitted, struct dvbridge_geometry geometry,const void *metadata,size_t bytes,
    const struct dvbridge_policy *policy,const struct dvbridge_curve_config *config)
{
    int width,height;
    pl_rect2df crop;
    struct active_mask mask={.exact_reference=true,.display_linear=policy && metadata};
    if(!r || !fitted || !picture_crop(&crop,geometry,source) ||
       !dvbridge_geometry_raster(geometry,&width,&height) ||
       !dvbridge_geometry_destination(geometry,mask.rect))return NULL;
    if(source->params.w==width && source->params.h==height &&
       !crop.x0 && !crop.y0 && crop.x1==width && crop.y1==height &&
       !mask.rect[0] && !mask.rect[1] && mask.rect[2]==width && mask.rect[3]==height)return source;
    if(metadata && (!dvbridge_metadata_bounds(metadata,bytes) ||
       !reference_area(mask.rect,metadata,geometry,true,NULL)))return NULL;
    if(policy && dvbridge_curve_active(config))
        mask.fit_limit=spatial_limit(&config->hdr_mapping,policy->tv.peak_nits);
    if(!metadata && mask.fit_limit>0)mask.converted=policy;
    if(!pl_tex_recreate(r->gpu,fitted,pl_tex_params(.w=width,.h=height,
        .format=source->params.format,.sampleable=true,.renderable=true)))return NULL;
    struct pl_frame image={.num_planes=1,
        .planes={{.texture=source,.components=4,.component_mapping={0,1,2,3}}},
        .repr=pl_color_repr_rgb,.color=pl_color_space_srgb,.crop=crop};
    image.color.transfer=PL_COLOR_TRC_LINEAR;
    if(mask.display_linear){
        image.color.primaries=policy->tv.gamut==DVBRIDGE_GAMUT_BT709?PL_COLOR_PRIM_BT_709:
            policy->tv.gamut==DVBRIDGE_GAMUT_P3_D65?PL_COLOR_PRIM_DISPLAY_P3:PL_COLOR_PRIM_BT_2020;
        image.color.hdr=(struct pl_hdr_metadata){.prim=cb1_display_primaries(policy),
            .min_luma=PL_COLOR_HDR_BLACK,.max_luma=policy->tv.peak_nits};
    }
    struct pl_frame target=image;
    target.planes[0].texture=*fitted;
    target.crop=(pl_rect2df){0,0,width,height};
    const struct pl_hook blank={.stages=PL_HOOK_OUTPUT,.input=PL_HOOK_SIG_COLOR,
        .priv=&mask,.hook=mask_active_area,.signature=0x434231504c440002ULL};
    const struct pl_hook *hooks[]={&blank};
    struct pl_render_params params=pl_render_default_params;
    params.min_fbo_precision=32;
    params.peak_detect_params=NULL;
    params.dither_params=NULL;
    params.sigmoid_params=NULL;
    params.skip_caching_single_frame=true;
    params.hooks=hooks;
    params.num_hooks=1;
    return render_image(r,&image,&target,&params,&mask,NULL,false,NULL)?*fitted:NULL;
}

/* Keep Y' centered on half PQ until rounding, as in the CPU packer.
 * Filtering R'-G' and B'-G' preserves the 1-2-1 phase and neutral chroma. */
#define PLAYER_LED_COLOR_GLSL \
    CB1_CARRIER_GLSL \
    "float lldv_luma(vec3 rgb){\n" \
    "    return dot(rgb,vec3(.2627,.6780,.0593))-.5;\n" \
    "}\n" \
    "vec2 lldv_chroma(vec3 left,vec3 center,vec3 right){\n" \
    "    vec2 d=((left.rb-left.gg)+2.0*(center.rb-center.gg)+(right.rb-right.gg))*.25;\n" \
    "    return .5*d.yx-vec2(.2627/1.8814,.0593/1.4746)*d;\n" \
    "}\n" \
    "vec4 lldv_code(float y,float c,uint padding){\n" \
    "    vec2 v=clamp(vec2(y,c),-.5,.5)*(vec2(3504.0,3584.0)/float(1u<<padding));\n" \
    "    return cb1_carrier(uvec2(ivec2(2008,2048)+(ivec2(floor(v+.5))<<int(padding))));\n" \
    "}\n"

#define PLAYER_LED_SAMPLE_GLSL(sample) \
    PLAYER_LED_COLOR_GLSL \
    "ivec2 lldv_pos; int lldv_even; vec3 lldv_left, lldv_center;\n" \
    "vec3 lldv_sample(int x){\n" \
    "    vec3 rgb=texelFetch(lldv_input,ivec2(x,lldv_pos.y),0).rgb;\n" \
    "    return clamp(" sample ",0.0,1.0)*lldv_scale;\n" \
    "}\n"

static bool player_led_pq(pl_shader sh)
{
    return pl_shader_custom(sh,&(struct pl_custom_shader){
        .input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
        .body=PLAYER_LED_PQ_BODY,
        .description="Encode player-led PQ"});
}

static bool player_led_compute_init(struct player_led_compute *c, pl_gpu gpu)
{
    if (c->tried)
        return c->program != 0;
    c->tried = true;

    /* Reuse libplacebo's stable PQ realization in the GLES compute stage. */
    pl_shader pq = pl_shader_alloc(NULL, pl_shader_params(.gpu=gpu,.cb1_stable_pq=true));
    if (!pq)
        return false;
    if (!player_led_pq(pq)) {
        pl_shader_free(&pq);
        return false;
    }
    const struct pl_shader_res *function = pl_shader_finalize(pq);
    if (!function || function->num_variables || function->num_descriptors ||
        function->num_vertex_attribs || function->num_constants ||
        function->input != PL_SHADER_SIG_COLOR || function->output != PL_SHADER_SIG_COLOR) {
        pl_shader_free(&pq);
        return false;
    }
    const char *parts[] = {
        "#version 310 es\nprecision highp float;precision highp int;\n"
        "layout(local_size_x=16,local_size_y=8) in;\n"
        "layout(binding=0) uniform highp sampler2D lldv_input;\n"
        "layout(rgba8,binding=0) uniform highp writeonly image2D lldv_output;\n"
        "uniform mat3 lldv_matrix;uniform float lldv_scale;uniform int lldv_flip;uniform uint lldv_padding;\n",
        function->glsl,
        PLAYER_LED_COLOR_GLSL
        "vec3 lldv_encode(vec3 rgb){\n"
        "    if(lldv_scale==0.0)return clamp(rgb,0.0,1.0);\n"
        "    return ", function->name,
        "(vec4(clamp(lldv_matrix*rgb,0.0,1.0)*lldv_scale,1.0)).rgb;\n"
        "}\n"
        "void main(){\n"
        "    ivec2 out_pos=ivec2(gl_GlobalInvocationID.xy)*ivec2(2,1);\n"
        "    ivec2 size=textureSize(lldv_input,0);\n"
        "    if(any(greaterThanEqual(out_pos,size)))return;\n"
        "    ivec2 pos=out_pos;if(lldv_flip!=0)pos.y=size.y-1-pos.y;\n"
        "    vec3 left=texelFetch(lldv_input,ivec2(max(pos.x-1,0),pos.y),0).rgb;\n"
        "    vec3 center=texelFetch(lldv_input,pos,0).rgb;\n"
        "    vec3 right=texelFetch(lldv_input,pos+ivec2(1,0),0).rgb;\n"
        // PQ(0) rounds to limited-range black at both transport depths.
        "    if(all(equal(left,vec3(0.0))) && all(equal(center,vec3(0.0))) && all(equal(right,vec3(0.0)))){\n"
        "        vec4 black=cb1_carrier(uvec2(256u,2048u));\n"
        "        imageStore(lldv_output,out_pos,black);\n"
        "        imageStore(lldv_output,out_pos+ivec2(1,0),black);\n"
        "        return;\n"
        "    }\n"
        "    left=lldv_encode(left);center=lldv_encode(center);right=lldv_encode(right);\n"
        "    vec2 c=lldv_chroma(left,center,right);\n"
        "    imageStore(lldv_output,out_pos,lldv_code(lldv_luma(center),c.x,lldv_padding));\n"
        "    imageStore(lldv_output,out_pos+ivec2(1,0),lldv_code(lldv_luma(right),c.y,lldv_padding));\n"
        "}\n",
    };
    GLuint shader = glCreateShader(GL_COMPUTE_SHADER);
    GLint compiled = 0, linked = 0;
    if (shader) {
        glShaderSource(shader, sizeof(parts)/sizeof(*parts), parts, NULL);
        glCompileShader(shader);
        glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    }
    pl_shader_free(&pq);

    GLuint program = compiled ? glCreateProgram() : 0;
    if (program) {
        glAttachShader(program, shader);
        glLinkProgram(program);
        glGetProgramiv(program, GL_LINK_STATUS, &linked);
    }
    glDeleteShader(shader);
    if (linked) {
        glGenSamplers(1, &c->sampler);
        glSamplerParameteri(c->sampler, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glSamplerParameteri(c->sampler, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        c->matrix = glGetUniformLocation(program, "lldv_matrix");
        c->scale = glGetUniformLocation(program, "lldv_scale");
        c->flip = glGetUniformLocation(program, "lldv_flip");
        c->padding = glGetUniformLocation(program, "lldv_padding");
    }
    if (glGetError() != GL_NO_ERROR || !linked || !c->sampler ||
        c->matrix < 0 || c->scale < 0 || c->flip < 0 || c->padding < 0) {
        glDeleteProgram(program);
        if (c->sampler)
            glDeleteSamplers(1, &c->sampler);
        c->sampler = 0;
        return false;
    }
    c->program = program;
    return true;
}

static bool player_led_compute_pack(const struct player_led_compute *c, GLuint src, GLuint dst,
    int w, int h, const float *matrix, float scale, int flip, unsigned padding)
{
    GLint active, texture, sampler, program, image, level, layered, layer, access, format;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    glGetIntegerv(GL_CURRENT_PROGRAM, &program);
    glGetIntegeri_v(GL_IMAGE_BINDING_NAME, 0, &image);
    glGetIntegeri_v(GL_IMAGE_BINDING_LEVEL, 0, &level);
    glGetIntegeri_v(GL_IMAGE_BINDING_LAYERED, 0, &layered);
    glGetIntegeri_v(GL_IMAGE_BINDING_LAYER, 0, &layer);
    glGetIntegeri_v(GL_IMAGE_BINDING_ACCESS, 0, &access);
    glGetIntegeri_v(GL_IMAGE_BINDING_FORMAT, 0, &format);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
    glGetIntegerv(GL_SAMPLER_BINDING, &sampler);

    glUseProgram(c->program);
    glUniformMatrix3fv(c->matrix, 1, GL_FALSE, matrix);
    glUniform1f(c->scale, scale);
    glUniform1i(c->flip, flip);
    glUniform1ui(c->padding, padding);
    glBindTexture(GL_TEXTURE_2D, src);
    glBindSampler(0, c->sampler);
    glBindImageTexture(0, dst, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
    bool ok = glGetError() == GL_NO_ERROR;
    if (ok) {
        glDispatchCompute((w/2+15)/16, (h+7)/8, 1);
        glMemoryBarrier(GL_FRAMEBUFFER_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT |
                        GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
        ok = glGetError() == GL_NO_ERROR;
    }
    glBindImageTexture(0, image, level, layered, layer, access, format);
    glBindSampler(0, sampler);
    glBindTexture(GL_TEXTURE_2D, texture);
    glUseProgram(program);
    glActiveTexture(active);
    return glGetError() == GL_NO_ERROR && ok;
}

static bool pack_hdmi_422(struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy, pl_tex source, pl_tex carrier,
    unsigned bits, bool flip_y)
{
    if (!r || !source || !carrier || source == carrier)
        return false;

    const struct pl_tex_params *src = &source->params, *dst = &carrier->params;
    if (!src->sampleable || !dst->renderable || src->d || dst->d ||
        src->w <= 0 || src->w % 2 || src->h <= 0 || src->w != dst->w || src->h != dst->h ||
        !src->format || !dst->format || src->format->type != PL_FMT_FLOAT ||
        dst->format->type != PL_FMT_UNORM || src->format->num_components != 4 ||
        dst->format->num_components != 4)
        return false;
    for (int c = 0; c < 4; c++)
        if (src->format->component_depth[c] != 32 || dst->format->component_depth[c] != 8)
            return false;

    /* Accept actual 2D textures only. A framebuffer-only wrapper can report
     * four 8-bit components even when its encoding or sample count differs. */
    GLenum src_target = 0, dst_target = 0;
    GLint src_format = 0, dst_format = 0;
    GLuint framebuffer = 0;
    GLuint src_name = pl_opengl_unwrap(r->gpu, source, &src_target, &src_format, NULL);
    GLuint dst_name = pl_opengl_unwrap(r->gpu, carrier, &dst_target, &dst_format, &framebuffer);
    if (!src_name || !dst_name || src_name == dst_name || !framebuffer ||
        src_target != GL_TEXTURE_2D || dst_target != GL_TEXTURE_2D ||
        src_format != GL_RGBA32F || dst_format != GL_RGBA8 || glGetError() != GL_NO_ERROR)
        return false;

    GLint draw, samples, encoding, attachment, level, draw_buffer;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, framebuffer);
    bool complete = glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    glGetIntegerv(GL_SAMPLES, &samples);
    glGetIntegerv(GL_DRAW_BUFFER0, &draw_buffer);
    glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
        GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &attachment);
    glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
        GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL, &level);
    glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
        GL_FRAMEBUFFER_ATTACHMENT_COLOR_ENCODING, &encoding);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw);
    if (glGetError() != GL_NO_ERROR || !complete || samples || encoding != GL_LINEAR ||
        draw_buffer != GL_COLOR_ATTACHMENT0 || (GLuint) attachment != dst_name || level)
        return false;

    const struct pl_raw_primaries prim = policy ? cb1_display_primaries(policy) :
        *pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020);
    /* An exact identity keeps zero channels at zero before the PQ curve. */
    const pl_matrix3x3 matrix = player_led_matrix(&prim, pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020));
    float columns[3][3];
    for (int row = 0; row < 3; row++)
        for (int col = 0; col < 3; col++)
            columns[col][row] = matrix.m[row][col];

    const float scale = policy ? policy->tv.peak_nits / PL_COLOR_SDR_WHITE : 1.0f;
    const int flip = flip_y;
    const unsigned padding = 12 - bits;
    /* GLES image stores require immutable textures. Mutable framebuffer
     * targets keep the raster pass with the same layout and quantization. */
    if (r->gpu->glsl.gles && r->gpu->glsl.version >= 310) {
        GLint bound, immutable;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
        glBindTexture(GL_TEXTURE_2D, dst_name);
        glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_IMMUTABLE_FORMAT, &immutable);
        glBindTexture(GL_TEXTURE_2D, bound);
        if (glGetError() != GL_NO_ERROR)
            return false;
        /* HDR10 is already BT.2020 PQ. A zero compute scale bypasses both
         * primary conversion and PQ encoding, preserving the raster contract. */
        if (immutable && player_led_compute_init(&r->player_led_compute, r->gpu))
            return player_led_compute_pack(&r->player_led_compute, src_name, dst_name,
                src->w, src->h, &columns[0][0], policy ? scale : 0.0f, flip, padding);
    }

    if (!picture_dispatch(r)) return false;

    const struct pl_shader_var vars[] = {
        {.var=pl_var_mat3("lldv_matrix"), .data=columns, .dynamic=true},
        {.var=pl_var_float("lldv_scale"), .data=&scale, .dynamic=true},
        {.var=pl_var_int("lldv_flip"), .data=&flip, .dynamic=true},
        {.var=pl_var_uint("lldv_padding"), .data=&padding, .dynamic=true},
    };
    const struct pl_shader_desc input = {
        .desc={.name="lldv_input", .type=PL_DESC_SAMPLED_TEX},
        .binding={.object=source, .sample_mode=PL_TEX_SAMPLE_NEAREST},
    };

    pl_dispatch dispatch = r->player_led_dispatch;
    pl_dispatch_reset_frame(dispatch);
    pl_shader shader = pl_dispatch_begin(dispatch);
    bool ok = pl_shader_custom(shader, &(struct pl_custom_shader){
        .input=PL_SHADER_SIG_NONE, .output=PL_SHADER_SIG_COLOR,
        .output_w=src->w, .output_h=src->h,
        .descriptors=&input, .num_descriptors=1, .variables=vars, .num_variables=4,
        .description="HDMI 4:2:2 carrier",
        .header=pl_raw_primaries_equal(&prim,pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020)) ?
            PLAYER_LED_SAMPLE_GLSL("rgb") : PLAYER_LED_SAMPLE_GLSL("lldv_matrix*rgb"),
        .body=
            "lldv_pos=ivec2(gl_FragCoord.xy);\n"
            "if(lldv_flip!=0)lldv_pos.y=textureSize(lldv_input,0).y-1-lldv_pos.y;\n"
            "lldv_even=lldv_pos.x&~1;\n"
            "color=vec4(lldv_sample(max(lldv_even-1,0)),1.0);\n",
    });

    /* BT.2100 co-sites chroma at the even luma sample. Filter the three PQ
     * samples about that position, with the left edge replicated. */
    const char *steps[] = {
        "lldv_left=color.rgb; color.rgb=lldv_sample(lldv_even);\n",
        "lldv_center=color.rgb; color.rgb=lldv_sample(lldv_even+1);\n",
        "bool odd=(lldv_pos.x&1)!=0;\n"
        "float y=lldv_luma(odd?color.rgb:lldv_center);\n"
        "vec2 c=lldv_chroma(lldv_left,lldv_center,color.rgb);\n"
        "color=lldv_code(y,odd?c.y:c.x,lldv_padding);\n",
    };
    for (int i = 0; ok && i < 3; i++) {
        if (policy && !player_led_pq(shader)) {
            ok=false;
            break;
        }
        ok = pl_shader_custom(shader, &(struct pl_custom_shader){
            .input=PL_SHADER_SIG_COLOR, .output=PL_SHADER_SIG_COLOR, .body=steps[i],
        });
    }
    if (ok) {
        GLint viewport[4], scissor[4];
        glGetIntegerv(GL_VIEWPORT, viewport);
        glGetIntegerv(GL_SCISSOR_BOX, scissor);
        struct transport_write_state state;
        transport_write_begin(&state);
        ok = pl_dispatch_finish(dispatch, pl_dispatch_params(.shader=&shader, .target=carrier));
        ok = glGetError() == GL_NO_ERROR && ok;
        transport_write_end(&state);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw);
        glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
        glScissor(scissor[0], scissor[1], scissor[2], scissor[3]);
        ok = glGetError() == GL_NO_ERROR && ok;
    }
    pl_dispatch_abort(dispatch, &shader);
    return ok;
}

bool dvbridge_pack_player_led_422(struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy, pl_tex linear, pl_tex carrier,
    unsigned bits, bool flip_y)
{
    return policy && (policy->mode == DVBRIDGE_MODE_PLAYER_LED ||
        policy->mode == DVBRIDGE_MODE_HDR10_EXPERT) &&
        dvbridge_policy_validate(policy) == DVBRIDGE_POLICY_VALID &&
        (bits == 10 || bits == 12) && pack_hdmi_422(r, policy, linear, carrier, bits, flip_y);
}

bool dvbridge_resolve_player_led_rgb10(struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy, pl_tex linear, pl_tex rgb10, bool flip_y)
{
    if (!r || !policy || policy->mode != DVBRIDGE_MODE_PLAYER_LED ||
        dvbridge_policy_validate(policy) != DVBRIDGE_POLICY_VALID ||
        !linear || !rgb10 || linear == rgb10 || !linear->params.sampleable ||
        !rgb10->params.renderable || linear->params.w != rgb10->params.w ||
        linear->params.h != rgb10->params.h)
        return false;

    if (!picture_dispatch(r)) return false;
    const struct pl_raw_primaries primaries = cb1_display_primaries(policy);
    const pl_matrix3x3 matrix = player_led_matrix(&primaries, pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020));
    float columns[3][3];
    for (int row = 0; row < 3; ++row)
        for (int col = 0; col < 3; ++col)
            columns[col][row] = matrix.m[row][col];

    const float scale = policy->tv.peak_nits / PL_COLOR_SDR_WHITE;
    const int flip = flip_y;
    const struct pl_shader_var vars[] = {
        {.var=pl_var_mat3("lldv_matrix"), .data=columns, .dynamic=true},
        {.var=pl_var_float("lldv_scale"), .data=&scale, .dynamic=true},
        {.var=pl_var_int("lldv_flip"), .data=&flip, .dynamic=true},
    };
    const struct pl_shader_desc input = {
        .desc={.name="lldv_input", .type=PL_DESC_SAMPLED_TEX},
        .binding={.object=linear, .sample_mode=PL_TEX_SAMPLE_NEAREST},
    };
    pl_dispatch dispatch = r->player_led_dispatch;
    pl_dispatch_reset_frame(dispatch);
    pl_shader shader = pl_dispatch_begin(dispatch);
    bool ok = pl_shader_custom(shader, &(struct pl_custom_shader){
        .input=PL_SHADER_SIG_NONE, .output=PL_SHADER_SIG_COLOR,
        .output_w=linear->params.w, .output_h=linear->params.h,
        .descriptors=&input, .num_descriptors=1, .variables=vars, .num_variables=3,
        .description="LLDV RGB10 scanout",
        .body=
            "ivec2 p=ivec2(gl_FragCoord.xy);\n"
            "if(lldv_flip!=0)p.y=textureSize(lldv_input,0).y-1-p.y;\n"
            "vec3 rgb=texelFetch(lldv_input,p,0).rgb;\n"
            "color=vec4(clamp(lldv_matrix*rgb,0.0,1.0)*lldv_scale,1.0);\n",
    });
    ok = ok && player_led_pq(shader);
    /* A render target can round via FP16 on export. Resolve the 10-bit
     * code before that step, leaving deeper intermediates untouched. */
    const pl_fmt fmt = rgb10->params.format;
    if (ok && fmt->type == PL_FMT_UNORM && fmt->component_depth[0] == 10 &&
        fmt->component_depth[1] == 10 && fmt->component_depth[2] == 10) {
        ok = pl_shader_custom(shader, &(struct pl_custom_shader){
            .input=PL_SHADER_SIG_COLOR, .output=PL_SHADER_SIG_COLOR,
            .description="Resolve player-led RGB10 codes",
            .body="color.rgb=floor(color.rgb*1023.0+0.5)/1023.0;\n",
        });
    }
    if (ok) {
        GLint draw, viewport[4], scissor[4];
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
        glGetIntegerv(GL_VIEWPORT, viewport);
        glGetIntegerv(GL_SCISSOR_BOX, scissor);
        struct transport_write_state state;
        transport_write_begin(&state);
        ok = pl_dispatch_finish(dispatch, pl_dispatch_params(.shader=&shader, .target=rgb10));
        ok = glGetError() == GL_NO_ERROR && ok;
        transport_write_end(&state);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw);
        glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
        glScissor(scissor[0], scissor[1], scissor[2], scissor[3]);
    }
    pl_dispatch_abort(dispatch, &shader);
    return ok;
}

#undef PLAYER_LED_SAMPLE_GLSL
#undef PLAYER_LED_COLOR_GLSL

pl_tex dvbridge_render_texture(const struct dvbridge_renderer *r)
{
    if(r && r->dv.active && (r->dv.ai_direct_lean || r->enhanced_skip_aux) && !r->dv.output.intermediate)return NULL;
    return r && r->ready && !r->packed && !r->direct_output ?
        (r->dv.active && r->dv.output.intermediate ? r->dv.output.intermediate : r->rgb) : NULL;
}

bool dvbridge_render_hdr10(struct dvbridge_renderer *r, pl_tex output,
                          bool flip, bool limited, unsigned bits)
{
    if (r && (r->policy_ready || r->dv.active || r->direct_output)) return false;
    if (!r || !r->ready || r->packed || !output || bits < 10 || bits > 16 ||
        !r->rgb || output->params.w != r->rgb->params.w ||
        output->params.h != r->rgb->params.h) {
        if (r) r->ready = false;
        return false;
    }
    struct pl_frame source = {
        .num_planes = 1,
        .planes = {{.texture = r->rgb, .components = 4, .component_mapping = {0, 1, 2, 3}}},
        .repr = pl_color_repr_rgb,
        .color = r->reconstructed_color,
    };
    struct pl_frame target = source;
    target.planes[0].texture = output;
    target.planes[0].flipped = flip;
    target.repr.levels = limited ? PL_COLOR_LEVELS_LIMITED : PL_COLOR_LEVELS_FULL;
    target.repr.bits.sample_depth = bits;
    target.repr.bits.color_depth = bits;
    struct pl_render_params params = pl_render_default_params;
    params.min_fbo_precision = 32;
    params.peak_detect_params = NULL;
    params.frame_mixer = NULL;
    params.skip_caching_single_frame = true;
    params.dither_params = &pl_dither_default_params;
    // Identical source/target color spaces preserve absolute PQ luminance.
    // Only output quantization and the selected signal range change here.
    bool ok = pl_render_image(r->renderer, &source, &target, &params);
    struct pl_render_errors errors = pl_renderer_get_errors(r->renderer);
    r->ready = ok && !errors.errors && !errors.num_disabled_hooks;
    return r->ready;
}

const struct dvbridge_candidate *dvbridge_render_candidate(const struct dvbridge_renderer *r)
{
    return r && r->ready ? r->pending : NULL;
}

bool dvbridge_render_commit(struct dvbridge_renderer *r)
{
    if (!r || !r->ready || r->policy_ready || r->dv.active)
        return false;
    bool ok = !r->pending || dvbridge_commit(r->context, r->pending);
    if (ok) {
        r->ready = r->direct_output = false;
        r->sdr_l1_committed=(struct cb1_sdr_l1_history){0};
    }
    return ok;
}

void dvbridge_render_policy_cancel(struct dvbridge_renderer *r)
{
    if (!r) return;
    clear_reference_cache(r);
    if (r->dv.active) dvbridge_render_dv_policy_cancel(r);
    r->policy_ready = r->ready = r->direct_output = false;
    memset(&r->policy_pending, 0, sizeof(r->policy_pending));
}

static bool expert_curve_valid(const struct dvbridge_policy *policy,
    const struct dvbridge_identity *identity, const struct dvbridge_curve_config *curve)
{
    return processing_supported(curve) && (!dvbridge_curve_active(curve) ||
        (policy && identity && policy->mode==DVBRIDGE_MODE_HDR10_EXPERT &&
         curve->source_hdr && curve->output_hdr10 && curve->revision==identity->revision &&
         curve->target_nits==(float)policy->tv.peak_nits && dvbridge_curve_controls_validate(curve) &&
         quick_matches_display(curve,policy)));
}

bool dvbridge_render_hdr10_policy_rgb_curve(struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy, const struct dvbridge_identity *identity,
    const struct pl_frame *source, const void *metadata, size_t bytes,
    double pts, double el_pts, struct dvbridge_geometry geometry,
    const struct dvbridge_curve_config *config)
{
    dvbridge_render_policy_cancel(r);
    if (!expert_curve_valid(policy,identity,config) || !r || !identity || !policy || policy->mode==DVBRIDGE_MODE_ENHANCED_DV || identity->revision != policy->revision ||
        !isfinite(pts) || !isfinite(el_pts) || !source || source->num_overlays ||
        (source->enhancement_layer && source->enhancement_layer->num_overlays) ||
        !pl_find_fmt(r->gpu, PL_FMT_UNORM, 4, 16, 16, PL_FMT_CAP_LINEAR) ||
        !pl_find_fmt(r->gpu, PL_FMT_FLOAT, 1, 32, 32, PL_FMT_CAP_SAMPLEABLE|PL_FMT_CAP_LINEAR))
        return false;
    const struct pl_cb1_luminance_curve curve = dvbridge_curve_active(config) ? luminance_curve(config,1) :
        (struct pl_cb1_luminance_curve){0};
    if (!render(r, source, metadata, bytes, pts, el_pts, geometry, NULL, false, NULL, policy, NULL,false,NULL,false,NULL,false,NULL,local_curve_active(&curve) ? &curve : NULL))
        return false;
    r->policy_pending.identity = *identity;
    return true;
}

enum cb1_ai_status dvbridge_prepare_sdr_expansion_curve(struct dvbridge_renderer *r,
    const struct dvbridge_identity *id, const struct pl_frame *source, double pts,
    bool dv, struct pl_frame *pq, struct cb1_ai_result *description,
    const struct dvbridge_curve_config *profile)
{
    if (!r) return CB1_AI_INVALID;
    r->studio_peak_expansion=r->studio_peak!=NULL;
    enum cb1_ai_status status=cb1_sdr_expansion_prepare_peak(&r->sdr_expansion,r->gpu,r->renderer,id,
        source,pts,dv,pq,description,profile,r->studio_peak,&r->studio_expansion_sampled);
    if(status==CB1_AI_INCOMPATIBLE && retire_failed_studio_peak(r))
        status=cb1_sdr_expansion_prepare_curve(&r->sdr_expansion,r->gpu,r->renderer,id,
            source,pts,dv,pq,description,profile);
    return status;
}

void dvbridge_renderer_set_sdr_source_epoch(struct dvbridge_renderer *r,uint64_t epoch)
{
    if (!r || r->sdr_source_epoch==epoch) return;
    r->sdr_source_epoch=epoch;
    r->sdr_l1_committed=(struct cb1_sdr_l1_history){0};
}

enum cb1_ai_status dvbridge_prepare_sdr_expansion(struct dvbridge_renderer *r,
    const struct dvbridge_identity *id, const struct pl_frame *source, double pts,
    bool dv, struct pl_frame *pq, struct cb1_ai_result *description)
{
    return dvbridge_prepare_sdr_expansion_curve(r,id,source,pts,dv,pq,description,NULL);
}

static void expanded_hdr10_output(struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy, const struct dvbridge_identity *id,
    struct dvbridge_geometry geometry, struct pl_color_space color)
{
    r->reconstructed_color=color;
    r->policy_pending=(struct dvbridge_hdr10_policy_output){
        .identity=*id, .policy=*policy, .geometry=geometry, .nominal_target=color,
        .container=color, .hdr10={.max_luminance=(uint16_t)color.hdr.max_luma},
    };
    r->packed=false;
    r->ready=r->policy_ready=true;
}

bool dvbridge_render_expanded_hdr10(struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy, const struct dvbridge_identity *id,
    struct dvbridge_geometry geometry)
{
    if (!r) return false;
    dvbridge_render_policy_cancel(r);
    const struct pl_frame *image = cb1_sdr_expansion_hdr10(r->sdr_expansion, id);
    if (!image || !policy || policy->mode != DVBRIDGE_MODE_HDR10_BASIC ||
        policy->revision != id->revision || r->dv.active ||
        dvbridge_policy_validate(policy) != DVBRIDGE_POLICY_VALID ||
        geometry.source_width != image->crop.x1 || geometry.source_height != image->crop.y1 ||
        !configure_target(r, geometry) || !ensure_rgb(r) ||
        !ai_render_pixels(r, image, geometry, NULL, false, NULL, NULL)) return false;
    expanded_hdr10_output(r,policy,id,geometry,image->color);
    return true;
}

bool dvbridge_render_sdr_hdr10_curve(struct dvbridge_renderer *r, const struct dvbridge_policy *policy,
    const struct dvbridge_identity *id, const struct pl_frame *source, double pts,
    struct dvbridge_geometry geometry, const struct dvbridge_curve_config *profile)
{
    if (!r) return false;
    dvbridge_render_policy_cancel(r);
    if (!id || !id->stream || !id->picture || !id->revision || !isfinite(pts) ||
        (profile && profile->revision!=id->revision) ||
        !policy || policy->mode!=DVBRIDGE_MODE_HDR10_BASIC || policy->revision!=id->revision ||
        dvbridge_policy_validate(policy)!=DVBRIDGE_POLICY_VALID || r->dv.active ||
        !source || source->crop.x1!=geometry.source_width || source->crop.y1!=geometry.source_height ||
        !configure_target(r,geometry)) return false;

    struct pl_frame pq;
    if (!r->target_identity || geometry.x || geometry.y ||
        geometry.width!=r->target_width || geometry.height!=r->target_height)
        return dvbridge_prepare_sdr_expansion_curve(r,id,source,pts,false,&pq,NULL,profile)==CB1_AI_READY &&
               dvbridge_render_expanded_hdr10(r,policy,id,geometry);

    if (!ensure_rgb(r) || !p5_preserve_backing(r)) return false;
    r->studio_peak_expansion=r->studio_peak!=NULL;
    bool ok=cb1_sdr_expansion_hdr10_into_peak(&r->sdr_expansion,r->gpu,r->renderer,source,r->rgb,&pq,
        profile,r->studio_peak);
    if(!ok && retire_failed_studio_peak(r))
        ok=cb1_sdr_expansion_hdr10_into_curve(&r->sdr_expansion,r->gpu,r->renderer,source,r->rgb,&pq,profile);
    if(!ok)return false;
    expanded_hdr10_output(r,policy,id,geometry,pq.color);
    return true;
}

bool dvbridge_render_sdr_hdr10(struct dvbridge_renderer *r, const struct dvbridge_policy *policy,
    const struct dvbridge_identity *id, const struct pl_frame *source, double pts,
    struct dvbridge_geometry geometry)
{
    return dvbridge_render_sdr_hdr10_curve(r,policy,id,source,pts,geometry,NULL);
}

bool dvbridge_render_hdr10_policy_rgb(struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy, const struct dvbridge_identity *identity,
    const struct pl_frame *source, const void *metadata, size_t bytes,
    double pts, double el_pts, struct dvbridge_geometry geometry)
{
    return dvbridge_render_hdr10_policy_rgb_curve(r,policy,identity,source,metadata,bytes,pts,el_pts,geometry,NULL);
}

static bool direct_target_valid_min(const struct dvbridge_renderer *r,pl_tex target,unsigned bits,unsigned minimum)
{
    if(!r || !target || bits<minimum || bits>16 || target==r->rgb ||
       target->params.w<=0 || target->params.h<=0 || !target->params.renderable ||
       !target->params.format || target->params.format->num_components<3)return false;
    pl_fmt fmt=target->params.format;
    /* Binary16 round-trips every normalized HDR10 code, but not 12-bit codes. */
    const int float_depth = minimum == 10 && bits == 10 ? 16 : 32;
    for(int c=0;c<3;c++)
        if(!((fmt->type==PL_FMT_UNORM && fmt->component_depth[c]>=(int)bits) ||
             (fmt->type==PL_FMT_FLOAT && fmt->component_depth[c]>=float_depth)))return false;
    return true;
}

static bool direct_target_valid(struct dvbridge_renderer *r,pl_tex target,unsigned bits)
{
    return direct_target_valid_min(r,target,bits,10);
}

static bool direct_geometry_valid(struct dvbridge_geometry geometry)
{
    int width,height;float dest[4];
    return dvbridge_geometry_raster(geometry,&width,&height) &&
        dvbridge_geometry_destination(geometry,dest) && !dest[0] && !dest[1] &&
        dest[2]==width && dest[3]==height;
}

static void direct_target_init(struct direct_output *direct,pl_tex target,bool flip,
                               bool limited,unsigned bits,bool custom_quantize)
{
    *direct=(struct direct_output){.texture=target,.flip=flip,.custom_quantize=custom_quantize,
        .limited=limited,.bits=bits,
        .quantize={.span=limited?219u*(1u<<(bits-8)):(1u<<bits)-1,
            .offset=limited?16u*(1u<<(bits-8)):0,.maximum=(1u<<bits)-1}};
    direct->hook=(struct pl_hook){.stages=PL_HOOK_OUTPUT,.input=PL_HOOK_SIG_COLOR,
        .priv=&direct->quantize,.hook=reference_quantize,.signature=0x4342315245530001ULL};
}

bool dvbridge_render_hdr10_direct_curve(struct dvbridge_renderer *r,
    const struct dvbridge_hdr10_session *session,const struct pl_frame *source,
    const void *metadata,size_t bytes,double pts,double el_pts,
    struct dvbridge_geometry geometry,pl_tex target,bool flip,bool limited,unsigned bits,
    const struct dvbridge_curve_config *config)
{
    dvbridge_render_policy_cancel(r);
    if(!r || !session || !basic_curve_valid(session,config) || !isfinite(pts) || !source ||
       (source->enhancement_layer && !isfinite(el_pts)) ||
       source->num_overlays || (source->enhancement_layer && source->enhancement_layer->num_overlays) ||
       !direct_geometry_valid(geometry) || !direct_target_valid(r,target,bits))return false;
    struct direct_output direct;
    direct_target_init(&direct,target,flip,limited,bits,false);
    const struct pl_cb1_luminance_curve points = dvbridge_curve_active(config) ? luminance_curve(config,1) :
        (struct pl_cb1_luminance_curve){0};
    return render(r,source,metadata,bytes,pts,el_pts,geometry,NULL,false,session,NULL,NULL,false,&direct,false,NULL,false,NULL,local_curve_active(&points) ? &points : NULL);
}

bool dvbridge_render_hdr10_direct(struct dvbridge_renderer *r,
    const struct dvbridge_hdr10_session *session,const struct pl_frame *source,
    const void *metadata,size_t bytes,double pts,double el_pts,
    struct dvbridge_geometry geometry,pl_tex target,bool flip,bool limited,unsigned bits)
{
    return dvbridge_render_hdr10_direct_curve(r,session,source,metadata,bytes,pts,el_pts,
        geometry,target,flip,limited,bits,NULL);
}

static bool hdr10_grid_matches(const struct dvbridge_policy *policy, unsigned bits, bool limited)
{
    return !policy->expert_output_bits ||
           (policy->expert_output_bits == bits && policy->expert_output_limited == limited);
}

bool dvbridge_render_hdr10_policy_direct_curve(struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy,const struct dvbridge_identity *identity,
    const struct pl_frame *source,const void *metadata,size_t bytes,double pts,double el_pts,
    struct dvbridge_geometry geometry,pl_tex target,bool flip,bool limited,unsigned bits,
    const struct dvbridge_curve_config *config)
{
    dvbridge_render_policy_cancel(r);
    if (!expert_curve_valid(policy,identity,config)) return false;
    if(policy && policy->mode==DVBRIDGE_MODE_SDR)
        return render_sdr_direct(r,policy,identity,source,metadata,bytes,pts,el_pts,
            geometry,target,flip,limited,bits,NULL);
    if(!r || !identity || !policy ||
       policy->mode!=DVBRIDGE_MODE_HDR10_EXPERT ||
       identity->revision!=policy->revision || !isfinite(pts) || !source ||
       (source->enhancement_layer && !isfinite(el_pts)) ||
       source->num_overlays || (source->enhancement_layer && source->enhancement_layer->num_overlays) ||
       !pl_find_fmt(r->gpu,PL_FMT_UNORM,4,16,16,PL_FMT_CAP_LINEAR) ||
       !pl_find_fmt(r->gpu,PL_FMT_FLOAT,1,32,32,PL_FMT_CAP_SAMPLEABLE|PL_FMT_CAP_LINEAR) ||
       !direct_geometry_valid(geometry) || !direct_target_valid(r,target,bits))return false;
    struct direct_output direct;
    direct_target_init(&direct,target,flip,limited,bits,true);
    if (!hdr10_grid_matches(policy, bits, limited)) return false;
    struct dvbridge_policy target_policy=*policy;
    target_policy.expert_output_bits=bits;target_policy.expert_output_limited=limited;
    const struct pl_cb1_luminance_curve curve = dvbridge_curve_active(config) ? luminance_curve(config,1) :
        (struct pl_cb1_luminance_curve){0};
    if(!render(r,source,metadata,bytes,pts,el_pts,geometry,NULL,false,NULL,&target_policy,NULL,false,&direct,false,NULL,false,NULL,local_curve_active(&curve) ? &curve : NULL))return false;
    r->policy_pending.identity=*identity;
    r->policy_pending.resolved=true;
    r->policy_pending.final_target=target;
    return true;
}

bool dvbridge_render_hdr10_policy_direct(struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy,const struct dvbridge_identity *identity,
    const struct pl_frame *source,const void *metadata,size_t bytes,double pts,double el_pts,
    struct dvbridge_geometry geometry,pl_tex target,bool flip,bool limited,unsigned bits)
{
    return dvbridge_render_hdr10_policy_direct_curve(r,policy,identity,source,metadata,bytes,
        pts,el_pts,geometry,target,flip,limited,bits,NULL);
}

const struct dvbridge_hdr10_policy_output *dvbridge_render_policy_output(const struct dvbridge_renderer *r)
{
    return r && r->policy_ready && r->ready ? &r->policy_pending : NULL;
}

static struct pl_hook_res reference_quantize(void *priv, const struct pl_hook_params *p)
{
    struct reference_resolve *q = priv;
    q->called = true;
    q->output_shader = p->sh;
    struct pl_shader_var vars[] = {
        {.var=pl_var_float("reference_span"),.data=&q->span,.dynamic=true},
        {.var=pl_var_float("reference_offset"),.data=&q->offset,.dynamic=true},
        {.var=pl_var_float("reference_maximum"),.data=&q->maximum,.dynamic=true}};
    struct pl_custom_shader shader = {.input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
        .variables=vars,.num_variables=3,.description="Expert range and integer quantization only",
        .body="color.rgb=floor(reference_offset+reference_span*clamp(color.rgb,0.0,1.0)+0.5)/reference_maximum;\n"};
    q->failed = p->stage != PL_HOOK_OUTPUT || !pl_shader_custom(p->sh,&shader);
    return (struct pl_hook_res){.failed=q->failed,.output=PL_HOOK_SIG_NONE};
}

bool dvbridge_render_hdr10_policy_resolve(struct dvbridge_renderer *r, pl_tex output,
                                         bool flip, bool limited, unsigned bits)
{
    if (r && r->direct_output) return false;
    if (!r || !r->policy_ready || !r->ready || !direct_target_valid(r,output,bits) ||
        !hdr10_grid_matches(&r->policy_pending.policy, bits, limited) ||
        !r->rgb || output->params.w!=r->rgb->params.w || output->params.h!=r->rgb->params.h) {
        dvbridge_render_policy_cancel(r); return false;
    }
    struct pl_frame source = {.num_planes=1,
        .planes={{.texture=r->rgb,.components=4,.component_mapping={0,1,2,3}}},
        .repr=pl_color_repr_rgb,.color=r->reconstructed_color};
    struct pl_frame target = source; target.planes[0].texture=output; target.planes[0].flipped=flip;
    struct pl_render_params params = pl_render_default_params;
    params.min_fbo_precision=32; params.peak_detect_params=NULL; params.frame_mixer=NULL;
    params.dither_params=NULL; params.skip_caching_single_frame=true;
    params.cb1_nearest_identity=true;
    struct reference_resolve q = {.span=limited?219u*(1u<<(bits-8)):(1u<<bits)-1,
        .offset=limited?16u*(1u<<(bits-8)):0,.maximum=(1u<<bits)-1};
    const struct pl_hook hook={.stages=PL_HOOK_OUTPUT,.input=PL_HOOK_SIG_COLOR,
        .priv=&q,.hook=reference_quantize,.signature=0x4342315245530001ULL};
    const struct pl_hook *hooks[]={&hook}; params.hooks=hooks; params.num_hooks=1;
    bool ok=pl_render_image(r->renderer,&source,&target,&params);
    struct pl_render_errors errors=pl_renderer_get_errors(r->renderer);
    if (!ok || !q.called || q.failed || errors.errors || errors.num_disabled_hooks) {
        dvbridge_render_policy_cancel(r); return false;
    }
    r->policy_pending.resolved=true; r->policy_pending.final_target=output;
    return true;
}

bool dvbridge_render_hdr10_policy_pack422(struct dvbridge_renderer *r, pl_tex carrier)
{
    return dvbridge_render_hdr10_policy_pack422_depth(r, carrier, 12);
}

bool dvbridge_render_hdr10_policy_pack422_depth(struct dvbridge_renderer *r,
    pl_tex carrier, unsigned bits)
{
    // The film ceiling must be evaluated on the same limited grid as the carrier.
    if ((bits != 10 && bits != 12) || !r || !r->policy_ready || !r->ready || r->direct_output ||
        r->policy_pending.policy.mode != DVBRIDGE_MODE_HDR10_EXPERT ||
        !hdr10_grid_matches(&r->policy_pending.policy, bits, true) ||
        r->reconstructed_color.primaries != PL_COLOR_PRIM_BT_2020 ||
        r->reconstructed_color.transfer != PL_COLOR_TRC_PQ ||
        !pack_hdmi_422(r, NULL, r->rgb, carrier, bits, true))
        return false;
    r->policy_pending.resolved = true;
    r->policy_pending.final_target = carrier;
    return true;
}

bool dvbridge_render_policy_commit(struct dvbridge_renderer *r,
    const struct dvbridge_identity *identity, pl_tex target)
{
    if (!r || !r->policy_ready || !r->ready || !r->policy_pending.resolved ||
        !target || target != r->policy_pending.final_target ||
        !dvbridge_identity_equal(identity,&r->policy_pending.identity)) return false;
    r->policy_committed=r->policy_pending; r->policy_has_committed=true;
    r->sdr_l1_committed=(struct cb1_sdr_l1_history){0};
    dvbridge_render_policy_cancel(r);
    return true;
}

bool dvbridge_render_policy_committed(const struct dvbridge_renderer *r,
                                      struct dvbridge_hdr10_policy_output *snapshot)
{
    if (!r || !snapshot || !r->policy_has_committed) return false;
    *snapshot=r->policy_committed; return true;
}

static struct pl_color_space sdr_container(const struct dvbridge_sdr_profile *profile,
                                           double peak,double gamma,double black)
{
    const enum pl_color_primaries primaries = profile->gamut==DVBRIDGE_GAMUT_BT2020 ?
        PL_COLOR_PRIM_BT_2020 : PL_COLOR_PRIM_BT_709;
    return (struct pl_color_space){.primaries=primaries,
        .transfer=gamma==2.2?PL_COLOR_TRC_GAMMA22:PL_COLOR_TRC_GAMMA24,
        .hdr={.min_luma=fmax(black,PL_COLOR_HDR_BLACK),.max_luma=peak}};
}

static void sdr_final_params(struct pl_render_params *params, struct pl_frame *image)
{
    // A mastering display minimum is not a cutoff for source PQ samples.
    // Keep the display floor on the destination and preserve all source codes.
    if (image && image->color.transfer == PL_COLOR_TRC_PQ)
        image->color.hdr.min_luma = PL_COLOR_HDR_BLACK;
    params->min_fbo_precision=32;params->peak_detect_params=NULL;params->frame_mixer=NULL;
    params->dither_params=&pl_dither_default_params;params->skip_caching_single_frame=true;
    params->cb1_stable_pq=false;
}

static bool raw_sdr_source_valid(const struct pl_frame *source)
{
    if(!source || source->enhancement_layer || source->repr.dovi || source->profile.len ||
       source->icc || source->lut || source->color.primaries!=PL_COLOR_PRIM_BT_2020 ||
       source->num_planes<1 || source->num_planes>4)return false;
    for(int i=0;i<source->num_planes;i++)if(!source->planes[i].texture)return false;
    if(source->color.transfer==PL_COLOR_TRC_HLG)
        return source->repr.sys==PL_COLOR_SYSTEM_BT_2020_NC || source->repr.sys==PL_COLOR_SYSTEM_RGB;
    if(source->color.transfer!=PL_COLOR_TRC_PQ)return false;
    const struct pl_hdr_metadata *hdr=&source->color.hdr;
    const float luminance[]={hdr->min_luma,hdr->max_luma,hdr->max_cll,hdr->max_fall,
        hdr->scene_max[0],hdr->scene_max[1],hdr->scene_max[2],hdr->scene_avg};
    for(unsigned i=0;i<sizeof(luminance)/sizeof(*luminance);i++)
        if(!isfinite(luminance[i]) || luminance[i]<0 || luminance[i]>10000)return false;
    if((hdr->max_luma && hdr->min_luma>hdr->max_luma) ||
       !isfinite(hdr->max_pq_y) || !isfinite(hdr->avg_pq_y) || hdr->max_pq_y<0 ||
       hdr->max_pq_y>1 || hdr->avg_pq_y<0 || hdr->avg_pq_y>hdr->max_pq_y)return false;
    return true;
}

/* Match fix_frame's absent-A inference only after validating the actual native
 * plane structure. An arbitrary UNKNOWN declaration with A is not opaque. */
static bool effective_no_alpha(const struct pl_frame *source)
{
    if(!source || source->num_planes<1 || source->num_planes>4 ||
       (source->repr.alpha!=PL_ALPHA_NONE && source->repr.alpha!=PL_ALPHA_UNKNOWN))return false;
    unsigned channels=0;
    for(int p=0;p<source->num_planes;p++){
        const struct pl_plane *plane=&source->planes[p];
        if(!plane->texture || !plane->texture->params.format || plane->components<1 ||
           plane->components>4 || plane->components>plane->texture->params.format->num_components)return false;
        for(int c=0;c<plane->components;c++){
            int channel=plane->component_mapping[c];
            if(channel<0 || channel>PL_CHANNEL_A)return false;
            if(source->repr.alpha==PL_ALPHA_UNKNOWN &&
               (channel==PL_CHANNEL_A || (channels&(1u<<channel))))return false;
            channels|=1u<<channel;
        }
    }
    return source->repr.alpha==PL_ALPHA_NONE || channels==7;
}

static bool raw_sdr_placement_valid(struct dvbridge_geometry geometry)
{
    float dest[4];
    // The direct draw can fill bars around an unscaled picture. Scale and
    // fractional placement still belong to the staged renderer.
    return dvbridge_geometry_destination(geometry,dest) &&
        dest[0]==geometry.x && dest[1]==geometry.y &&
        dest[2]==geometry.x+geometry.source_width &&
        dest[3]==geometry.y+geometry.source_height;
}

bool dvbridge_render_sdr_policy_direct_eligible(const struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy,const struct dvbridge_identity *id,
    const struct pl_frame *source,const void *metadata,size_t bytes,double pts,double el_pts,
    struct dvbridge_geometry geometry,pl_tex target,unsigned bits)
{
    double peak,gamma,black;float crop[4];unsigned margins[4];
    int width,height;
    if(!r || !policy || policy->mode!=DVBRIDGE_MODE_SDR || !id ||
       id->revision!=policy->revision || dvbridge_policy_validate(policy)!=DVBRIDGE_POLICY_VALID ||
       !dvbridge_sdr_target(&policy->sdr,&peak,&gamma,&black) || !effective_no_alpha(source) ||
       source->rotation || source->num_overlays || source->profile.len || source->icc || source->lut ||
       !isfinite(pts) || !isfinite(el_pts) ||
       ((metadata || bytes) ? !direct_geometry_valid(geometry) : !raw_sdr_placement_valid(geometry)) ||
       geometry.source_width!=geometry.width || geometry.source_height!=geometry.height ||
       !dvbridge_geometry_source(geometry,crop) || crop[0] || crop[1] ||
       crop[2]!=geometry.source_width || crop[3]!=geometry.source_height ||
       source->crop.x0 || source->crop.y0 || source->crop.x1!=geometry.source_width ||
       source->crop.y1!=geometry.source_height || !direct_target_valid_min(r,target,bits,8) ||
       !dvbridge_geometry_raster(geometry,&width,&height) ||
       target->params.w!=width || target->params.h!=height ||
       (!target->params.blit_dst && !direct_geometry_valid(geometry)))return false;
    const struct pl_frame *el=source->enhancement_layer;
    if(el && (pts!=el_pts || el->rotation || el->num_overlays || el->enhancement_layer ||
        el->profile.len || el->icc || el->lut || !effective_no_alpha(el)))return false;
    for(int i=0;i<source->num_planes;i++)if(source->planes[i].texture==target)return false;
    if(el)for(int i=0;i<el->num_planes;i++)if(el->planes[i].texture==target)return false;
    if(!metadata && !bytes)
        // HLG first resolves to the reference PQ domain before SDR mapping.
        return source->color.transfer==PL_COLOR_TRC_PQ &&
            source->repr.sys==PL_COLOR_SYSTEM_BT_2020_NC && raw_sdr_source_valid(source);
    struct dvbridge_color mapped;
    return metadata && bytes && dvbridge_frame_area(margins,metadata,bytes,geometry) &&
        !margins[0] && !margins[1] && !margins[2] && !margins[3] &&
        dvbridge_map_color(&mapped,metadata,bytes,el!=NULL);
}

bool dvbridge_render_sdr_policy_rgb(struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy,const struct dvbridge_identity *id,
    const struct pl_frame *source,const void *metadata,size_t bytes,
    double pts,double el_pts,struct dvbridge_geometry geometry)
{
    dvbridge_render_policy_cancel(r);
    if(r && r->dv.active)return false; /* Poll the existing retirement owner before reuse. */
    if(r){r->l2_trims_disabled=false;dvbridge_renderer_set_cmv40(r,NULL);r->cmv40_status=CB1_CMV40_OFF;}
    double peak,gamma,black;
    if(!r || !policy || policy->mode!=DVBRIDGE_MODE_SDR || !id ||
       id->revision!=policy->revision || dvbridge_policy_validate(policy)!=DVBRIDGE_POLICY_VALID ||
       !dvbridge_sdr_target(&policy->sdr,&peak,&gamma,&black) || !source ||
       source->num_overlays || source->rotation || !isfinite(pts) || !isfinite(el_pts) ||
       (source->enhancement_layer && (pts!=el_pts || source->enhancement_layer->num_overlays)))return false;
    bool fel=false;
    float picture[4];
    if (!dvbridge_geometry_destination(geometry,picture)) return false;
    if(metadata || bytes){
        struct dvbridge_color mapped;
        if(!metadata || !bytes || !dvbridge_map_color(&mapped,metadata,bytes,
            source->enhancement_layer && pts==el_pts))return false;
        unsigned margins[4];
        int width,height;
        if(!dvbridge_geometry_raster(geometry,&width,&height) ||
           !dvbridge_frame_area(margins,metadata,bytes,geometry))return false;
        picture[0]=margins[0];picture[1]=margins[2];
        picture[2]=width-margins[1];picture[3]=height-margins[3];
        fel=source->enhancement_layer && mapped.dovi.nlq_active;
        r->sdr_reconstruction=true;
        bool ok=dvbridge_render_rgb(r,source,metadata,bytes,pts,el_pts,geometry);
        r->sdr_reconstruction=false;
        if(!ok)return false;
    }else{
        if(!raw_sdr_source_valid(source) || !configure_target(r,geometry) || !ensure_rgb(r))return false;
        r->sdr_reconstruction=true;
        const bool ok=ai_render_pixels(r,source,geometry,NULL,false,NULL,NULL);
        r->sdr_reconstruction=false;
        if(!ok)return false;
    }
    struct pl_color_space target=sdr_container(&policy->sdr,peak,gamma,black);
    r->policy_pending=(struct dvbridge_hdr10_policy_output){.identity=*id,.policy=*policy,
        .nominal_target=target,.container=target,.geometry=geometry,.fel_reconstructed=fel};
    r->sdr_picture=(pl_rect2df){picture[0],picture[1],picture[2],picture[3]};
    r->sdr_mastering_peak=dynamic_mastering_peak(source,metadata,bytes);
    r->policy_ready=r->ready=true;return true;
}

static struct pl_hook_res sdr_gamma(void *priv,const struct pl_hook_params *p)
{
    const struct pl_shader_var var={.var=pl_var_vec3("sdr_gamma_range"),.data=priv,.dynamic=true};
    bool ok=pl_shader_custom(p->sh,&(struct pl_custom_shader){.input=PL_SHADER_SIG_COLOR,
        .output=PL_SHADER_SIG_COLOR,.variables=&var,.num_variables=1,
        .body="color.rgb=sdr_gamma_range.y+sdr_gamma_range.z*pow(max((color.rgb-sdr_gamma_range.y)/sdr_gamma_range.z,vec3(0)),vec3(sdr_gamma_range.x));"});
    return (struct pl_hook_res){.failed=!ok,.output=PL_HOOK_SIG_NONE};
}

static bool curve_source_valid(const struct pl_frame *source, bool hdr)
{
    if (!effective_no_alpha(source) || source->enhancement_layer || source->repr.dovi ||
        source->rotation || source->num_overlays || source->profile.len || source->icc || source->lut ||
        (source->repr.levels != PL_COLOR_LEVELS_FULL && source->repr.levels != PL_COLOR_LEVELS_LIMITED))
        return false;
    if (hdr)
        return raw_sdr_source_valid(source) &&
               (source->repr.sys == PL_COLOR_SYSTEM_BT_2020_NC || source->repr.sys == PL_COLOR_SYSTEM_RGB);
    return source->color.transfer >= PL_COLOR_TRC_BT_1886 && source->color.transfer <= PL_COLOR_TRC_GAMMA28 &&
           source->color.transfer != PL_COLOR_TRC_LINEAR &&
           source->color.primaries > PL_COLOR_PRIM_UNKNOWN && source->color.primaries < PL_COLOR_PRIM_COUNT &&
           (source->repr.sys == PL_COLOR_SYSTEM_BT_601 || source->repr.sys == PL_COLOR_SYSTEM_BT_709 ||
            source->repr.sys == PL_COLOR_SYSTEM_BT_2020_NC || source->repr.sys == PL_COLOR_SYSTEM_RGB);
}

static struct pl_cb1_luminance_curve luminance_curve(const struct dvbridge_curve_config *c,
                                                    float source_scale)
{
    struct pl_cb1_luminance_curve curve = {
        .revision=c->dynamic_revision && pl_cb1_dynamic_mapping(c->hdr_mapping.mode) ?
            c->dynamic_revision : c->revision,.count=c->num_points,
        .processing=pl_cb1_processing_active(&c->processing) ? &c->processing : NULL,
        .compressor=c->compressor,.hdr_mapping=c->hdr_mapping};
    for (unsigned i = 0; i < c->num_points; i++) {
        curve.source[i] = c->points[i].source_nits * source_scale;
        curve.output[i] = fmaxf(c->points[i].output_nits, c->black_nits);
    }
    return curve;
}

float dvbridge_sample_conversion(float source_nits, float source_peak,
                                 float output_peak, float output_black,
                                 float sdr_white, bool source_hdr)
{
    const float scale = source_hdr ? 1 : sdr_white / 100;
    const struct pl_color_map_params *map = pl_render_default_params.color_map_params;
    if (!map)
        map = &pl_color_map_default_params;
    struct pl_tone_map_params params = {
        .function=map->tone_mapping_function,.constants=map->tone_constants,
        .input_scaling=PL_HDR_PQ,.output_scaling=PL_HDR_PQ,
        .input_max=pl_hdr_rescale(PL_HDR_NITS,PL_HDR_PQ,source_peak * scale),
        .output_min=pl_hdr_rescale(PL_HDR_NITS,PL_HDR_PQ,output_black),
        .output_max=pl_hdr_rescale(PL_HDR_NITS,PL_HDR_PQ,output_peak),
    };
    pl_tone_map_params_infer(&params);
    params.input_max = fmaxf(params.input_max,params.output_max);
    const float x = pl_hdr_rescale(PL_HDR_NITS,PL_HDR_PQ,source_nits * scale);
    const float mapped = pl_tone_map_sample(fminf(x, params.input_max), &params);
    return fminf(output_peak, pl_hdr_rescale(PL_HDR_PQ,PL_HDR_NITS,mapped));
}

float dvbridge_sample_luminance_curve(const struct dvbridge_curve_config *c,
                                     float source_nits,bool adjusted)
{
    if (!dvbridge_curve_validate(c) || !isfinite(source_nits)) return NAN;
    const float white = c->output_hdr10 ? c->sdr_white_nits : c->target_nits;
    const float scale = c->source_hdr ? 1 : white / 100;
    const float source_peak = c->source_hdr ? 10000 : white;
    const struct pl_color_map_params *map = &pl_color_map_default_params;
    struct pl_tone_map_params reference = {
        .function=map->tone_mapping_function,.constants=map->tone_constants,
        .input_scaling=PL_HDR_PQ,.output_scaling=PL_HDR_PQ,
        .input_max=pl_hdr_rescale(PL_HDR_NITS,PL_HDR_PQ,source_peak),
        .output_min=pl_hdr_rescale(PL_HDR_NITS,PL_HDR_PQ,c->black_nits),
        .output_max=pl_hdr_rescale(PL_HDR_NITS,PL_HDR_PQ,c->target_nits),
    };
    pl_tone_map_params_infer(&reference);
    reference.input_max = fmaxf(reference.input_max,reference.output_max);
    float x=pl_hdr_rescale(PL_HDR_NITS,PL_HDR_PQ,fmaxf(0,source_nits)*scale);
    const float baseline=pl_tone_map_sample(fminf(x,reference.input_max),&reference);
    if (!adjusted || !c->num_points) {
        const float nits=pl_hdr_rescale(PL_HDR_PQ,PL_HDR_NITS,baseline);
        // The inverse PQ conversion can round slightly above the configured peak.
        return isfinite(nits) ? fminf(nits,c->target_nits) : nits;
    }

    const struct pl_cb1_luminance_curve curve = luminance_curve(c,scale);
    float previous=pl_hdr_rescale(PL_HDR_PQ,PL_HDR_NITS,reference.output_min);
    for (unsigned i=1;i<curve.count;i++) {
        x=pl_hdr_rescale(PL_HDR_NITS,PL_HDR_PQ,curve.source[i]);
        const float knot=pl_hdr_rescale(PL_HDR_PQ,PL_HDR_NITS,
            pl_tone_map_sample(fminf(x,reference.input_max),&reference));
        const float y=pl_hdr_rescale(PL_HDR_PQ,PL_HDR_NITS,baseline);
        if (y <= knot && knot > previous) {
            const float t=fmaxf(0,(y-previous)/(knot-previous));
            return curve.output[i-1]+t*(curve.output[i]-curve.output[i-1]);
        }
        if (knot <= previous && curve.output[i] != curve.output[i-1])
            return NAN;
        previous=knot;
    }
    return curve.output[curve.count-1];
}

static bool render_luminance_circuit(struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy, const struct dvbridge_curve_config *c,
    const struct dvbridge_identity *id, const struct pl_frame *source, double pts,
    struct dvbridge_geometry geometry, pl_tex output, bool flip, bool limited, unsigned bits,
    unsigned packed_bits)
{
    if (!r || r->dv.active)
        return false;
    dvbridge_render_policy_cancel(r);
    // Packed 4:2:2 is quantized once, by pack_hdmi_422 after GUI composition.
    // Its XRGB8888 carrier must never serve as the RGB rendering target.
    if (packed_bits) {
        if (!configure_target(r,geometry) || (r->target_width & 1) || !ensure_rgb(r))
            return false;
        output = r->rgb;
    }
    int width, height;
    float crop[4], dest[4];
    if (!raw_processing_supported(c,source) || !dvbridge_curve_controls_validate(c) || !id || id->revision != c->revision ||
        !curve_source_valid(source, c->source_hdr) ||
        (!packed_bits && !direct_target_valid_min(r, output, bits, c->output_hdr10 ? 10 : 8)) ||
        !dvbridge_geometry_source(geometry, crop) || !dvbridge_geometry_destination(geometry, dest) ||
        !dvbridge_geometry_raster(geometry, &width, &height) ||
        width != output->params.w || height != output->params.h ||
        geometry.source_width > source->planes[0].texture->params.w ||
        geometry.source_height > source->planes[0].texture->params.h)
        return false;
    for (int i = 0; i < source->num_planes; i++)
        if (source->planes[i].texture == output)
            return false;

    const float gamma = c->sdr_gamma ? c->sdr_gamma : 2.4f;
    struct pl_frame image = *source;
    image.crop = (pl_rect2df){crop[0], crop[1], crop[2], crop[3]};
    const float white = c->hdr_mapping.target_peak ? 100 :
        c->output_hdr10 ? c->sdr_white_nits : c->target_nits;
    if (!c->source_hdr) {
        // Source code white is display-referred. The authoring domain stays at
        // 100 cd/m2 independently of the chosen rendering white.
        image.color.hdr = (struct pl_hdr_metadata){.max_luma=white,.min_luma=PL_COLOR_HDR_BLACK};
    }
    const enum dvbridge_gamut gamut = c->gamut ? c->gamut : policy ?
        (c->output_hdr10 ? policy->tv.gamut : policy->sdr.gamut) : DVBRIDGE_GAMUT_UNSET;
    const enum pl_color_primaries map_primaries = gamut == DVBRIDGE_GAMUT_BT709 ? PL_COLOR_PRIM_BT_709 :
        gamut == DVBRIDGE_GAMUT_P3_D65 ? PL_COLOR_PRIM_DISPLAY_P3 :
        (gamut == DVBRIDGE_GAMUT_BT2020 || c->output_hdr10) ? PL_COLOR_PRIM_BT_2020 : PL_COLOR_PRIM_BT_709;
    struct pl_frame target = {
        .num_planes = 1,
        .planes = {{.texture=output,.flipped=flip,.components=output->params.format->num_components,
                    .component_mapping={0,1,2,3}}},
        .repr = pl_color_repr_rgb,
        .color = {
            .primaries = c->output_hdr10 ? PL_COLOR_PRIM_BT_2020 : map_primaries,
            .transfer = c->output_hdr10 ? PL_COLOR_TRC_PQ :
                        gamma == 2.2f ? PL_COLOR_TRC_GAMMA22 : PL_COLOR_TRC_GAMMA24,
            .hdr = {.min_luma=fmaxf(c->black_nits, PL_COLOR_HDR_BLACK),.max_luma=c->target_nits},
        },
        .crop = {dest[0], dest[1], dest[2], dest[3]},
    };
    target.color.hdr.prim = *pl_raw_primaries_get(map_primaries);
    target.repr.levels = limited ? PL_COLOR_LEVELS_LIMITED : PL_COLOR_LEVELS_FULL;
    target.repr.bits.sample_depth = target.repr.bits.color_depth = bits;
    struct pl_render_params params = pl_render_default_params;
    sdr_final_params(&params,c->output_hdr10 ? NULL : &image);
    params.cb1_nearest_identity = true;
    params.cb1_stable_pq = true;
    params.cb1_fast_chroma = true;

    if (source->color.transfer == PL_COLOR_TRC_HLG) {
        // Normalize once at the fixed HLG reference, independently of the
        // destination display. Reuse the renderer's source-size GPU surface.
        pl_fmt fmt = pl_find_fmt(r->gpu, PL_FMT_FLOAT, 4, 32, 32,
                                 PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE);
        if (!fmt || !pl_tex_recreate(r->gpu, &r->native_picture, pl_tex_params(
            .w=geometry.source_width, .h=geometry.source_height, .format=fmt,
            .sampleable=true, .renderable=true)))
            return false;
        struct pl_frame normalized = {
            .num_planes=1,.planes={{.texture=r->native_picture,.components=4,.component_mapping={0,1,2,3}}},
            .repr=pl_color_repr_rgb,.color=cb1_hlg_reference_color(PL_COLOR_TRC_PQ),
        };
        image.color = cb1_hlg_reference_color(PL_COLOR_TRC_HLG);
        image.crop = (pl_rect2df){0, 0, geometry.source_width, geometry.source_height};
        struct pl_render_params normalize = params;
        normalize.dither_params = NULL;
        if (!pl_render_image(r->renderer, &image, &normalized, &normalize))
            return false;
        image = normalized;
        image.crop = (pl_rect2df){crop[0], crop[1], crop[2], crop[3]};
    }
    struct pl_cb1_luminance_curve curve = luminance_curve(c, c->source_hdr ? 1 : white / 100);
    resolve_hdr_base(&curve,&image,NULL,0);
    resolve_dynamic_peak(r,&curve,&image,NULL,0,id->stream,pts);
    if (pl_cb1_processing_value(&c->processing,PL_CB1_TWEAK_MAPPING)) {
        curve.mastering_peak=source->color.hdr.max_luma;
        curve.reference_white_nits=c->sdr_white_nits;
    }
    float ratio[] = {2.4f/gamma, limited ? 16.f*(1u<<(bits-8))/((1u<<bits)-1) : 0,
        limited ? 219.f*(1u<<(bits-8))/((1u<<bits)-1) : 1};
    const struct pl_hook hook = {.stages=PL_HOOK_OUTPUT,.input=PL_HOOK_SIG_COLOR,
        .priv=ratio,.hook=sdr_gamma,.signature=0x4342315344520001ULL};
    const struct pl_hook *hooks[] = {&hook};
    if (!c->output_hdr10 && gamma != 2.2f && gamma != 2.4f) {
        params.hooks = hooks;
        params.num_hooks = 1;
    }
    // The renderer selects its existing scaled or direct GPU path. Both pass
    // the same video-only correction to its final colorspace stage.
    if (!render_video_retry(r,&image,&target,&params,local_curve_active(&curve) ? &curve : NULL,NULL))
        return false;
    struct pl_render_errors errors = pl_renderer_get_errors(r->renderer);
    if (errors.errors || errors.num_disabled_hooks)
        return false;

    r->policy_pending = (struct dvbridge_hdr10_policy_output) {
        .identity=*id,.policy=policy ? *policy : (struct dvbridge_policy){
            .mode=c->output_hdr10 ? DVBRIDGE_MODE_HDR10_EXPERT : DVBRIDGE_MODE_SDR},
        .nominal_target=target.color,.container=target.color,.geometry=geometry,
        .hdr10={.max_luminance=c->output_hdr10 ? (unsigned)ceilf(c->target_nits) : 0,
                .min_luminance=c->output_hdr10 ? (unsigned)lroundf(10000*c->black_nits) : 0},
        .resolved=!packed_bits,.final_target=packed_bits ? NULL : output,
    };
    r->policy_pending.policy.revision = c->revision;
    r->policy_pending.nominal_target.primaries = map_primaries;
    if (c->output_hdr10) {
        r->policy_pending.policy.tv = (struct dvbridge_tv_profile){.peak_nits=c->target_nits,
            .gamut=gamut ? gamut : DVBRIDGE_GAMUT_BT2020};
        r->policy_pending.policy.expert_black_nits = c->black_nits;
        r->policy_pending.policy.expert_output_bits = packed_bits ? packed_bits : bits;
        r->policy_pending.policy.expert_output_limited = packed_bits || limited;
    } else {
        r->policy_pending.policy.sdr = (struct dvbridge_sdr_profile){.preset=DVBRIDGE_SDR_CUSTOM,
            .peak_nits=c->target_nits,.gamma=gamma,.black_nits=c->black_nits,
            .gamut=gamut ? gamut : DVBRIDGE_GAMUT_BT709};
    }
    if (packed_bits) {
        r->reconstructed_color = target.color;
        r->packed = false;
    }
    r->policy_ready = r->ready = true;
    r->direct_output = !packed_bits;
    return true;
}

bool dvbridge_render_sdr_hdr10_422_prepare(struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy, const struct dvbridge_curve_config *c,
    const struct dvbridge_identity *id, const struct pl_frame *source, double pts,
    struct dvbridge_geometry geometry, unsigned bits)
{
    if (!policy || policy->mode != DVBRIDGE_MODE_HDR10_EXPERT || !c ||
        c->source_hdr || !c->output_hdr10 || (bits != 10 && bits != 12))
        return false;
    return render_luminance_circuit(r,policy,c,id,source,pts,geometry,NULL,false,false,16,bits);
}

bool dvbridge_render_curve(struct dvbridge_renderer *r, const struct dvbridge_curve_config *c,
    const struct dvbridge_identity *id, const struct pl_frame *source,
    struct dvbridge_geometry geometry, pl_tex output, bool flip, bool limited, unsigned bits)
{
    return render_luminance_circuit(r,NULL,c,id,source,id ? id->picture : 0,geometry,output,flip,limited,bits,0);
}

/* Private Phase A. Eligibility is decided before drawing; failure after the
 * draw starts remains a failed picture, never an implicit staged retry. */
static bool render_sdr_direct(struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy,const struct dvbridge_identity *id,
    const struct pl_frame *source,const void *metadata,size_t bytes,double pts,double el_pts,
    struct dvbridge_geometry geometry,pl_tex target,bool flip,bool limited,unsigned bits,
    const struct pl_cb1_luminance_curve *curve)
{
    if(!dvbridge_render_sdr_policy_direct_eligible(r,policy,id,source,metadata,bytes,
        pts,el_pts,geometry,target,bits) || r->dv.active)return false;
    double peak,gamma,black;dvbridge_sdr_target(&policy->sdr,&peak,&gamma,&black);
    const struct pl_frame *el=source->enhancement_layer;
    struct dvbridge_color mapped={0};
    if(metadata && !dvbridge_map_color(&mapped,metadata,bytes,el!=NULL))return false;
    struct pl_color_space container=sdr_container(&policy->sdr,peak,gamma,black);
    struct direct_output direct;
    direct_target_init(&direct,target,flip,limited,bits,false);
    direct.sdr_target=&container;
    struct pl_cb1_luminance_curve resolved;
    if (curve) {
        resolved = *curve;
        resolve_dynamic_peak(r,&resolved,source,metadata,bytes,id->stream,pts);
        curve = &resolved;
    } else
        resolve_dynamic_peak(r,NULL,NULL,NULL,0,0,0);
    direct.curve=curve;
    direct.custom_gamma=gamma!=2.2 && gamma!=2.4;
    direct.sdr_gamma[0]=2.4/gamma;
    direct.sdr_gamma[1]=limited?16.*(1u<<(bits-8))/((1u<<bits)-1):0;
    direct.sdr_gamma[2]=limited?219.*(1u<<(bits-8))/((1u<<bits)-1):1;
    direct.hook=(struct pl_hook){.stages=PL_HOOK_OUTPUT,.input=PL_HOOK_SIG_COLOR,
        .priv=direct.sdr_gamma,.hook=sdr_gamma,.signature=0x4342315344520001ULL};
    r->l2_trims_disabled=false;dvbridge_renderer_set_cmv40(r,NULL);r->cmv40_status=CB1_CMV40_OFF;
    r->sdr_reconstruction=true;
    bool ok=metadata ? render(r,source,metadata,bytes,pts,el_pts,geometry,NULL,false,
        NULL,NULL,NULL,false,&direct,false,NULL,false,NULL,NULL) :
        configure_target(r,geometry) && ai_render_pixels(r,source,geometry,NULL,false,NULL,&direct);
    r->sdr_reconstruction=false;
    if(!ok)return false;
    r->policy_pending=(struct dvbridge_hdr10_policy_output){.identity=*id,.policy=*policy,
        .nominal_target=container,.container=container,.geometry=geometry,
        .fel_reconstructed=el && mapped.dovi.nlq_active,.resolved=true,.final_target=target};
    r->policy_ready=r->ready=true;
    return true;
}

static bool render_sdr_resolve(struct dvbridge_renderer *r,pl_tex output,
    bool flip,bool limited,unsigned bits,const struct pl_cb1_luminance_curve *curve)
{
    if(!r || !r->policy_ready || !r->ready || r->policy_pending.policy.mode!=DVBRIDGE_MODE_SDR ||
       !r->rgb || !output || output==r->rgb || bits<8 || bits>16 || !output->params.renderable ||
       !output->params.format || output->params.format->num_components<3 ||
       output->params.w!=r->rgb->params.w || output->params.h!=r->rgb->params.h){
        dvbridge_render_policy_cancel(r);return false;
    }
    for(int c=0;c<3;c++)if(output->params.format->component_depth[c]<(int)bits){
        dvbridge_render_policy_cancel(r);return false;
    }
    struct pl_frame source={.num_planes=1,
        .planes={{.texture=r->rgb,.components=4,.component_mapping={0,1,2,3}}},
        .repr=pl_color_repr_rgb,.color=r->reconstructed_color};
    // Grade only the film rectangle. The target's border clear writes signal
    // black in the negotiated range before Kodi adds its subtitle and GUI layers.
    if(curve) source.crop=r->sdr_picture;
    struct pl_frame target=source;target.planes[0].texture=output;target.planes[0].flipped=flip;
    target.color=r->policy_pending.container;
    target.repr.levels=limited?PL_COLOR_LEVELS_LIMITED:PL_COLOR_LEVELS_FULL;
    target.repr.bits.sample_depth=target.repr.bits.color_depth=bits;
    double peak,gamma,black;
    dvbridge_sdr_target(&r->policy_pending.policy.sdr,&peak,&gamma,&black);
    float ratio[3]={2.4/gamma,limited?16.*(1u<<(bits-8))/((1u<<bits)-1):0,
        limited?219.*(1u<<(bits-8))/((1u<<bits)-1):1};
    const struct pl_hook hook={.stages=PL_HOOK_OUTPUT,.input=PL_HOOK_SIG_COLOR,
        .priv=ratio,.hook=sdr_gamma,.signature=0x4342315344520001ULL};
    const struct pl_hook *hooks[]={&hook};
    struct pl_render_params params=pl_render_default_params;
    sdr_final_params(&params,&source);
    if(gamma!=2.2 && gamma!=2.4){params.hooks=hooks;params.num_hooks=1;}
    struct pl_cb1_luminance_curve resolved;
    if (curve) {
        resolved = *curve;
        const struct dvbridge_identity *id = &r->policy_pending.identity;
        if (pl_cb1_dynamic_mapping(resolved.hdr_mapping.mode) &&
            r->sdr_mastering_peak > 0 && r->sdr_mastering_peak <= 10000)
            resolved.hdr_mapping.dynamic.fallback_peak = r->sdr_mastering_peak;
        resolve_dynamic_peak(r,&resolved,NULL,NULL,0,id->stream,id->picture);
        curve = &resolved;
    } else
        resolve_dynamic_peak(r,NULL,NULL,NULL,0,0,0);
    bool ok=render_video_retry(r,&source,&target,&params,curve,NULL);
    struct pl_render_errors errors=pl_renderer_get_errors(r->renderer);
    if(!ok || errors.errors || errors.num_disabled_hooks){dvbridge_render_policy_cancel(r);return false;}
    r->policy_pending.resolved=true;r->policy_pending.final_target=output;return true;
}

static bool sdr_curve_valid(const struct dvbridge_policy *policy,
    const struct dvbridge_identity *identity, const struct dvbridge_curve_config *curve)
{
    double peak,gamma,black;
    return processing_supported(curve) && (!dvbridge_curve_active(curve) ||
        (policy && identity && policy->mode==DVBRIDGE_MODE_SDR &&
         curve->source_hdr && !curve->output_hdr10 && curve->revision==identity->revision &&
         dvbridge_sdr_target(&policy->sdr,&peak,&gamma,&black) &&
         curve->target_nits==(float)peak && dvbridge_curve_controls_validate(curve)));
}

bool dvbridge_render_sdr_policy_resolve_curve(struct dvbridge_renderer *r,pl_tex output,
    bool flip,bool limited,unsigned bits,const struct dvbridge_curve_config *config)
{
    if (!r || !sdr_curve_valid(&r->policy_pending.policy,&r->policy_pending.identity,config)) {
        dvbridge_render_policy_cancel(r);
        return false;
    }
    const struct pl_cb1_luminance_curve points = dvbridge_curve_active(config) ? luminance_curve(config,1) :
        (struct pl_cb1_luminance_curve){0};
    return render_sdr_resolve(r,output,flip,limited,bits,local_curve_active(&points) ? &points : NULL);
}

bool dvbridge_render_sdr_policy_resolve(struct dvbridge_renderer *r,pl_tex output,
    bool flip,bool limited,unsigned bits)
{
    return dvbridge_render_sdr_policy_resolve_curve(r,output,flip,limited,bits,NULL);
}

bool dvbridge_render_sdr_policy_direct_curve(struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy,const struct dvbridge_identity *id,
    const struct pl_frame *source,const void *metadata,size_t bytes,double pts,double el_pts,
    struct dvbridge_geometry geometry,pl_tex target,bool flip,bool limited,unsigned bits,
    const struct dvbridge_curve_config *config)
{
    dvbridge_render_policy_cancel(r);
    if (!sdr_curve_valid(policy,id,config)) return false;
    const struct pl_cb1_luminance_curve points = dvbridge_curve_active(config) ? luminance_curve(config,1) :
        (struct pl_cb1_luminance_curve){0};
    return render_sdr_direct(r,policy,id,source,metadata,bytes,pts,el_pts,
        geometry,target,flip,limited,bits,local_curve_active(&points) ? &points : NULL);
}

bool dvbridge_render_circuit_curve(struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy,const struct dvbridge_curve_config *c,
    const struct dvbridge_identity *id,const struct pl_frame *source,double pts,
    struct dvbridge_geometry geometry,pl_tex output,bool flip,bool limited,unsigned bits)
{
    if (!r || !policy || !id || !raw_processing_supported(c,source) || !dvbridge_curve_controls_validate(c) ||
        id->revision!=c->revision || !curve_source_valid(source,c->source_hdr) ||
        policy->mode!=(c->output_hdr10 ? DVBRIDGE_MODE_HDR10_EXPERT : DVBRIDGE_MODE_SDR))
        return false;
    if (!c->source_hdr || c->output_hdr10)
        return render_luminance_circuit(r,policy,c,id,source,pts,geometry,output,flip,limited,bits,0);

    // Use the same preparation and SDR transfer as HDR→SDR playback, with
    // the correction passed only to its final video color mapping stage.
    struct dvbridge_policy sdr = *policy;
    sdr.revision = c->revision;
    const double gamma = c->sdr_gamma==2.2f ? 2.2 :
        c->sdr_gamma==2.4f || !c->sdr_gamma ? 2.4 : c->sdr_gamma;
    sdr.sdr = (struct dvbridge_sdr_profile){.preset=DVBRIDGE_SDR_CUSTOM,
        .peak_nits=c->target_nits,.gamma=gamma,
        .black_nits=c->black_nits,.gamut=c->gamut ? c->gamut : policy->sdr.gamut};
    const struct pl_cb1_luminance_curve points = luminance_curve(c,1);
    const struct pl_cb1_luminance_curve *curve = local_curve_active(&points) ? &points : NULL;
    if (dvbridge_render_sdr_policy_direct_eligible(r,&sdr,id,source,NULL,0,pts,pts,
            geometry,output,bits)) {
        dvbridge_render_policy_cancel(r);
        return render_sdr_direct(r,&sdr,id,source,NULL,0,pts,pts,geometry,output,flip,limited,bits,curve);
    }
    return dvbridge_render_sdr_policy_rgb(r,&sdr,id,source,NULL,0,pts,pts,geometry) &&
           render_sdr_resolve(r,output,flip,limited,bits,curve);
}


/* Output-film analysis. Keep the 2x2 L1 reduction and independently verify
 * the declared ceiling against every RGB sample on the active raster. */
static const char dv_analysis_shader[] =
    "#version 310 es\nprecision highp float;precision highp int;\n"
    "layout(local_size_x=128)in;\n"
    "layout(binding=0)uniform highp sampler2D video;\n"
    "layout(std430,binding=0)readonly buffer Input{uvec4 input_part[];};\n"
    "layout(std430,binding=1)writeonly buffer Output{uvec4 output_part[];};\n"
    "layout(std430,binding=2)coherent buffer Scalar{uint scalar[12];};\n"
    "uniform uvec4 area;uniform uint count;uniform uint pass;uniform uint final_pass;uniform bool validate_alpha,reference_adaptive;\n"
    "uniform uvec2 stream_id,picture_id,revision_id;uniform float limit_pq;\n"
    "shared vec3 values[128];shared uint counts[128];\n"
    "float decode_pq(float q){if(q<=0.0)return 0.0;float z=log(q)/78.84375,y=z/16.0;"
    "float d=-y*(1.0+y*(0.5+y*(1.0/6.0+y*(1.0/24.0+y/120.0))));"
    "for(int i=0;i<4;i++)d=d*(2.0-d);"
    "return pow(max(0.1640625-d,0.0)/(0.1640625+18.6875*d),1.0/0.1593017578125);}\n"
    "float encode_pq(float n){if(n<=0.0)return 0.0;float v=pow(n,0.1593017578125);"
    "float d=0.1640625*(1.0-v)/(1.0+18.6875*v),t=d/(2.0-d),t2=t*t;"
    "float logarithm=-2.0*t*(1.0+t2*(1.0/3.0+t2*(1.0/5.0+t2*(1.0/7.0+t2/9.0))));"
    "return exp(78.84375*logarithm);}\n"
    "void main(){uint lane=gl_LocalInvocationID.x,index=gl_GlobalInvocationID.x;"
    "vec3 value=vec3(uintBitsToFloat(0x7f800000u),0.0,uintBitsToFloat(0xff800000u));uint n=0u;"
    "if(index<count){if(pass==0u){uint width=(area.z-area.x+1u)/2u;"
    "uvec2 origin=area.xy+2u*uvec2(index%width,index/width);vec3 qv[4];uint pixels=0u,bad=0u;"
    "for(uint y=0u;y<2u;y++)for(uint x=0u;x<2u;x++){uvec2 p=origin+uvec2(x,y);"
    "if(p.x>=area.z||p.y>=area.w)continue;vec4 pixel=texelFetch(video,ivec2(p),0);vec3 q=pixel.rgb;"
    "if((validate_alpha&&pixel.a!=1.0)||any(isnan(q))||any(isinf(q))||any(lessThan(q,vec3(0.0)))){bad=0x80000000u;q=vec3(0.0);}"
    /* Authored identity retains the source and never consumes these stats. */
    "else if(any(greaterThan(q,vec3(1.0)))){if(!reference_adaptive)bad=0x80000000u;q=vec3(0.0);}"
    "if(any(greaterThan(q,vec3(limit_pq))))bad|=0x40000000u;qv[pixels++]=q;}"
    /* A channel that dominates at every pixel also dominates the summed
     * linear light. A one-code PQ12 gap avoids near-tie rounding; equal
     * samples are exact. Crossings retain the full analytic calculation. */
    "vec3 first=qv[0];int c=first.r>=first.g&&first.r>=first.b?0:(first.g>=first.b?1:2);"
    "int a=(c+1)%3,b=(c+2)%3;bool dominant=true;"
    "for(uint i=0u;i<pixels;i++){float d=qv[i][c],u=qv[i][a],v=qv[i][b];"
    "dominant=dominant&&(d==u||d-u>=0.000244140625)&&(d==v||d-v>=0.000244140625);}"
    "float peak=0.0;for(uint i=0u;i<pixels;i++)peak+=decode_pq(qv[i][c]);"
    "if(!dominant){vec2 sum=vec2(0.0);for(uint i=0u;i<pixels;i++){vec3 q=qv[i];sum+=vec2(decode_pq(q[a]),decode_pq(q[b]));}"
    "peak=max(peak,max(sum.x,sum.y));}float sample_pq=encode_pq(peak/float(pixels));"
    "if(isnan(sample_pq)||isinf(sample_pq)||sample_pq<0.0||sample_pq>1.0)bad=0x80000000u;"
    "value=vec3(sample_pq);n=1u|bad;"
    "}else{uvec4 partial=input_part[index];value=uintBitsToFloat(partial.xyz);n=partial.w;}}"
    "values[lane]=value;counts[lane]=n;barrier();"
    "for(uint stride=1u;stride<128u;stride*=2u){uint left=lane*stride*2u;"
    "if(left<128u){vec3 a=values[left],b=values[left+stride];values[left]=vec3(min(a.x,b.x),a.y+b.y,max(a.z,b.z));"
    "uint na=counts[left],nb=counts[left+stride];counts[left]=((na&0x3fffffffu)+(nb&0x3fffffffu))|((na|nb)&0xc0000000u);}barrier();}"
    "if(lane==0u){uvec3 bits=floatBitsToUint(values[0]);uint groups=counts[0]&0x3fffffffu;"
    "if(final_pass==0u)output_part[gl_WorkGroupID.x]=uvec4(bits,counts[0]);"
    "else{scalar[0]=bits.x;scalar[1]=bits.y;scalar[2]=bits.z;scalar[3]=groups;"
    "scalar[4]=stream_id.x;scalar[5]=stream_id.y;scalar[6]=picture_id.x;scalar[7]=picture_id.y;"
    "scalar[8]=revision_id.x;scalar[9]=revision_id.y;scalar[10]=(counts[0]&0x80000000u)==0u?1u:0u;"
    "scalar[11]=(counts[0]&0x40000000u)!=0u?1u:0u;}}}\n";

static GLuint dv_compute_program(void)
{
    GLuint shader=glCreateShader(GL_COMPUTE_SHADER);if(!shader)return 0;
    const char *text=dv_analysis_shader;glShaderSource(shader,1,&text,NULL);glCompileShader(shader);
    GLint ok;glGetShaderiv(shader,GL_COMPILE_STATUS,&ok);
    if(!ok){char log[4096];glGetShaderInfoLog(shader,sizeof(log),NULL,log);
        fprintf(stderr,"DV analysis shader: %s\n",log);glDeleteShader(shader);return 0;}
    GLuint program=glCreateProgram();glAttachShader(program,shader);glLinkProgram(program);glDeleteShader(shader);
    glGetProgramiv(program,GL_LINK_STATUS,&ok);
    if(!ok){glDeleteProgram(program);return 0;}return program;
}


static void dv_delete_storage(GLuint buffers[3],GLuint sampler,const void *mapped)
{
    if(mapped){GLint previous;glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING,&previous);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER,buffers[2]);glUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER,previous);}
    glDeleteBuffers(3,buffers);
    glDeleteSamplers(1,&sampler);
}
static void dv_release_slot(struct dvbridge_dv_slot *s)
{
    if(s->fence)s->delete_sync(s->fence);
    if(!s->borrowed_storage)dv_delete_storage(s->buffers,s->sampler,s->mapped);
    av_free(s->source_metadata);
    /* Borrowed analysis storage survives; transaction metadata never does. */
    av_free(s->output_metadata);
    memset(s,0,sizeof(*s));
}
static void dv_release(struct dvbridge_renderer *r) { dv_release_slot(&r->dv); }

static enum dvbridge_dv_policy_status dv_retire_slot(struct dvbridge_dv_slot *s)
{
    if(s->quarantined)return DVBRIDGE_DV_FAILED;
    if(!s->active)return DVBRIDGE_DV_IDLE;
    if(s->fence){GLenum result=s->wait_sync(s->fence,0,0);
        if(result==GL_TIMEOUT_EXPIRED)return DVBRIDGE_DV_BUSY;
        if(result!=GL_ALREADY_SIGNALED && result!=GL_CONDITION_SATISFIED){s->quarantined=true;return DVBRIDGE_DV_FAILED;}}
    dv_release_slot(s);return DVBRIDGE_DV_IDLE;
}
static enum dvbridge_dv_policy_status dv_retire(struct dvbridge_renderer *r)
{
    enum dvbridge_dv_policy_status status=dv_retire_slot(&r->retired_packed);
    return status==DVBRIDGE_DV_IDLE?dv_retire_slot(&r->dv):status;
}

enum dvbridge_dv_policy_status dvbridge_render_dv_policy_advance(struct dvbridge_renderer *r)
{
    if(!r)return DVBRIDGE_DV_FAILED;
    enum dvbridge_dv_policy_status status=dv_retire_slot(&r->retired_packed);
    if(status!=DVBRIDGE_DV_IDLE)return status;
    struct dvbridge_dv_slot *s=&r->dv;
    bool authored=s->ordered_handoff && s->borrowed_storage && !s->ai_source && !s->source_metadata;
    if(!s->retiring || (!s->packed_target && !authored) ||
       (!authored && (s->mapped || s->source_metadata ||
        s->buffers[0] || s->buffers[1] || s->buffers[2] || s->sampler)))
        return dvbridge_render_dv_policy_poll(r);
    status=dv_retire_slot(s);
    if(status!=DVBRIDGE_DV_BUSY)return status;
    if(authored){
        /* The committed resolve no longer reads analysis storage. Order its
         * remaining image reads before the next reconstruction/compute write. */
        glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT|GL_FRAMEBUFFER_BARRIER_BIT|GL_TEXTURE_FETCH_BARRIER_BIT);
        if(glGetError()!=GL_NO_ERROR){s->quarantined=true;return DVBRIDGE_DV_FAILED;}
        memset(s->buffers,0,sizeof(s->buffers));s->mapped=NULL;s->sampler=0;s->borrowed_storage=false;
    }
    r->retired_packed=*s;
    memset(s,0,sizeof(*s));
    return DVBRIDGE_DV_IDLE;
}

struct dvbridge_retirement_owner *dvbridge_retirement_owner_create(pl_gpu gpu)
{
    if(!gpu || !pl_opengl_get(gpu))return NULL;
    struct dvbridge_retirement_owner *owner=calloc(1,sizeof(*owner));if(owner)owner->gpu=gpu;return owner;
}
struct dvbridge_renderer *dvbridge_renderer_create_with_owner(struct dvbridge_retirement_owner *owner)
{
    if(!owner || owner->attached || owner->lease)return NULL;
    struct dvbridge_renderer *r=dvbridge_renderer_create(owner->gpu);
    if(r){r->owner=owner;owner->attached=r;}return r;
}
enum dvbridge_dv_policy_status dvbridge_retirement_owner_poll(struct dvbridge_retirement_owner *owner)
{
    if(!owner)return DVBRIDGE_DV_FAILED;
    if(!owner->lease)return DVBRIDGE_DV_IDLE;
    enum dvbridge_dv_policy_status status=dv_retire(owner->lease);
    if(status==DVBRIDGE_DV_IDLE){renderer_free(owner->lease);owner->lease=NULL;}
    return status;
}
bool dvbridge_retirement_owner_destroy(struct dvbridge_retirement_owner **owner)
{
    if(!owner || !*owner)return true;
    if((*owner)->attached || (*owner)->lease)return false;
    free(*owner);*owner=NULL;return true;
}

static bool dv_gpu_requirements(pl_gpu gpu)
{
    pl_opengl gl=pl_opengl_get(gpu);
#if defined(DVBRIDGE_DESKTOP_GL)
    if(!gl || gl->major<3 || (gl->major==3 && gl->minor<2) ||
       !pl_opengl_has_ext(gl,"GL_ARB_buffer_storage"))return false;
#else
    const char *version=(const char *)glGetString(GL_VERSION);
    if(!gl || !version || strncmp(version,"OpenGL ES ",10) ||
       gl->major<3 || (gl->major==3 && gl->minor<1) ||
       !pl_opengl_has_ext(gl,"GL_EXT_buffer_storage"))return false;
#endif
    GLint precision,range[2],size,groups,invocations,bindings;GLint64 storage;
    for(unsigned i=0;i<2;i++){
        glGetShaderPrecisionFormat(i?GL_FRAGMENT_SHADER:GL_VERTEX_SHADER,GL_HIGH_FLOAT,range,&precision);
        if(precision<23 || range[0]<127 || range[1]<127)return false;}
    glGetIntegerv(GL_MAX_COMPUTE_WORK_GROUP_INVOCATIONS,&invocations);
    glGetIntegeri_v(GL_MAX_COMPUTE_WORK_GROUP_SIZE,0,&size);
    glGetIntegeri_v(GL_MAX_COMPUTE_WORK_GROUP_COUNT,0,&groups);
    glGetIntegerv(GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS,&bindings);
    glGetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE,&storage);
    if(invocations<128 || size<128 || groups<16200 || bindings<3 || storage<259200 || glGetError()!=GL_NO_ERROR)return false;
    return eglGetProcAddress(DVBRIDGE_BUFFER_STORAGE) && eglGetProcAddress("glClientWaitSync") &&
           eglGetProcAddress("glDeleteSync") && eglGetProcAddress("glFenceSync") &&
           eglGetProcAddress("glMapBufferRange") && eglGetProcAddress("glDispatchCompute") &&
           eglGetProcAddress("glMemoryBarrier");
}

static bool dv_transport_requirements(pl_gpu gpu)
{
    pl_opengl gl=pl_opengl_get(gpu);
#if defined(DVBRIDGE_DESKTOP_GL)
    if(!gl || gl->major<3 || (gl->major==3 && gl->minor<2))return false;
#else
    const char *version=(const char *)glGetString(GL_VERSION);
    if(!gl || !version || strncmp(version,"OpenGL ES ",10) || gl->major<3)return false;
#endif
    GLint precision,range[2];
    glGetShaderPrecisionFormat(GL_FRAGMENT_SHADER,GL_HIGH_FLOAT,range,&precision);
    return precision>=23 && range[0]>=127 && range[1]>=127 && glGetError()==GL_NO_ERROR &&
        eglGetProcAddress("glClientWaitSync") && eglGetProcAddress("glDeleteSync") &&
        eglGetProcAddress("glFenceSync");
}

bool dvbridge_renderer_supports_mode(struct dvbridge_renderer *r,enum dvbridge_mode mode)
{
    if(!r || mode<=DVBRIDGE_MODE_DISABLED || mode>=DVBRIDGE_MODE_COUNT ||
       !r->gpu || !r->renderer ||
       !pl_find_fmt(r->gpu,PL_FMT_FLOAT,4,32,32,PL_FMT_CAP_RENDERABLE|PL_FMT_CAP_SAMPLEABLE))return false;
    if(dvbridge_mode_native_reference(mode) || mode==DVBRIDGE_MODE_PLAYER_LED)
        return r->gpu->glsl.version >= (r->gpu->glsl.gles?310:400) &&
            pl_find_fmt(r->gpu,PL_FMT_FLOAT,1,32,32,PL_FMT_CAP_RENDERABLE|PL_FMT_CAP_SAMPLEABLE) &&
            pl_find_fmt(r->gpu,PL_FMT_FLOAT,2,32,32,PL_FMT_CAP_RENDERABLE|PL_FMT_CAP_SAMPLEABLE);
    if(mode==DVBRIDGE_MODE_STANDARD || mode==DVBRIDGE_MODE_HDR10_BASIC)return true;
    if(mode==DVBRIDGE_MODE_HDR10PLUS)return cb1_hdr10plus_analysis_supported(r->gpu);
    if(!pl_find_fmt(r->gpu,PL_FMT_UNORM,4,16,16,PL_FMT_CAP_LINEAR) ||
       !pl_find_fmt(r->gpu,PL_FMT_FLOAT,1,32,32,PL_FMT_CAP_SAMPLEABLE|PL_FMT_CAP_LINEAR))return false;
    return mode!=DVBRIDGE_MODE_ENHANCED_DV || dve_requirements(r->gpu);
}

#ifdef CB1_HAS_HDR10_AI
static bool hdr10_ai_gpu_requirements(pl_gpu gpu)
{
    pl_opengl gl=pl_opengl_get(gpu);
#if defined(DVBRIDGE_DESKTOP_GL)
    if(!gl || !dvbridge_gl_glsl_es(gl,310))return false;
#else
    if(!gl || !gpu->glsl.gles || gl->major<3 || (gl->major==3 && gl->minor<1))return false;
#endif
    if(!pl_find_fmt(gpu,PL_FMT_UNORM,4,16,16,PL_FMT_CAP_SAMPLEABLE|PL_FMT_CAP_RENDERABLE) ||
       !pl_find_fmt(gpu,PL_FMT_FLOAT,4,32,32,PL_FMT_CAP_SAMPLEABLE|PL_FMT_CAP_RENDERABLE|PL_FMT_CAP_HOST_READABLE) ||
       !pl_find_fmt(gpu,PL_FMT_FLOAT,1,32,32,PL_FMT_CAP_SAMPLEABLE))return false;
    GLint invocations,size,groups,bindings,shared;GLint64 storage;
    glGetIntegerv(GL_MAX_COMPUTE_WORK_GROUP_INVOCATIONS,&invocations);
    glGetIntegeri_v(GL_MAX_COMPUTE_WORK_GROUP_SIZE,0,&size);
    glGetIntegeri_v(GL_MAX_COMPUTE_WORK_GROUP_COUNT,0,&groups);
    glGetIntegerv(GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS,&bindings);
    glGetIntegerv(GL_MAX_COMPUTE_SHARED_MEMORY_SIZE,&shared);
    glGetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE,&storage);
    return invocations>=128 && size>=128 && groups>=2048 && bindings>=2 &&
        shared>=16384 && storage>=(65537+512)*4 && glGetError()==GL_NO_ERROR &&
        eglGetProcAddress("glMapBufferRange") && eglGetProcAddress("glDispatchCompute") &&
        eglGetProcAddress("glMemoryBarrier");
}
#endif

bool dvbridge_renderer_supports_sdr_expansion(struct dvbridge_renderer *r, bool dv)
{
    return dvbridge_renderer_supports_mode(r, dv ? DVBRIDGE_MODE_STANDARD : DVBRIDGE_MODE_HDR10_BASIC) &&
        cb1_sdr_expansion_supported(r->gpu, dv) && (!dv || (r->owner && dv_transport_requirements(r->gpu)));
}

bool dvbridge_renderer_supports_hdr10_ai(struct dvbridge_renderer *r,enum dvbridge_mode mode)
{
#ifdef CB1_HAS_HDR10_AI
    return (mode==DVBRIDGE_MODE_STANDARD || mode==DVBRIDGE_MODE_ENHANCED_DV) &&
        dvbridge_renderer_supports_mode(r,mode==DVBRIDGE_MODE_ENHANCED_DV?DVBRIDGE_MODE_HDR10_EXPERT:mode) && dv_transport_requirements(r->gpu) &&
        hdr10_ai_gpu_requirements(r->gpu) &&
        (mode!=DVBRIDGE_MODE_ENHANCED_DV || dve_requirements(r->gpu));
#else
    (void)r;(void)mode;return false;
#endif
}

static bool dv_last_use(struct dvbridge_renderer *r)
{
    struct dvbridge_dv_slot *s=&r->dv;
    GLsync fence=s->fence_sync(GL_SYNC_GPU_COMMANDS_COMPLETE,0);glFlush();
    if(!fence || glGetError()!=GL_NO_ERROR){s->quarantined=true;s->active=true;return false;}
    if(s->fence)s->delete_sync(s->fence);
    s->fence=fence;
    return true;
}

static bool dv_allocate(struct dvbridge_renderer *r,size_t scratch_bytes,bool reuse)
{
    if(!dv_gpu_requirements(r->gpu))return false;
    struct dvbridge_dv_slot *s=&r->dv;
    if(reuse && (s->active || s->fence || s->mapped || s->buffers[0] || s->sampler))return false;
    s->buffer_storage=(PFNGLBUFFERSTORAGEEXTPROC)eglGetProcAddress(DVBRIDGE_BUFFER_STORAGE);
    s->wait_sync=(PFNGLCLIENTWAITSYNCPROC)eglGetProcAddress("glClientWaitSync");
    s->delete_sync=(PFNGLDELETESYNCPROC)eglGetProcAddress("glDeleteSync");
    s->fence_sync=(PFNGLFENCESYNCPROC)eglGetProcAddress("glFenceSync");
    size_t result_size=r->enhanced_authored?64:48;
    struct dvbridge_analysis_storage *storage=&r->analysis_storage;
    /* Shared storage is single-owner. Its final use includes late GUI. */
    if(reuse && storage->mapped &&
       (storage->scratch_bytes<scratch_bytes || storage->result_bytes<result_size)){
        dv_delete_storage(storage->buffers,storage->sampler,storage->mapped);
        memset(storage,0,sizeof(*storage));
    }
    if(reuse && storage->mapped){
        memcpy(s->buffers,storage->buffers,sizeof(s->buffers));
        s->mapped=storage->mapped;s->sampler=storage->sampler;s->borrowed_storage=true;
    }else{
        GLint previous;glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING,&previous);
        glGenBuffers(3,s->buffers);
        for(unsigned i=0;i<2;i++){glBindBuffer(GL_SHADER_STORAGE_BUFFER,s->buffers[i]);glBufferData(GL_SHADER_STORAGE_BUFFER,scratch_bytes,NULL,GL_STREAM_DRAW);}
        glBindBuffer(GL_SHADER_STORAGE_BUFFER,s->buffers[2]);
        GLbitfield flags=GL_MAP_READ_BIT|GL_MAP_PERSISTENT_BIT_EXT|GL_MAP_COHERENT_BIT_EXT;
        const uint32_t empty[16]={0};
        s->buffer_storage(GL_SHADER_STORAGE_BUFFER,result_size,empty,flags);
        if(glGetError()==GL_NO_ERROR)s->mapped=glMapBufferRange(GL_SHADER_STORAGE_BUFFER,0,result_size,flags);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER,previous);
        glGenSamplers(1,&s->sampler);
    }
#ifdef CB1_TEST_LEGACY_ANALYSIS
    if(!r->dv_analysis_program)r->dv_analysis_program=dv_compute_program();
    s->program=r->dv_analysis_program;
#endif
    /* Borrowed libplacebo textures need an explicit non-mipmapped sampler. */
    glSamplerParameteri(s->sampler,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
    glSamplerParameteri(s->sampler,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
    glSamplerParameteri(s->sampler,GL_TEXTURE_WRAP_S,GL_CLAMP_TO_EDGE);
    glSamplerParameteri(s->sampler,GL_TEXTURE_WRAP_T,GL_CLAMP_TO_EDGE);
    if(!r->dv_transport_packer)
        r->dv_transport_packer=dvbridge_gl_packer_create(cb1_pack_vertex,cb1_pack_fragment);
    s->packer=r->dv_transport_packer;
    bool ok=s->mapped && s->packer && glGetError()==GL_NO_ERROR;
#ifdef CB1_TEST_LEGACY_ANALYSIS
    ok=ok && s->program;
#endif
    if(ok && reuse && !s->borrowed_storage){
        memcpy(storage->buffers,s->buffers,sizeof(s->buffers));storage->mapped=s->mapped;
        storage->sampler=s->sampler;storage->scratch_bytes=scratch_bytes;storage->result_bytes=result_size;
        s->borrowed_storage=true;
    }
    if(!ok)dv_release(r);
    return ok;
}

static bool dv_allocate_transport(struct dvbridge_renderer *r)
{
    struct dvbridge_dv_slot *s=&r->dv;
    if(!pl_opengl_get(r->gpu))return false;
    GLint precision,range[2];
    glGetShaderPrecisionFormat(GL_FRAGMENT_SHADER,GL_HIGH_FLOAT,range,&precision);
    if(precision<23 || range[0]<127 || range[1]<127)return false;
    s->wait_sync=(PFNGLCLIENTWAITSYNCPROC)eglGetProcAddress("glClientWaitSync");
    s->delete_sync=(PFNGLDELETESYNCPROC)eglGetProcAddress("glDeleteSync");
    s->fence_sync=(PFNGLFENCESYNCPROC)eglGetProcAddress("glFenceSync");
    if(!r->dv_transport_packer)
        r->dv_transport_packer=dvbridge_gl_packer_create(cb1_pack_vertex,cb1_pack_fragment);
    s->packer=r->dv_transport_packer;
    bool ok=s->wait_sync && s->delete_sync && s->fence_sync && s->packer && glGetError()==GL_NO_ERROR;
    if(!ok)dv_release(r);
    return ok;
}


static bool dv_analyze(struct dvbridge_renderer *r,pl_tex texture)
{
    if(!texture)return false;
    struct dvbridge_dv_slot *s=&r->dv;const unsigned *m=s->output.value.margins;
    s->output.intermediate=texture;
    unsigned width=(3840-m[0]-m[1]+1)/2,height=(2160-m[2]-m[3]+1)/2;
    s->groups=width*height;
    GLint program,active,binding,sampler,generic,indexed[3];GLint64 offsets[3],sizes[3];
    glGetIntegerv(GL_CURRENT_PROGRAM,&program);glGetIntegerv(GL_ACTIVE_TEXTURE,&active);
    glActiveTexture(GL_TEXTURE0);glGetIntegerv(GL_TEXTURE_BINDING_2D,&binding);
    glGetIntegerv(GL_SAMPLER_BINDING,&sampler);
    glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING,&generic);
    for(unsigned i=0;i<3;i++){
        glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING,i,&indexed[i]);
        glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START,i,&offsets[i]);
        glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE,i,&sizes[i]);
    }
    glUseProgram(s->program);
    glBindTexture(GL_TEXTURE_2D,pl_opengl_unwrap(r->gpu,texture,NULL,NULL,NULL));
    glBindSampler(0,s->sampler);
    glUniform4ui(glGetUniformLocation(s->program,"area"),m[0],m[2],3840-m[1],2160-m[3]);
    glUniform1i(glGetUniformLocation(s->program,"validate_alpha"),s->reference_adaptive ||
        (s->reference_curve && compact_reference_format(texture->params.format)));
    glUniform1i(glGetUniformLocation(s->program,"reference_adaptive"),s->reference_adaptive);
    const float limit=s->reference_ceiling?s->reference_ceiling/4095.0f:1.0f;
    glUniform1f(glGetUniformLocation(s->program,"limit_pq"),limit);
    const struct dvbridge_identity *id=&s->output.value.identity;
    glUniform2ui(glGetUniformLocation(s->program,"stream_id"),id->stream,id->stream>>32);
    glUniform2ui(glGetUniformLocation(s->program,"picture_id"),id->picture,id->picture>>32);
    glUniform2ui(glGetUniformLocation(s->program,"revision_id"),id->revision,id->revision>>32);
    unsigned count=s->groups,pass=0,input=1,output=0;
    while(count){unsigned dispatch=(count+127)/128;
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER,0,s->buffers[input]);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER,1,s->buffers[output]);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER,2,s->buffers[2]);
        glUniform1ui(glGetUniformLocation(s->program,"count"),count);
        glUniform1ui(glGetUniformLocation(s->program,"pass"),pass);
        glUniform1ui(glGetUniformLocation(s->program,"final_pass"),dispatch==1);
        glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);glDispatchCompute(dispatch,1,1);
        if(dispatch==1)break;
        count=dispatch;
        pass=1;
        unsigned swap=input;input=output;output=swap;
    }
    bool ok=glGetError()==GL_NO_ERROR;
    for(unsigned i=0;i<3;i++){
        if(indexed[i] && sizes[i])glBindBufferRange(GL_SHADER_STORAGE_BUFFER,i,indexed[i],offsets[i],sizes[i]);
        else glBindBufferBase(GL_SHADER_STORAGE_BUFFER,i,indexed[i]);
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER,generic);glUseProgram(program);
    glBindSampler(0,sampler);glBindTexture(GL_TEXTURE_2D,binding);glActiveTexture(active);
    return dv_last_use(r) && ok && glGetError()==GL_NO_ERROR;
}


static uint16_t dv_wire_code(double pq)
{ return (uint16_t)fmin(4095,floor(4096*pq+.5)); }
static double dv_ideal_pq(double nits)
{
    if(!nits)return 0;
    double v=pow(nits/10000,2610.0/16384.0);
    return pow((3424.0/4096.0+2413.0/128.0*v)/(1+2392.0/128.0*v),2523.0/32.0);
}

static bool dve_requirements(pl_gpu gpu)
{
    if(!dv_gpu_requirements(gpu))return false;
    GLint groups,images,uniforms,shared;GLint64 storage;
    glGetIntegeri_v(GL_MAX_COMPUTE_WORK_GROUP_COUNT,0,&groups);
    glGetIntegerv(GL_MAX_COMPUTE_IMAGE_UNIFORMS,&images);
    glGetIntegerv(GL_MAX_COMPUTE_UNIFORM_COMPONENTS,&uniforms);
    glGetIntegerv(GL_MAX_COMPUTE_SHARED_MEMORY_SIZE,&shared);
    glGetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE,&storage);
    return groups>=64800 && storage>=1036800 && images>=1 && uniforms>=384 && shared>=2048 &&
        pl_find_fmt(gpu,PL_FMT_FLOAT,4,32,32,PL_FMT_CAP_RENDERABLE|PL_FMT_CAP_SAMPLEABLE) &&
        glGetError()==GL_NO_ERROR;
}
static bool dve_program(struct dvbridge_renderer *r,bool pq_lookup)
{
    bool quad=r->ai_enhanced_prepack;
    /* One cache identity for the exact preprocessor configuration below. */
    unsigned key=(unsigned)pq_lookup | (unsigned)r->enhanced_analytic_pq<<1 |
        (unsigned)r->enhanced_linear<<2 | (unsigned)r->enhanced_prepack<<3 |
        (unsigned)r->ai_enhanced_fused<<4 | (unsigned)quad<<5 |
        (unsigned)r->enhanced_authored<<6 | (unsigned)r->enhanced_skip_aux<<7 |
        (unsigned)r->enhanced_authored_curve<<8 | (unsigned)r->dv.reference_adaptive<<9;
    if(!r->enhanced_program || r->enhanced_program_key!=key){
        GLuint program=r->enhanced_previous_program_key==key?r->enhanced_previous_program:0;
        if(!program){
            GLuint shader=glCreateShader(GL_COMPUTE_SHADER);
            if(!shader)return false;
            const char *text[]={"#version 310 es\n",pq_lookup?"#define CB1_DVE_PQ_LOOKUP 1\n":"",
                r->enhanced_analytic_pq?"#define CB1_DVE_ANALYTIC_PQ 1\n":"",
                r->enhanced_linear?"#define CB1_DVE_LINEAR_INPUT 1\n":"",
                r->enhanced_prepack?"#define CB1_DVE_PREPACK 1\n":"",
                r->ai_enhanced_fused?"#define CB1_DVE_STATS_ONLY 1\n":"",
                quad?"#define CB1_DVE_QUAD_STATS 1\n":"",
                r->enhanced_authored?"#define CB1_DVE_AUTHORED 1\n":"",
                r->enhanced_skip_aux?"#define CB1_DVE_SKIP_AUX 1\n":"",
                r->enhanced_authored_curve?"#define CB1_DVE_AUTHORED_CURVE 1\n":"",
                 r->dv.reference_adaptive?"#define CB1_DVE_VALIDATE_ALPHA 1\n":"",
                dve_shader_uniforms,dve_math,dve_shader};
            glShaderSource(shader,sizeof(text)/sizeof(*text),text,NULL);glCompileShader(shader);GLint ok=GL_FALSE;
            glGetShaderiv(shader,GL_COMPILE_STATUS,&ok);
            if(!ok){char log[4096];glGetShaderInfoLog(shader,sizeof(log),NULL,log);fprintf(stderr,"CB1 Enhanced: %s\n",log);glDeleteShader(shader);return false;}
            program=glCreateProgram();
            if(!program){glDeleteShader(shader);return false;}
            glAttachShader(program,shader);
            glLinkProgram(program);glDeleteShader(shader);
            ok=GL_FALSE;
            glGetProgramiv(program,GL_LINK_STATUS,&ok);
            if(!ok){glDeleteProgram(program);return false;}
            glDeleteProgram(r->enhanced_previous_program);
        }
        /* GUI or subtitle changes can alternate two variants during playback. */
        r->enhanced_previous_program=r->enhanced_program;
        r->enhanced_previous_program_key=r->enhanced_program_key;
        r->enhanced_program=program;
        r->enhanced_program_key=key;
    }
    r->enhanced_pq_lookup=pq_lookup;
    r->dv.program=r->enhanced_program;
    return true;
}
static bool dve_immutable(struct dvbridge_renderer *r,pl_tex *texture,GLuint *name,
    unsigned width,unsigned height,GLenum format)
{
    if(*texture && ((*texture)->params.w!=width || (*texture)->params.h!=height ||
        (*texture)->params.format->component_depth[0]!=((format==GL_RGBA16F || format==GL_RGBA16UI)?16:32))){
        pl_tex_destroy(r->gpu,texture);glDeleteTextures(1,name);*name=0;
    }
    if(!*texture){
        GLint previous;glGetIntegerv(GL_TEXTURE_BINDING_2D,&previous);
        glGenTextures(1,name);glBindTexture(GL_TEXTURE_2D,*name);
        glTexStorage2D(GL_TEXTURE_2D,1,format,width,height);glBindTexture(GL_TEXTURE_2D,previous);
        *texture=pl_opengl_wrap(r->gpu,pl_opengl_wrap_params(
            .texture=*name,.width=width,.height=height,.iformat=format));
        if(!*texture){glDeleteTextures(1,name);*name=0;}
    }
    return *texture!=NULL;
}
static unsigned dve_group_lanes(bool analytic_pq)
{
    return analytic_pq?64:128;
}

static bool dve_allocate(struct dvbridge_renderer *r,unsigned width,unsigned height,
    bool ai_fused,bool analytic_pq,int placed_y)
{
    if(r->enhanced_authored){GLint shared;glGetIntegerv(GL_MAX_COMPUTE_SHARED_MEMORY_SIZE,&shared);if(shared<3584)return false;}
    if(!width || !height || width>3840 || height>2160 || !dve_requirements(r->gpu))return false;
    r->enhanced_analytic_pq=analytic_pq;
    /* Reserve the full reconstruction grid, including a retry without AI fusion. */
    size_t pixels=width*height;
    size_t raster=(size_t)r->target_width*r->target_height;
    size_t scratch_bytes;
    if(raster>3840u*2160u){
        /* Keep the legacy capacity for output rasters larger than UHD. */
        scratch_bytes=analytic_pq?1036800:((pixels+127)/128)*16;
    }else{
        unsigned group_pixels=8*dve_group_lanes(analytic_pq);
        size_t groups=(pixels+group_pixels-1)/group_pixels;
        scratch_bytes=groups*(r->enhanced_authored?32u:16u);
    }
    if(!dv_allocate(r,scratch_bytes,r->enhanced_authored && r->reuse_authored_storage))return false;
    bool pq_lookup=!analytic_pq && cb1_processing_pq_encoder(&r->processing,r->gpu)!=NULL;
    GLint images;glGetIntegerv(GL_MAX_COMPUTE_IMAGE_UNIFORMS,&images);
    GLint fragment_images;glGetIntegerv(GL_MAX_FRAGMENT_IMAGE_UNIFORMS,&fragment_images);
    r->ai_enhanced_fused=ai_fused && !r->ai_fusion_failed && fragment_images>=2;
    bool identity_target=!r->spatial_fit || r->target_identity;
    r->ai_enhanced_prepack=identity_target && r->ai_enhanced_fused && r->fragment_quad &&
        fragment_images>=3 && width==3840 && height==2160;
    /* Pack at native size when only whole rows of transport black surround it. */
    r->enhanced_prepack=width==3840 && images>=2 &&
        ((identity_target && height==2160 && (r->enhanced_linear || r->enhanced_skip_aux)) ||
         (placed_y>=0 && r->enhanced_skip_aux));
    r->enhanced_placed_y=r->enhanced_prepack?placed_y:-1;
    r->enhanced_skip_aux=r->enhanced_skip_aux && r->enhanced_prepack;
    if(!dve_program(r,pq_lookup)){dv_release(r);return false;}
    /* ES image access requires immutable storage; pinned LP GLES uses mutable
     * textures. Wrap one native immutable texture, retaining explicit ownership. */
    /* Direct packing keeps full precision. Half-float PQ is retained only for
     * later GUI composition and guarded native recovery in this AI route. */
    bool ok=(r->reuse_authored_storage && r->enhanced_authored && r->enhanced_skip_aux) ||
        dve_immutable(r,&r->enhanced_rgb,&r->enhanced_texture,width,height,r->ai_enhanced_prepack?GL_RGBA16F:GL_RGBA32F);
    if(ok && r->ai_enhanced_fused){
        bool quad=r->ai_enhanced_prepack;
        ok=dve_immutable(r,&r->ai_enhanced_stats,&r->ai_enhanced_stats_texture,
            quad?width/2:width,quad?height/2:height,quad?GL_RGBA16UI:GL_R32F);
    }
    if(ok && r->ai_enhanced_prepack)
        ok=dve_immutable(r,&r->ai_enhanced_native,&r->ai_enhanced_native_texture,width,height,GL_RGBA16F);
    if(ok && (r->enhanced_prepack || r->ai_enhanced_prepack) && !r->enhanced_packed_texture){
        GLint texture,draw,read;glGetIntegerv(GL_TEXTURE_BINDING_2D,&texture);
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING,&draw);glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING,&read);
        glGenTextures(1,&r->enhanced_packed_texture);glBindTexture(GL_TEXTURE_2D,r->enhanced_packed_texture);
        glTexStorage2D(GL_TEXTURE_2D,1,GL_RGBA8,3840,2160);
        glGenFramebuffers(1,&r->enhanced_packed_fbo);glBindFramebuffer(GL_FRAMEBUFFER,r->enhanced_packed_fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,r->enhanced_packed_texture,0);
        ok=glCheckFramebufferStatus(GL_FRAMEBUFFER)==GL_FRAMEBUFFER_COMPLETE;
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER,draw);glBindFramebuffer(GL_READ_FRAMEBUFFER,read);
        glBindTexture(GL_TEXTURE_2D,texture);
    }
    if(ok && r->ai_enhanced_prepack && !r->ai_enhanced_packed){
        r->ai_enhanced_packed=pl_opengl_wrap(r->gpu,pl_opengl_wrap_params(
            .texture=r->enhanced_packed_texture,.width=width,.height=height,.iformat=GL_RGBA8));
        ok=r->ai_enhanced_packed!=NULL;
    }
    r->dv.program=r->enhanced_program;
    if(!ok || glGetError()!=GL_NO_ERROR){
        dve_release_images(r);dv_release(r);return false;
    }
    return true;
}
static bool ai_pack_output(const struct dvbridge_renderer *r)
{
    /* Deferred GUI composition consumes the retained PQ, not this scratch carrier. */
    return r->ai_enhanced_prepack &&
        (!r->overlay_visible || r->dv.enhanced_overlay || r->dv.ai_direct_target);
}
static bool dve_clear_rows(unsigned framebuffer,unsigned first,unsigned end)
{
    if(!first && end==2160)return true;
    GLint read,draw,box[4];GLboolean mask[4],scissor=glIsEnabled(GL_SCISSOR_TEST);
    GLboolean discard=glIsEnabled(GL_RASTERIZER_DISCARD),dither=glIsEnabled(GL_DITHER);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING,&read);glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING,&draw);
    glGetIntegerv(GL_SCISSOR_BOX,box);glGetBooleanv(GL_COLOR_WRITEMASK,mask);
    glBindFramebuffer(GL_FRAMEBUFFER,framebuffer);
    glDisable(GL_RASTERIZER_DISCARD);glDisable(GL_DITHER);
    glEnable(GL_SCISSOR_TEST);glColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE);
    const float black[4]={128.0f/255,16.0f/255,0,1};
    if(first){glScissor(0,0,3840,first);glClearBufferfv(GL_COLOR,0,black);}
    if(end<2160){glScissor(0,end,3840,2160-end);glClearBufferfv(GL_COLOR,0,black);}
    glColorMask(mask[0],mask[1],mask[2],mask[3]);glScissor(box[0],box[1],box[2],box[3]);
    if(!scissor)glDisable(GL_SCISSOR_TEST);
    if(discard)glEnable(GL_RASTERIZER_DISCARD);
    if(dither)glEnable(GL_DITHER);
    glBindFramebuffer(GL_READ_FRAMEBUFFER,read);glBindFramebuffer(GL_DRAW_FRAMEBUFFER,draw);
    return glGetError()==GL_NO_ERROR;
}
static bool dve_run(struct dvbridge_renderer *r,const struct cb1_dv_enhanced_plan *p,
    pl_tex texture,const unsigned margins[4])
{
    bool skip_image=r->reuse_authored_storage && r->enhanced_authored && r->enhanced_skip_aux;
    if(!texture || (!r->enhanced_rgb && !skip_image) || p->status!=CB1_DVE_READY)return false;
    /* Reuse the calibrated transfer tables; unsupported GPUs keep analytic PQ. */
    bool pq_lookup=r->enhanced_pq_lookup;
    struct dvbridge_dv_slot *s=&r->dv;
    unsigned w=texture->params.w,h=texture->params.h;
    bool quad=s->ai_source && r->ai_enhanced_prepack;
    unsigned content_width=quad?3840:w,content_height=quad?2160:h;
    if(margins[0]+margins[1]>=content_width || margins[2]+margins[3]>=content_height)return false;
    unsigned first=0,end=h;
    unsigned packed_y=r->enhanced_placed_y>=0?(unsigned)r->enhanced_placed_y:0;
    if(r->enhanced_authored_curve && r->enhanced_skip_aux){
        first=margins[2];end=h-margins[3];
        if(s->enhanced_overlay){
            first=fmin(first,fmax(0,floor(s->overlay.rect[1])));
            end=fmax(end,fmin(h,ceil(s->overlay.rect[3])));
        }
        if(!dve_clear_rows(r->enhanced_packed_fbo,first+packed_y,end+packed_y))return false;
    }
    s->groups=(content_width-margins[0]-margins[1])*(content_height-margins[2]-margins[3]);
    GLint program,active,binding,sampler,generic,indexed[3],image[2][6];GLint64 offsets[3],sizes[3];
    glGetIntegerv(GL_CURRENT_PROGRAM,&program);glGetIntegerv(GL_ACTIVE_TEXTURE,&active);
    GLint lut_bindings[2],lut_samplers[2];
    if(pq_lookup)for(unsigned i=0;i<2;i++){
        glActiveTexture(GL_TEXTURE1+i);glGetIntegerv(GL_TEXTURE_BINDING_2D,&lut_bindings[i]);
        glGetIntegerv(GL_SAMPLER_BINDING,&lut_samplers[i]);
        glBindTexture(GL_TEXTURE_2D,pl_opengl_unwrap(r->gpu,r->processing.pq_texture[i],NULL,NULL,NULL));
        glBindSampler(1+i,s->sampler);
    }
    if(pq_lookup){
        glSamplerParameteri(s->sampler,GL_TEXTURE_MIN_FILTER,GL_LINEAR);
        glSamplerParameteri(s->sampler,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
    }
    GLint gui_bindings[3],gui_samplers[3];
    bool prepack=r->enhanced_prepack;
    if(prepack){
        const struct dvbridge_native_overlay *o=&s->overlay;
        pl_tex textures[]={o->texture,o->degamma,o->pq};
        for(unsigned i=0;i<3;i++){
            glActiveTexture(GL_TEXTURE3+i);glGetIntegerv(GL_TEXTURE_BINDING_2D,&gui_bindings[i]);
            glGetIntegerv(GL_SAMPLER_BINDING,&gui_samplers[i]);
            glBindTexture(GL_TEXTURE_2D,s->enhanced_overlay?pl_opengl_unwrap(r->gpu,textures[i],NULL,NULL,NULL):0);
            glBindSampler(3+i,s->sampler);
        }
        glSamplerParameteri(s->sampler,GL_TEXTURE_MIN_FILTER,GL_LINEAR);
        glSamplerParameteri(s->sampler,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
    }
    glActiveTexture(GL_TEXTURE0);glGetIntegerv(GL_TEXTURE_BINDING_2D,&binding);glGetIntegerv(GL_SAMPLER_BINDING,&sampler);
    glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING,&generic);
    const GLenum queries[]={GL_IMAGE_BINDING_NAME,GL_IMAGE_BINDING_LEVEL,GL_IMAGE_BINDING_LAYERED,
        GL_IMAGE_BINDING_LAYER,GL_IMAGE_BINDING_ACCESS,GL_IMAGE_BINDING_FORMAT};
    for(unsigned unit=0;unit<(prepack?2:1);unit++)
        for(unsigned i=0;i<6;i++)glGetIntegeri_v(queries[i],unit,&image[unit][i]);
    for(unsigned i=0;i<3;i++){
        glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING,i,&indexed[i]);
        glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START,i,&offsets[i]);
        glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE,i,&sizes[i]);
    }
    GLuint shader=r->enhanced_program;glUseProgram(shader);
    if(s->reference_adaptive)
        glUniform1i(glGetUniformLocation(shader,"compact_input"),compact_reference_format(texture->params.format));
    glBindTexture(GL_TEXTURE_2D,pl_opengl_unwrap(r->gpu,texture,NULL,NULL,NULL));glBindSampler(0,s->sampler);
    if(s->ai_source && r->ai_enhanced_prepack){
        glSamplerParameteri(s->sampler,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
        glSamplerParameteri(s->sampler,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
    }
    if(!r->ai_enhanced_fused && !skip_image)
        glBindImageTexture(0,pl_opengl_unwrap(r->gpu,r->enhanced_rgb,NULL,NULL,NULL),0,GL_FALSE,0,GL_WRITE_ONLY,GL_RGBA32F);
    if(prepack){
        glBindImageTexture(1,r->enhanced_packed_texture,0,GL_FALSE,0,GL_WRITE_ONLY,GL_RGBA8);
        glUniform1i(glGetUniformLocation(shader,"gui_visible"),s->enhanced_overlay);
        glUniform1i(glGetUniformLocation(shader,"gui_is_pq"),s->overlay.input_pq);
        glUniform4fv(glGetUniformLocation(shader,"gui_rect"),1,s->overlay.rect);
    }
    glUniform4ui(glGetUniformLocation(shader,"area"),margins[0],margins[2],w-margins[1],h-margins[3]);
    glUniform1ui(glGetUniformLocation(shader,"width"),w);
    glUniform1ui(glGetUniformLocation(shader,"origin_y"),first);
    if(prepack)glUniform1ui(glGetUniformLocation(shader,"packed_y"),packed_y);
    glUniform1f(glGetUniformLocation(shader,"display_peak"),p->target);
    glUniform2f(glGetUniformLocation(shader,"bounds"),p->master,p->envelope);
    if(r->enhanced_linear)
        glUniform1i(glGetUniformLocation(shader,"source_bound_alpha"),s->source_bound_alpha);
    float curve[257],color[67],matrix[9];
    for(unsigned i=0;i<257;i++)curve[i]=p->extra[i];
    bool color_guidance=false,hue_guidance=false;
    for(unsigned i=0;i<67;i++){color[i]=p->color[i];color_guidance|=color[i]!=0;hue_guidance|=i>=2 && color[i]!=0;}
    pl_matrix3x3 lms=pl_ipt_rgb2lms(pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020));
    for(unsigned i=0;i<3;i++)for(unsigned j=0;j<3;j++)matrix[j*3+i]=lms.m[i][j];
    glUniform1fv(glGetUniformLocation(shader,"extra"),257,curve);
    glUniform1fv(glGetUniformLocation(shader,"colors"),67,color);
    glUniform1i(glGetUniformLocation(shader,"color_guidance"),color_guidance);
    glUniform1i(glGetUniformLocation(shader,"hue_guidance"),hue_guidance);
    glUniform1f(glGetUniformLocation(shader,"master_pq"),dv_ideal_pq(p->master));
    glUniformMatrix3fv(glGetUniformLocation(shader,"lms"),1,GL_FALSE,matrix);
    const struct dvbridge_identity *id=&s->output.value.identity;
    glUniform2ui(glGetUniformLocation(shader,"stream_id"),id->stream,id->stream>>32);
    glUniform2ui(glGetUniformLocation(shader,"picture_id"),id->picture,id->picture>>32);
    glUniform2ui(glGetUniformLocation(shader,"revision_id"),id->revision,id->revision>>32);
    GLenum setup_error=glGetError();
    {
        unsigned count=w*(end-first),pass=0,input=1,output=0;
        while(count){
            unsigned tile=dve_group_lanes(r->enhanced_analytic_pq)*(pass?1:8);
            unsigned dispatch=(count+tile-1)/tile;
            glBindBufferBase(GL_SHADER_STORAGE_BUFFER,0,s->buffers[input]);
            glBindBufferBase(GL_SHADER_STORAGE_BUFFER,1,s->buffers[output]);
            glBindBufferBase(GL_SHADER_STORAGE_BUFFER,2,s->buffers[2]);
            glUniform1ui(glGetUniformLocation(shader,"count"),count);
            glUniform1ui(glGetUniformLocation(shader,"pass"),pass);
            glUniform1ui(glGetUniformLocation(shader,"final_pass"),dispatch==1);
            glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT|GL_TEXTURE_FETCH_BARRIER_BIT);
            glDispatchCompute(dispatch,1,1);
            if(dispatch==1)break;
            count=dispatch;pass=1;unsigned swap=input;input=output;output=swap;
        }
    }
    glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT|GL_CLIENT_MAPPED_BUFFER_BARRIER_BIT_EXT|
        GL_TEXTURE_FETCH_BARRIER_BIT|GL_SHADER_IMAGE_ACCESS_BARRIER_BIT|GL_FRAMEBUFFER_BARRIER_BIT);
    GLenum dispatch_error=glGetError();
    bool ok=setup_error==GL_NO_ERROR && dispatch_error==GL_NO_ERROR;
    for(unsigned i=0;i<3;i++){
        if(indexed[i] && sizes[i])glBindBufferRange(GL_SHADER_STORAGE_BUFFER,i,indexed[i],offsets[i],sizes[i]);
        else glBindBufferBase(GL_SHADER_STORAGE_BUFFER,i,indexed[i]);
    }
    for(unsigned unit=0;unit<(prepack?2:1);unit++)
        glBindImageTexture(unit,image[unit][0],image[unit][1],image[unit][2],image[unit][3],image[unit][4],image[unit][5]);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER,generic);glUseProgram(program);
    if(pq_lookup)for(unsigned i=0;i<2;i++){
        glActiveTexture(GL_TEXTURE1+i);glBindTexture(GL_TEXTURE_2D,lut_bindings[i]);glBindSampler(1+i,lut_samplers[i]);
    }
    if(prepack)for(unsigned i=0;i<3;i++){
        glActiveTexture(GL_TEXTURE3+i);glBindTexture(GL_TEXTURE_2D,gui_bindings[i]);glBindSampler(3+i,gui_samplers[i]);
    }
    glActiveTexture(GL_TEXTURE0);
    glBindSampler(0,sampler);glBindTexture(GL_TEXTURE_2D,binding);glActiveTexture(active);
    s->prepacked=prepack || (s->ai_source && r->ai_enhanced_fused && ai_pack_output(r));
    return dv_last_use(r) && ok && glGetError()==GL_NO_ERROR;
}

/* Scalar-only replay of a constant endpoint's prescribed FP32 tree.
 * At most three levels, two 128-lane tiles per level. No image/pixel input. */
static float dv_constant_tile(float common,float tail,unsigned count)
{
    float values[128]={0};
    for(unsigned i=0;i<count;i++)values[i]=common;
    values[count-1]=tail;
    for(unsigned stride=1;stride<128;stride*=2)
        for(unsigned i=0;i<128;i+=2*stride)values[i]=(float)(values[i]+values[i+stride]);
    return values[0];
}
static float dv_constant_sum(float common,unsigned count)
{
    float tail=common;
    for(;;){
        tail=dv_constant_tile(common,tail,count%128?count%128:128);
        common=dv_constant_tile(common,common,128);
        count=(count+127)/128;
        if(count==1)return tail;
    }
}
static bool master_curve_ipt(const struct dvbridge_dv_slot *s)
{
    return s->reference_curve && s->output.value.policy.mode==DVBRIDGE_MODE_MASTER_REFERENCE &&
        s->output.value.policy.master_ipt;
}

/* The metadata sent for a canonical IPT carrier is generated afresh. The
 * serializer's input contract is an admitted canonical YCbCr description. */
static void canonical_source_metadata(AVDOVIMetadata *m)
{
    av_dovi_get_header(m)->vdr_bit_depth=12;
    AVDOVIColorMetadata *c=av_dovi_get_color(m);
    c->signal_bit_depth=12;c->signal_full_range_flag=1;c->source_diagonal=42;
    c->signal_color_space=0;c->signal_chroma_format=0;
    c->signal_eotf=65535;c->signal_eotf_param0=c->signal_eotf_param1=c->signal_eotf_param2=0;
    c->ycc_to_rgb_offset[0]=(AVRational){1,16};
    c->ycc_to_rgb_offset[1]=c->ycc_to_rgb_offset[2]=(AVRational){1,2};
    for(int i=0;i<9;i++){
        c->ycc_to_rgb_matrix[i]=(AVRational){dvbridge_output_ycc[i],8192};
        c->rgb_to_lms_matrix[i]=(AVRational){dvbridge_output_lms[i],16384};
    }
}

static bool reference_adaptive_original(struct dvbridge_renderer *r);

static uint16_t reference_metadata_ceiling(const struct dvbridge_curve_config *curve,
    struct pl_cb1_hdr_mapping base)
{
    const bool bounded=base.mode==PL_CB1_BASE_HDR || base.mode==PL_CB1_BASE_ST2094_10 ||
        (pl_cb1_dynamic_mapping(base.mode) && pl_cb1_mapping_limits_output(base));
    if(!curve->adjust_dv_metadata || !bounded || !pl_cb1_hdr_mapping_active(base) ||
       curve->num_points || pl_cb1_processing_active(&curve->processing) || base.target_peak>=10000)
        return 0;
    // The full-resolution UNORM16 carrier and the L1 reduction round differently.
    const double pq=dv_ideal_pq(base.target_peak);
    const double carrier=ceil(4095*fmin(1.0,pq+0.5/65535.0));
    const double compact=round(pq*65535.0)/65535.0;
    const uint16_t l1=dv_wire_code(floor(fmax(pq,compact)*100000+.5)/100000);
    return (uint16_t)fmax(carrier,l1);
}

static bool reference_ceiling_refused(const struct dvbridge_renderer *r)
{
    const struct dvbridge_dv_slot *s=&r->dv;
    const struct dvbridge_dv_policy_snapshot *v=&s->output.value,*prior=&r->dv_committed;
    return s->reference_ceiling && r->dv_has_committed &&
        r->reference_ceiling_receipt.ceiling==s->reference_ceiling &&
        r->reference_ceiling_receipt.profile==s->reference_profile_id &&
        r->reference_ceiling_receipt.revision==s->reference_profile_revision &&
        prior->identity.stream==v->identity.stream && prior->policy.mode==v->policy.mode &&
        prior->policy.master_ipt==v->policy.master_ipt && prior->source_pq[1]==4095;
}

static bool dv_derive(struct dvbridge_renderer *r,const uint32_t record[12])
{
    struct dvbridge_dv_slot *s=&r->dv;struct dvbridge_dv_policy_snapshot *v=&s->output.value;
    if(record[3]!=s->groups || !record[3] || record[3]>2073600 || record[10]!=1 ||
       record[11]>1 || (record[11] && !s->reference_ceiling) ||
       ((uint64_t)record[4]|(uint64_t)record[5]<<32)!=v->identity.stream ||
       ((uint64_t)record[6]|(uint64_t)record[7]<<32)!=v->identity.picture ||
       ((uint64_t)record[8]|(uint64_t)record[9]<<32)!=v->identity.revision)return false;
    float raw[3];memcpy(raw,record,sizeof(raw));
    double stats[3]={raw[0],(double)raw[1]/record[3],raw[2]};
    if(!isfinite(stats[0]) || !isfinite(stats[1]) || !isfinite(stats[2]) ||
       stats[0]<0 || stats[2]>1 || stats[0]>stats[2])return false;
    if(raw[0]==raw[2]){
        if(raw[1]!=dv_constant_sum(raw[0],record[3]) || fabs(stats[1]-stats[0])>1e-6)return false;
        stats[1]=stats[0];
    }else{
        if(raw[1]<dv_constant_sum(raw[0],record[3]) ||
           raw[1]>dv_constant_sum(raw[2],record[3]))return false;
        stats[1]=fmin(stats[2],fmax(stats[0],stats[1]));
    }
    if(s->reference_adaptive)
        return reference_adaptive_original(r);
    v->raw_statistics[0]=raw[0];v->raw_statistics[1]=(double)raw[1]/record[3];v->raw_statistics[2]=raw[2];
    v->raw_sum=raw[1];v->sample_count=record[3];
    for(unsigned i=0;i<3;i++)v->statistics[i]=floor(stats[i]*100000+.5)/100000;
    if(v->statistics[0]>v->statistics[1] || v->statistics[1]>v->statistics[2])return false;
    v->l1[0]=dv_wire_code(v->statistics[0]);v->l1[1]=dv_wire_code(v->statistics[2]);v->l1[2]=dv_wire_code(v->statistics[1]);
    v->source_pq[1]=dv_wire_code(dv_ideal_pq(v->nominal_max_nits));
    if(s->reference_ceiling && !record[11] && v->l1[1]<=s->reference_ceiling && !reference_ceiling_refused(r))
        v->source_pq[1]=s->reference_ceiling;
    s->output_metadata=av_dovi_metadata_alloc(&s->output_bytes);if(!s->output_metadata)return false;
    AVDOVIMetadata *m=s->output_metadata;m->num_ext_blocks=2;
    av_dovi_get_header(m)->disable_residual_flag=1;
    AVDOVIColorMetadata *c=av_dovi_get_color(m);c->signal_eotf=65535;c->source_max_pq=v->source_pq[1];
    c->scene_refresh_flag=av_dovi_get_color((const AVDOVIMetadata *)s->source_metadata)->scene_refresh_flag;
    AVDOVIDmData *l1=av_dovi_get_ext(m,0),*l5=av_dovi_get_ext(m,1);l1->level=1;l5->level=5;
    l1->l1.min_pq=v->l1[0];l1->l1.max_pq=v->l1[1];l1->l1.avg_pq=v->l1[2];
    const unsigned *wire=output_area(&v->geometry,v->margins);
    l5->l5.left_offset=wire[0];l5->l5.right_offset=wire[1];
    l5->l5.top_offset=wire[2];l5->l5.bottom_offset=wire[3];
    bool force=!r->dv_has_committed || r->dv_committed.identity.stream!=v->identity.stream ||
        r->dv_committed.identity.revision!=v->identity.revision || r->dv_committed.output_generation!=v->output_generation ||
        r->dv_committed.source_pq[1]!=v->source_pq[1];
    if(master_curve_ipt(s))canonical_source_metadata(m);
    r->pending=(master_curve_ipt(s)?dvbridge_prepare_ipt_output:dvbridge_prepare_output)(
        r->context,m,s->output_bytes,s->pts,carrier_geometry(v->geometry),v->fel_reconstructed,force);
    if(!r->pending)return false;
    s->output.output_metadata=m;s->output.bytes=s->output_bytes;s->output.candidate=r->pending;
    return true;
}

void dvbridge_render_dv_policy_cancel(struct dvbridge_renderer *r)
{
    if(!r)return;
    clear_reference_cache(r);
    r->dv.ordered_handoff=false;
    if(r->dv.active){r->dv.retiring=true;r->dv.ready=false;}
    r->ready=false;
    memset(&r->dv.output,0,sizeof(r->dv.output));
    r->sdr_l1_pending=(struct cb1_sdr_l1_history){0};
    dvbridge_candidate_destroy(r->pending);r->pending=NULL;
}

int dvbridge_adaptive_placed_rows(struct dvbridge_geometry geometry)
{
    float crop[4],dest[4];
    int width,height;
    if(geometry.source_width!=3840 || geometry.source_height>=2160 ||
       !dvbridge_geometry_raster(geometry,&width,&height) || width!=3840 || height!=2160 ||
       !dvbridge_geometry_source(geometry,crop) || crop[0] || crop[1] ||
       crop[2]!=width || crop[3]!=geometry.source_height ||
       !dvbridge_geometry_destination(geometry,dest) || dest[0] || dest[2]!=width ||
       dest[1]!=floorf(dest[1]) || dest[3]-dest[1]!=geometry.source_height)
        return -1;
    return (int)dest[1];
}

static enum dvbridge_dv_policy_status dv_policy_prepare(struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy,const struct dvbridge_identity *id,const struct pl_frame *source,
    const void *metadata,size_t bytes,double pts,double el_pts,struct dvbridge_geometry geometry,
    pl_tex packed,bool flip,const struct dvbridge_native_overlay *overlay)
{
    if(!r)return DVBRIDGE_DV_FAILED;
    r->l2_trims_disabled=false;
    dvbridge_renderer_set_cmv40(r,NULL);r->cmv40_status=CB1_CMV40_OFF;
    if(r->dv.active){dvbridge_render_dv_policy_cancel(r);return r->dv.quarantined?DVBRIDGE_DV_FAILED:DVBRIDGE_DV_BUSY;}
    dvbridge_render_policy_cancel(r);
    if(!r->owner)return DVBRIDGE_DV_UNSUPPORTED;
    if(!policy || !id || policy->mode!=DVBRIDGE_MODE_ENHANCED_DV || id->revision!=policy->revision ||
       !isfinite(pts) || !isfinite(el_pts) || !source || source->num_overlays ||
       (source->enhancement_layer && source->enhancement_layer->num_overlays))return DVBRIDGE_DV_FAILED;
    unsigned margins[4];struct dvbridge_color color;struct pl_color_space nominal;
    struct dvbridge_creative_plan creative;
    struct cb1_dv_enhanced_source guidance;
    if(!dvbridge_frame_area(margins,metadata,bytes,geometry) ||
       !dvbridge_map_color(&color,metadata,bytes,source->enhancement_layer && pts==el_pts) ||
       !dvbridge_creative_prepare_enhanced(&creative,&guidance,metadata,bytes,policy))return DVBRIDGE_DV_FAILED;
    if(!configure_target(r,geometry))return DVBRIDGE_DV_FAILED;
    struct cb1_dv_enhanced_plan plan;
    bool guided=policy->adaptive!=DVBRIDGE_ADAPTIVE_A;
    enum cb1_dv_enhanced_status status=cb1_dv_enhanced_build(&plan,&guidance,policy);
    if(status==CB1_DVE_INVALID)return DVBRIDGE_DV_FAILED;
    bool reset=!r->enhanced_has_committed || r->enhanced_stream!=id->stream ||
        r->dv_committed.policy.mode!=policy->mode || pts<r->enhanced_pts || pts-r->enhanced_pts>1;
    cb1_dv_enhanced_transition(&plan,&r->enhanced_committed,pts-r->enhanced_pts,reset);
    bool pixels=plan.status==CB1_DVE_READY;
    r->enhanced_linear=pixels && (guided ||
        (geometry.source_width==3840 && geometry.source_height==2160 &&
         !geometry.x && !geometry.y && geometry.width==3840 && geometry.height==2160));
    r->enhanced_authored=pixels;
    r->enhanced_authored_curve=pixels;
    r->enhanced_skip_aux=r->enhanced_authored_curve && packed && !overlay && !r->overlay_visible &&
        (r->enhanced_linear || guided);
    struct dvbridge_geometry reconstruction=geometry;
    memcpy(r->enhanced_margins,margins,sizeof(margins));
    bool native_grid=pixels && (guided || r->spatial_fit) &&
        geometry.source_width<=3840 && geometry.source_height<=2160 &&
        (r->spatial_fit || geometry.source_width<3840 || geometry.source_height<2160);
    if(native_grid){
        reconstruction=source_geometry(geometry);
        if(!dvbridge_frame_area(r->enhanced_margins,metadata,bytes,reconstruction))return DVBRIDGE_DV_FAILED;
    }
    unsigned reconstruction_width=native_grid?geometry.source_width:3840;
    unsigned reconstruction_height=native_grid?geometry.source_height:2160;
    if(r->enhanced_linear && (policy->adaptive==DVBRIDGE_ADAPTIVE_B_FP16 || native_grid)){
        int depth=policy->adaptive==DVBRIDGE_ADAPTIVE_B_FP16?16:32;
        pl_fmt fmt=dvbridge_adaptive_input_format(r->gpu,depth);
        if(!fmt || !pl_tex_recreate(r->gpu,&r->enhanced_input,
            pl_tex_params(.w=reconstruction_width,.h=reconstruction_height,.format=fmt,
                .renderable=true,.sampleable=true,.blit_dst=true)))
            return DVBRIDGE_DV_UNSUPPORTED;
    }else pl_tex_destroy(r->gpu,&r->enhanced_input);
    if(packed && !pixels && !r->fragment_quad)return DVBRIDGE_DV_UNSUPPORTED;
    bool fel=color.dovi.nlq_active && source->enhancement_layer && pts==el_pts;
    int placed_y=native_grid && r->enhanced_skip_aux?dvbridge_adaptive_placed_rows(geometry):-1;
    if(placed_y>=0 && (margins[0] || margins[1] ||
       margins[2]!=placed_y+r->enhanced_margins[2] ||
       margins[3]!=2160-placed_y-geometry.source_height+r->enhanced_margins[3]))placed_y=-1;
    bool full_fp16=policy->adaptive==DVBRIDGE_ADAPTIVE_B_FP16 &&
        geometry.source_width==3840 && geometry.source_height==2160;
    bool analytic_pq=pixels && r->enhanced_linear &&
        ((fel && !(r->authored_fel_lookup && full_fp16)) ||
         (r->authored_analytic_pq && ((placed_y>=0 && policy->adaptive==DVBRIDGE_ADAPTIVE_B_FP16) ||
                                     (full_fp16 && dvbridge_dv_profile5_transport(metadata)))));
    if(!(pixels?dve_allocate(r,reconstruction_width,reconstruction_height,false,analytic_pq,placed_y):
         dv_allocate_transport(r)))return DVBRIDGE_DV_UNSUPPORTED;
    struct dvbridge_dv_slot *s=&r->dv;
    s->enhanced_plan=plan;
    s->output_metadata=av_memdup(metadata,bytes);s->output_bytes=bytes;
    if(!s->output_metadata){dv_release(r);return DVBRIDGE_DV_FAILED;}
    bool force=!r->dv_has_committed || r->dv_committed.identity.stream!=id->stream ||
        r->dv_committed.identity.revision!=id->revision;
    bool ok=packed && !pixels ? render_packed_overlay(r,source,metadata,bytes,pts,el_pts,geometry,packed,flip,overlay,force,NULL,false,NULL) :
        render(r,source,metadata,bytes,pts,el_pts,reconstruction,NULL,false,NULL,NULL,NULL,force,NULL,pixels,NULL,false,NULL,NULL);
    ok=configure_target(r,geometry) && ok;
    s->active=true;s->pts=pts;s->final_fitted=!native_grid;
    if(!ok){dv_last_use(r);dvbridge_render_dv_policy_cancel(r);return DVBRIDGE_DV_FAILED;}
    if(!r->pending){dv_last_use(r);dvbridge_render_dv_policy_cancel(r);return DVBRIDGE_DV_FAILED;}
    if(native_grid){
        /* Native-size reconstruction never changes the final transport area. */
        struct dvbridge_candidate *output=dvbridge_prepare_output(r->context,metadata,bytes,pts,geometry,fel,force);
        if(!output){dv_last_use(r);dvbridge_render_dv_policy_cancel(r);return DVBRIDGE_DV_FAILED;}
        dvbridge_candidate_destroy(r->pending);r->pending=output;
    }
    const AVDOVIColorMetadata *c=av_dovi_get_color(metadata);
    const AVDOVIDmData *l1=av_dovi_find_level(metadata,1);
    enum pl_color_primaries prim=policy->tv.gamut==DVBRIDGE_GAMUT_BT709?PL_COLOR_PRIM_BT_709:
        policy->tv.gamut==DVBRIDGE_GAMUT_P3_D65?PL_COLOR_PRIM_DISPLAY_P3:PL_COLOR_PRIM_BT_2020;
    nominal=(struct pl_color_space){.primaries=prim,.transfer=PL_COLOR_TRC_LINEAR,
        .hdr={.min_luma=PL_COLOR_HDR_BLACK,.max_luma=policy->tv.peak_nits,.prim=*pl_raw_primaries_get(prim)}};
    s->output.value=(struct dvbridge_dv_policy_snapshot){.identity=*id,.policy=*policy,.source_cm_version=creative.cm4?40:29,
        .output_generation=DVBRIDGE_SOURCE_METADATA,.nominal_target=nominal,.container=r->reconstructed_color,
        .geometry=geometry,.nominal_max_nits=pixels?plan.envelope:policy->tv.peak_nits,.fel_reconstructed=fel,.creative=creative,
        .creative_edit={.status=DVBRIDGE_CREATIVE_NEUTRAL,.reason=DVBRIDGE_CREATIVE_NO_ANCHOR},
        .pixel_algorithm=guided?(policy->adaptive==DVBRIDGE_ADAPTIVE_B_FP16?
            "cb1-dve-guided-fp16-v1":"cb1-dve-guided-v1"):CB1_DVE_ALGORITHM,
        .expansion_reason=plan.reason,.guidance_family=guidance.family,
        .source_reference_nits=plan.master,.display_reference_nits=plan.target,
        .l1={l1?l1->l1.min_pq:0,l1?l1->l1.max_pq:0,l1?l1->l1.avg_pq:0},.source_pq={c->source_min_pq,c->source_max_pq}};
    memcpy(s->output.value.margins,margins,sizeof(margins));
    if(r->enhanced_linear)s->output.value.container=color.color;
    s->output.output_metadata=s->output_metadata;s->output.bytes=bytes;
    s->output.candidate=r->pending;s->output.intermediate=packed && !pixels?NULL:r->rgb;
    s->packed_target=pixels?NULL:packed;s->packed_flip=flip;
    s->enhanced_pixels=pixels;
    s->enhanced_overlay=overlay!=NULL;if(overlay)s->overlay=*overlay;
    r->policy_ready=false;
    if(pixels){
        if(!dve_run(r,&plan,r->enhanced_input?r->enhanced_input:r->rgb,r->enhanced_margins)){
            dv_last_use(r);dvbridge_render_dv_policy_cancel(r);return DVBRIDGE_DV_FAILED;
        }
        s->ready=r->ready=false;
        return DVBRIDGE_DV_PENDING;
    }
    if(!dv_last_use(r)){dvbridge_render_dv_policy_cancel(r);return DVBRIDGE_DV_FAILED;}
    s->ready=r->ready=true;
    return DVBRIDGE_DV_READY;
}

bool dvbridge_renderer_supports_reference_curve(struct dvbridge_renderer *r)
{
    return r && r->owner && dv_gpu_requirements(r->gpu) &&
        pl_find_fmt(r->gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_SAMPLEABLE) &&
        pl_find_fmt(r->gpu, PL_FMT_FLOAT, 1, 32, 32, PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR);
}

static bool reference_curve_planes(const struct pl_frame *frame)
{
    if (!frame || frame->num_planes < 1 || frame->num_planes > 4 || frame->rotation ||
        frame->num_overlays || frame->profile.len || frame->icc || frame->lut)
        return false;
    for (int i = 0; i < frame->num_planes; ++i)
        if (!frame->planes[i].texture || !frame->planes[i].texture->params.sampleable)
            return false;
    return true;
}

/* Detect invalid results before the UNORM render target can clamp them. */
static bool reference_curve_validity(pl_shader sh,bool authored)
{
    return pl_shader_custom(sh,&(struct pl_custom_shader){.input=PL_SHADER_SIG_COLOR,
        .output=PL_SHADER_SIG_COLOR,
        /* UNORM preserves invalidity in alpha. Authored Adaptive handles
         * finite saturation as a source bound in the picture reduction. */
        .body=authored?
            "if(any(isnan(color.rgb))||any(isinf(color.rgb))||any(lessThan(color.rgb,vec3(0.0))))color=vec4(0.0);else color.a=1.0;\n":
            "if(any(isnan(color.rgb))||any(isinf(color.rgb))||any(lessThan(color.rgb,vec3(0.0)))||any(greaterThan(color.rgb,vec3(1.0))))color=vec4(0.0);else color.a=1.0;\n",
        .description="Validate normalized PQ before storage"});
}

static struct pl_hook_res reference_curve_guard(void *priv,const struct pl_hook_params *p)
{
    const struct dvbridge_dv_slot *s=priv;
    return (struct pl_hook_res){.failed=!reference_curve_validity(p->sh,s->reference_adaptive),.output=PL_HOOK_SIG_NONE};
}

struct master_curve_render {
    bool compact,authored;
    struct pl_dovi_metadata dovi;
    unsigned depth;
    pl_shader_obj *state;
    const struct pl_cb1_luminance_curve *curve;
    pl_buf studio_peak;
    struct pl_color_space pq;
    float area[4];
    bool rendered;
};

static struct pl_hook_res master_curve_map(void *priv,const struct pl_hook_params *p)
{
    struct master_curve_render *render=priv;
    const struct pl_shader_var area={.var=pl_var_vec4("master_curve_area"),.data=render->area,.dynamic=true};
    if(!pl_shader_custom(p->sh,&(struct pl_custom_shader){.input=PL_SHADER_SIG_COLOR,
            .output=PL_SHADER_SIG_COLOR,.variables=&area,.num_variables=1,
            .body="vec2 pos=gl_FragCoord.xy;\n"
                  "if(any(lessThan(pos,master_curve_area.xy)) || any(greaterThanEqual(pos,master_curve_area.zw)))"
                  "return vec4(0.0,0.0,0.0,1.0);\n",
            .description="Master regrade active picture"}) ||
       !decode_master_codes(p->sh,&render->dovi,render->depth))
        return (struct pl_hook_res){.failed=true};
    struct pl_color_map_params params=pl_color_map_default_params;
    params.metadata=PL_HDR_METADATA_HDR10;
    params.gamut_expansion=false;
    params.force_tone_mapping_lut=true;
    params.cb1_fp32_tone_lut=true;
    params.lut_size=4096;
    // The output hook can run before the shader knows its size. Scope cells
    // need the active picture bounds even when the frame has no borders.
    const float *scope_area = render->studio_peak &&
        render->studio_peak->params.size == PL_CB1_SCOPE_WORDS * sizeof(uint32_t) ? render->area : NULL;
    pl_shader_color_map_cb1_curve_peak(p->sh,&params,pl_color_map_args(
        .src=render->pq,.dst=render->pq,.prelinearized=true,.state=render->state),render->curve,render->studio_peak,scope_area);
    if(render->compact && !reference_curve_validity(p->sh,render->authored))
        return (struct pl_hook_res){.failed=true};
    render->rendered=true;
    return (struct pl_hook_res){.output=PL_HOOK_SIG_NONE};
}

static bool render_master_curve(struct dvbridge_renderer *r,const struct pl_frame *source,
    const void *metadata,size_t bytes,double pts,double el_pts,struct dvbridge_geometry g,
    const struct dvbridge_color *mapped,const struct pl_color_space *pq,
    const struct pl_cb1_luminance_curve *curve,const unsigned margins[4],
    const struct cb1_master_el_source *el_source)
{
    pl_tex target=r->rgb;
    const bool placed=g.x || g.y || g.width!=target->params.w || g.height!=target->params.h;
    if(placed){
        if(!pl_tex_recreate(r->gpu,&r->native_picture,pl_tex_params(.w=g.source_width,.h=g.source_height,
            .format=target->params.format,.sampleable=true,.renderable=true,.blit_src=true)))return false;
        target=r->native_picture;
    }
    const int left=(int)margins[0]-g.x,top=(int)margins[2]-g.y;
    const int right=r->rgb->params.w-(int)margins[1]-g.x,bottom=r->rgb->params.h-(int)margins[3]-g.y;
    if(left<0||top<0||right>target->params.w||bottom>target->params.h||left>=right||top>=bottom)return false;
    struct master_curve_render render={.compact=compact_reference_format(target->params.format),
        .authored=r->dv.reference_adaptive,.dovi=mapped->dovi,.depth=av_dovi_get_header(metadata)->vdr_bit_depth,
        .state=&r->creative_state,.curve=curve,.studio_peak=r->studio_peak,.pq=*pq,.area={left,top,right,bottom}};
    const struct pl_hook hook={.stages=PL_HOOK_OUTPUT,.input=PL_HOOK_SIG_COLOR,
        .priv=&render,.hook=master_curve_map,.signature=0x434231444d435631ULL};
    const int rows[]={top,bottom};
    enum cb1_master_status status=cb1_master_reconstruct_regrade_filtered(r->renderer,source,metadata,bytes,pts,el_pts,target,&hook,rows,el_source);
    if (r->studio_scope_active) {
        const struct pl_render_errors errors = pl_renderer_get_errors(r->renderer);
        if ((status != CB1_MASTER_READY || !render.rendered || errors.errors ||
             errors.num_disabled_hooks) && retire_failed_studio_peak(r)) {
            render.studio_peak = NULL;
            render.rendered = false;
            status = cb1_master_reconstruct_regrade_filtered(r->renderer,source,metadata,bytes,
                pts,el_pts,target,&hook,rows,el_source);
        }
    }
    struct pl_cb1_luminance_curve fallback;
    if (curve && curve->dynamic_peak) {
        const struct pl_render_errors errors=pl_renderer_get_errors(r->renderer);
        if ((status!=CB1_MASTER_READY || !render.rendered || errors.errors || errors.num_disabled_hooks) && retire_dynamic_peak(r)) {
            fallback=dynamic_fallback(curve);
            render.curve=&fallback;
            render.rendered=false;
            status=cb1_master_reconstruct_regrade_filtered(r->renderer,source,metadata,bytes,pts,el_pts,target,&hook,rows,el_source);
        }
    }
    if (render.studio_peak) {
        const struct pl_render_errors errors=pl_renderer_get_errors(r->renderer);
        if ((status!=CB1_MASTER_READY || !render.rendered || errors.errors || errors.num_disabled_hooks) && retire_failed_studio_peak(r)) {
            render.studio_peak=NULL;render.rendered=false;
            status=cb1_master_reconstruct_regrade_filtered(r->renderer,source,metadata,bytes,pts,el_pts,target,&hook,rows,el_source);
        }
    }
    if(status!=CB1_MASTER_READY || !render.rendered)return false;
    if(placed){
        pl_tex_clear(r->gpu,r->rgb,(float[4]){0,0,0,1});
        pl_tex_blit(r->gpu,pl_tex_blit_params(.src=target,.dst=r->rgb,
            .src_rc={.x1=g.width,.y1=g.height},
            .dst_rc={.x0=g.x,.y0=g.y,.x1=g.x+g.width,.y1=g.y+g.height}));
    }
    return true;
}

enum { REFERENCE_CURVE_WIDTH=3840, REFERENCE_CURVE_HEIGHT=2160 };

bool dvbridge_reference_curve_geometry_supported(enum dvbridge_mode mode,struct dvbridge_geometry g)
{
    int width,height;
    if ((mode!=DVBRIDGE_MODE_STANDARD && !dvbridge_mode_native_reference(mode)) ||
        !dvbridge_geometry_raster(g,&width,&height) || width!=REFERENCE_CURVE_WIDTH ||
        height!=REFERENCE_CURVE_HEIGHT ||
        g.width!=g.source_width || g.height!=g.source_height ||
        g.x<0 || g.x>width || g.width>width-g.x ||
        g.y<0 || g.y>height || g.height>height-g.y)
        return false;
    if (mode==DVBRIDGE_MODE_MASTER_REFERENCE &&
        (g.x || g.y || g.width!=width || g.height!=height))
        return false;
    float crop[4],dest[4];
    return dvbridge_geometry_source(g,crop) && dvbridge_geometry_destination(g,dest) &&
        crop[0]==0 && crop[1]==0 && crop[2]==g.source_width && crop[3]==g.source_height &&
        dest[0]==g.x && dest[1]==g.y && dest[2]==g.x+g.width && dest[3]==g.y+g.height;
}

bool dvbridge_reference_curve_mapping_supported(const void *metadata, size_t bytes,
    const struct dvbridge_curve_config *curve)
{
    if (!curve) return false;
    const unsigned mapping = pl_cb1_processing_value(&curve->processing,PL_CB1_TWEAK_MAPPING);
    if (!mapping) return true;
    if (!dvbridge_metadata_bounds(metadata,bytes)) return false;
    const float mastering_peak = dvbridge_authored_mastering_peak(metadata);
    const float creative_target = curve->processing_target_nits ?
        curve->processing_target_nits : curve->target_nits;
    float ignored;
    return !curve->num_points && mastering_peak &&
        pl_cb1_processing_map(mapping,0,mastering_peak,creative_target,curve->sdr_white_nits,&ignored);
}

static AVDOVIMetadata *dve_clone_with_area(const AVDOVIMetadata *source, size_t *bytes,
    const unsigned margins[4])
{
    AVDOVIMetadata *m=av_dovi_metadata_alloc(bytes);
    if(!m)return NULL;
    *av_dovi_get_header(m)=*av_dovi_get_header(source);
    *av_dovi_get_mapping(m)=*av_dovi_get_mapping(source);
    *av_dovi_get_color(m)=*av_dovi_get_color(source);
    m->num_ext_blocks=source->num_ext_blocks;
    for(int i=0;i<m->num_ext_blocks;i++)
        *av_dovi_get_ext(m,i)=*av_dovi_get_ext(source,i);
    AVDOVIDmData *l5=(AVDOVIDmData *)av_dovi_find_level(m,5);
    if(!l5){
        if(m->num_ext_blocks>=AV_DOVI_MAX_EXT_BLOCKS){av_free(m);return NULL;}
        l5=av_dovi_get_ext(m,m->num_ext_blocks++);*l5=(AVDOVIDmData){.level=5};
    }
    l5->l5.left_offset=margins[0];l5->l5.right_offset=margins[1];
    l5->l5.top_offset=margins[2];l5->l5.bottom_offset=margins[3];
    return m;
}

static bool reference_adaptive_plan(struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy, const struct dvbridge_identity *id,
    const void *metadata, size_t bytes, double pts, const struct dvbridge_curve_config *curve,
    struct cb1_dv_enhanced_plan *plan)
{
    if(!curve->adjust_dv_metadata || curve->hdr_mapping.mode!=PL_CB1_BASE_DYNAMIC_ADAPTIVE_HDR ||
       curve->num_points || pl_cb1_processing_active(&curve->processing) ||
       r->l2_trims_disabled || r->cmv40.mode || !dve_requirements(r->gpu))
        return false;

    const struct dvbridge_policy adaptive={
        .mode=DVBRIDGE_MODE_ENHANCED_DV, .adaptive=DVBRIDGE_ADAPTIVE_B_FP16,
        .tv={curve->hdr_mapping.target_peak,curve->adaptive_display.panel,curve->adaptive_display.gamut},
        .revision=curve->profile_revision,
    };
    struct dvbridge_creative_plan creative;
    struct cb1_dv_enhanced_source guidance;
    if(!dvbridge_creative_prepare_enhanced(&creative,&guidance,metadata,bytes,&adaptive) ||
       cb1_dv_enhanced_build(plan,&guidance,&adaptive)==CB1_DVE_INVALID)
        return false;
    const bool reset=!r->enhanced_has_committed || r->enhanced_stream!=id->stream ||
        r->dv_committed.policy.mode!=policy->mode || r->dv_committed.policy.master_ipt!=policy->master_ipt ||
        r->enhanced_profile_id!=curve->profile_id || r->enhanced_profile_revision!=curve->profile_revision ||
        pts<r->enhanced_pts || pts-r->enhanced_pts>1;
    cb1_dv_enhanced_transition(plan,&r->enhanced_committed,pts-r->enhanced_pts,reset);
    return true;
}

/* Return the unexpanded Reference picture and its authored metadata together. */
static bool reference_adaptive_original(struct dvbridge_renderer *r)
{
    struct dvbridge_dv_slot *s=&r->dv;
    struct dvbridge_dv_policy_snapshot *v=&s->output.value;
    size_t bytes;
    AVDOVIMetadata *m=dve_clone_with_area(s->source_metadata,&bytes,output_area(&v->geometry,v->margins));
    if(!m)return false;
    av_dovi_get_header(m)->disable_residual_flag=1;
    if(master_curve_ipt(s))canonical_source_metadata(m);
    struct dvbridge_candidate *candidate=(master_curve_ipt(s)?dvbridge_prepare_ipt_output:dvbridge_prepare_output)(
        r->context,m,bytes,s->pts,carrier_geometry(v->geometry),v->fel_reconstructed,
        !r->dv_has_committed || r->dv_committed.identity.stream!=v->identity.stream ||
        r->dv_committed.identity.revision!=v->identity.revision ||
        r->dv_committed.output_generation!=DVBRIDGE_SOURCE_METADATA);
    if(!candidate){av_free(m);return false;}
    dvbridge_candidate_destroy(r->pending);
    r->pending=candidate;
    s->output_metadata=m;
    s->output_bytes=bytes;
    s->output.output_metadata=m;
    s->output.bytes=s->output_bytes;
    s->output.candidate=candidate;
    s->output.intermediate=r->rgb;
    const AVDOVIColorMetadata *c=av_dovi_get_color(m);
    const AVDOVIDmData *l1=av_dovi_find_level(m,1);
    v->source_pq[0]=c->source_min_pq;v->source_pq[1]=c->source_max_pq;
    if(l1){v->l1[0]=l1->l1.min_pq;v->l1[1]=l1->l1.max_pq;v->l1[2]=l1->l1.avg_pq;}
    v->nominal_max_nits=pl_hdr_rescale(PL_HDR_PQ,PL_HDR_NITS,c->source_max_pq/4095.0);
    v->output_generation=DVBRIDGE_SOURCE_METADATA;
    v->analysis_model=NULL;
    v->measured=false;
    return true;
}

static enum dvbridge_dv_policy_status reference_curve_prepare(
    struct dvbridge_renderer *r, const struct dvbridge_policy *policy,
    const struct dvbridge_identity *id, const struct pl_frame *source,
    const void *metadata, size_t bytes, double pts, double el_pts,
    struct dvbridge_geometry g, const struct dvbridge_curve_config *curve,
    const struct dvbridge_identity *prior)
{
    if(r && !prior)clear_reference_cache(r);
    const bool master = policy && dvbridge_mode_native_reference(policy->mode);
    if (!r || !policy || !id || !id->stream || !id->picture || !id->revision ||
        id->revision != policy->revision || (!master && policy->mode != DVBRIDGE_MODE_STANDARD) ||
        dvbridge_policy_validate(policy) != DVBRIDGE_POLICY_VALID || !isfinite(pts) ||
        !dvbridge_curve_active(curve) ||
        curve->revision != id->revision || !curve->source_hdr || !curve->output_hdr10 ||
        !dvbridge_curve_controls_validate(curve) || curve->target_nits != 10000 || curve->black_nits ||
        (curve->gamut && curve->gamut != DVBRIDGE_GAMUT_BT2020) ||
        !reference_curve_planes(source))
        return DVBRIDGE_DV_FAILED;
    if (r->dv.active || r->dv.retiring || r->retired_packed.retiring)
        return r->dv.quarantined || r->retired_packed.quarantined ? DVBRIDGE_DV_FAILED : DVBRIDGE_DV_BUSY;
    if (!dvbridge_reference_curve_geometry_supported(policy->mode,g) ||
        source->crop.x0 || source->crop.y0 || source->crop.x1 != g.source_width ||
        source->crop.y1 != g.source_height)
        return DVBRIDGE_DV_UNSUPPORTED;
    const int width=REFERENCE_CURVE_WIDTH, height=REFERENCE_CURVE_HEIGHT;
    if (master && (!cb1_master_reference_transport(metadata,bytes) || cb1_master_chroma_phase(source)<0 ||
        !dvbridge_renderer_supports_mode(r,DVBRIDGE_MODE_MASTER_REFERENCE)))
        return DVBRIDGE_DV_UNSUPPORTED;
    const bool paired = source->enhancement_layer != NULL;
    if (paired && (pts != el_pts || !reference_curve_planes(source->enhancement_layer) ||
        source->enhancement_layer->enhancement_layer))
        return DVBRIDGE_DV_FAILED;
    unsigned margins[4];
    struct dvbridge_color mapped;
    if (!dvbridge_frame_area(margins, metadata, bytes, g) ||
        !dvbridge_map_color(&mapped, metadata, bytes, paired))
        return DVBRIDGE_DV_FAILED;
    const unsigned mapping = pl_cb1_processing_value(&curve->processing,PL_CB1_TWEAK_MAPPING);
    const float mastering_peak = mapping ? dvbridge_authored_mastering_peak(metadata) : 0;
    const float creative_target = curve->processing_target_nits ?
        curve->processing_target_nits : curve->target_nits;
    if (!dvbridge_reference_curve_mapping_supported(metadata,bytes,curve))
        return DVBRIDGE_DV_UNSUPPORTED;
    const bool fel = mapped.dovi.nlq_active;
    const struct cb1_master_el_source *el_source=policy->mode==DVBRIDGE_MODE_REFERENCE_COMPACT?&r->reference_el:NULL;
    if(master && fel){
        struct pl_cb1_dovi_reference raw;
        if(cb1_master_reference_map(&raw,metadata,bytes,paired)!=CB1_MASTER_READY ||
           !cb1_master_reference_select_el(&raw,source,metadata,el_source))return DVBRIDGE_DV_UNSUPPORTED;
    }
    /* Validate the original authored payload through its actual circuit. */
    struct dvbridge_candidate *original = master ?
        dvbridge_prepare_master_source_output(r->context,metadata,bytes,pts,g,fel,true) :
        dvbridge_prepare_output(r->context,metadata,bytes,pts,g,fel,true);
    if (!original)
        return DVBRIDGE_DV_FAILED;
    dvbridge_candidate_destroy(original);
    struct cb1_dv_enhanced_plan adaptive={0};
    bool authored=reference_adaptive_plan(r,policy,id,metadata,bytes,pts,curve,&adaptive);
    bool expanded=authored && adaptive.status==CB1_DVE_READY;
    if (prior && authored)
        return DVBRIDGE_DV_UNSUPPORTED;
    if (!dvbridge_renderer_supports_reference_curve(r) ||
        (master && policy->master_ipt && !cb1_master_ipt_tables(r->gpu,r->ipt_pq,r->master_ipt_compact)))
        return DVBRIDGE_DV_UNSUPPORTED;
    if (!r->dv_analysis_program)
        r->dv_analysis_program = dv_compute_program();
    if (!r->dv_analysis_program)
        return DVBRIDGE_DV_UNSUPPORTED;
    const unsigned groups = ((width-margins[0]-margins[1]+1)/2) *
                            ((height-margins[2]-margins[3]+1)/2);
    struct reference_source_key key={0};
    key.pts=pts;key.el_pts=paired?el_pts:0;
    key.paired=paired;key.filter=r->fel_filter;key.optimizations=r->processing_optimizations;
    if(el_source)key.el_source=*el_source;
    key.failed_groups=r->processing_failed_groups;
    if(!cb1_processing_layout_get(&key.layout[0],source) ||
       (paired && !cb1_processing_layout_get(&key.layout[1],source->enhancement_layer)))
        return DVBRIDGE_DV_FAILED;
    if(prior){
        const struct dvbridge_dv_policy_snapshot *v=&r->dv_committed;
        const struct dvbridge_geometry *old=&v->geometry;
        // The caller proves an overlay-only revision. The film owner proves
        // that this exact picture, profile and source payload still exist.
        if(!r->reference_cache.metadata || r->reference_cache.film!=r->rgb || !r->rgb ||
           r->p5_native_pending || !r->dv_has_committed ||
           !dvbridge_identity_equal(prior,&v->identity) || id->stream!=prior->stream ||
           id->picture!=prior->picture || id->revision<=prior->revision ||
           v->policy.mode!=policy->mode || v->policy.master_ipt!=policy->master_ipt ||
           !curve->profile_id || !curve->profile_revision ||
           r->reference_cache.profile_id!=curve->profile_id ||
           r->reference_cache.profile_revision!=curve->profile_revision ||
           memcmp(&r->reference_cache.source,&key,sizeof(key)) ||
           v->fel_reconstructed!=fel || v->sample_count!=groups ||
           r->reference_cache.bytes!=bytes || memcmp(r->reference_cache.metadata,metadata,bytes) ||
           memcmp(v->margins,margins,sizeof(margins)) ||
           old->ignore_l5!=g.ignore_l5 || old->source_width!=g.source_width || old->source_height!=g.source_height ||
           old->x!=g.x || old->y!=g.y || old->width!=g.width || old->height!=g.height ||
           r->rgb->params.w!=width || r->rgb->params.h!=height)
            return DVBRIDGE_DV_UNSUPPORTED;
    }
    if (!configure_target(r,g) || (!prior && (!p5_preserve_backing(r) || !ensure_reference_rgb(r,policy->mode!=DVBRIDGE_MODE_MASTER_REFERENCE))))
        return DVBRIDGE_DV_FAILED;
    const bool compact=compact_reference_format(r->rgb->params.format);
    r->enhanced_authored = expanded;
    r->dv.reference_adaptive=authored;
    if (expanded) {
        r->enhanced_linear=false;
        r->enhanced_authored_curve=true;
        r->enhanced_skip_aux=false;
        if(!dve_allocate(r,width,height,false,true,-1)){
            // Retry the usual profile path if the authored GPU resources are unavailable.
            authored=false;
            expanded=false;
            r->enhanced_authored=false;
            r->dv.reference_adaptive=false;
        }
    }
    if(!expanded && !dv_allocate(r, ((groups+127)/128)*16, true))
        return DVBRIDGE_DV_FAILED;
    struct dvbridge_dv_slot *s = &r->dv;
    if (!expanded)
        s->program = r->dv_analysis_program;
    if(authored)s->enhanced_plan=adaptive;
    s->enhanced_pixels=expanded;
    s->source_metadata = av_memdup(metadata,bytes);
    s->reference_source_bytes=bytes;
    s->reference_profile_id=curve->profile_id;
    s->reference_profile_revision=curve->profile_revision;
    struct pl_cb1_luminance_curve points={0};
    if(!authored){
        points=luminance_curve(curve,1);
        resolve_hdr_base(&points,source,metadata,bytes);
    }
    s->reference_ceiling=reference_metadata_ceiling(curve,points.hdr_mapping);
    s->reference_source_key=key;
    clear_reference_cache(r);
    if (!s->source_metadata) {
        dv_release(r);
        return DVBRIDGE_DV_FAILED;
    }
    dvbridge_candidate_destroy(r->pending);
    r->pending = NULL;
    /* The regraded picture carries generated L1/L5 only. */
    r->cmv40_status = CB1_CMV40_OFF;
    s->reference_curve = s->active = s->final_fitted = true;
    s->pts = pts;
    const struct pl_color_space pq = {.primaries=PL_COLOR_PRIM_BT_2020,
        .transfer=PL_COLOR_TRC_PQ,.hdr={.max_luma=10000}};
    s->output.value = (struct dvbridge_dv_policy_snapshot){
        .identity=*id,.policy=*policy,.geometry=g,.container=pq,.nominal_target=pq,
        .output_generation=DVBRIDGE_ETSI_LEGACY_LITERAL,.nominal_max_nits=10000,
        .measured=true,.fel_reconstructed=fel,.pixel_algorithm=policy->mode==DVBRIDGE_MODE_REFERENCE_COMPACT?(compact?"cb1-reference-compact-curve-v1":"cb1-reference-fp32-curve-v1"):master?"cb1-master-curve-v1":"cb1-reference-curve-v1",
        .analysis_model="BT2020_LINEAR_2X2_MAXRGB_PQ_FRAME"};
    memcpy(s->output.value.margins,margins,sizeof(margins));
    if(authored){
        s->output.value.expansion_reason=adaptive.reason;
        s->output.value.guidance_family=adaptive.family;
        s->output.value.source_reference_nits=adaptive.master;
        s->output.value.display_reference_nits=adaptive.target;
    }
    if(prior){
        const struct dvbridge_dv_policy_snapshot *v=&r->dv_committed;
        const float raw[]={v->raw_statistics[0],v->raw_sum,v->raw_statistics[2]};
        uint32_t record[12]={0};memcpy(record,raw,sizeof(raw));record[3]=s->groups=groups;
        record[4]=id->stream;record[5]=id->stream>>32;record[6]=id->picture;record[7]=id->picture>>32;
        record[8]=id->revision;record[9]=id->revision>>32;record[10]=1;
        record[11]=reference_ceiling_refused(r);
        s->output.intermediate=r->rgb;
        r->reconstructed_color=pq;
        if(!dv_derive(r,record)){dvbridge_render_dv_policy_cancel(r);return DVBRIDGE_DV_FAILED;}
        s->ready=r->ready=true;return DVBRIDGE_DV_READY;
    }
    if(!master)
        map_display_codes(&mapped,source,metadata);
    struct pl_frame image = *source;
    mapped.repr.bits = source->repr.bits;
    mapped.repr.alpha = source->repr.alpha;
    image.repr = mapped.repr;
    image.color = mapped.color;
    image.color.hdr = pq.hdr;
    struct pl_frame film = {.num_planes=1,.repr=pl_color_repr_rgb,.color=pq,
        .planes={{.texture=r->rgb,.components=4,.component_mapping={0,1,2,3}}},
        .crop={margins[0],margins[2],width-margins[1],height-margins[3]}};
    image.crop = (pl_rect2df){film.crop.x0-g.x,film.crop.y0-g.y,
                             film.crop.x1-g.x,film.crop.y1-g.y};
    struct pl_render_params params = pl_render_default_params;
    params.cb1_fast_chroma = true;
    params.cb1_fel_filter = paired && fel ? r->fel_filter : 0;
    if (!master && r->processing_optimizations && cb1_processing_prepare(&r->processing, r->gpu,
            source,metadata,bytes,paired,CB1_PROCESSING_ALL & ~r->processing_failed_groups))
        params.cb1_processing = &r->processing.view;
    params.min_fbo_precision = 32;
    params.peak_detect_params = NULL;
    params.dither_params = NULL;
    params.cb1_stable_pq = true;
    params.cb1_nearest_identity = true;
    params.skip_caching_single_frame = true;
    resolve_dynamic_peak(r,authored?NULL:&points,source,metadata,bytes,id->stream,pts);
    if (mapping) {
        points.mastering_peak=mastering_peak;
        points.reference_white_nits=curve->sdr_white_nits;
        points.mapping_target_nits=creative_target;
    }
    r->ready = r->policy_ready = false;
    r->reconstructed_color = pq;
    params.border = PL_CLEAR_SKIP;
    const struct pl_hook guard={.stages=PL_HOOK_OUTPUT,.input=PL_HOOK_SIG_COLOR,
        .priv=&r->dv,.hook=reference_curve_guard,.signature=0x434231505156414cULL};
    const struct pl_hook *guards[]={&guard};
    if(!master && compact){params.hooks=guards;params.num_hooks=1;}
    /* Master writes the whole raster, including black outside L5. Only
     * Reference's cropped draw leaves pixels untouched. */
    if (!master && (margins[0] || margins[1] || margins[2] || margins[3]))
        pl_tex_clear(r->gpu,r->rgb,(float[4]){0,0,0,1});
    bool rendered = master ? render_master_curve(r,source,metadata,bytes,pts,el_pts,g,
        &mapped,&pq,&points,margins,el_source) : render_video_retry(r,&image,&film,&params,&points,NULL);
    const struct pl_render_errors errors = pl_renderer_get_errors(r->renderer);
    const bool analyzed=rendered && !errors.errors && !errors.num_disabled_hooks &&
        (expanded ? dve_run(r,&s->enhanced_plan,r->rgb,margins) : dv_analyze(r,r->rgb));
    if (!analyzed) {
        dv_last_use(r);
        dvbridge_render_dv_policy_cancel(r);
        return DVBRIDGE_DV_FAILED;
    }
    return DVBRIDGE_DV_PENDING;
}

enum dvbridge_dv_policy_status dvbridge_render_dv_reference_curve_prepare(
    struct dvbridge_renderer *r, const struct dvbridge_policy *policy,
    const struct dvbridge_identity *id, const struct pl_frame *source,
    const void *metadata, size_t bytes, double pts, double el_pts,
    struct dvbridge_geometry g, const struct dvbridge_curve_config *curve)
{
    return reference_curve_prepare(r,policy,id,source,metadata,bytes,pts,el_pts,g,curve,NULL);
}

enum dvbridge_dv_policy_status dvbridge_render_dv_reference_curve_reuse(
    struct dvbridge_renderer *r, const struct dvbridge_policy *policy,
    const struct dvbridge_identity *id, const struct pl_frame *source,
    const void *metadata, size_t bytes, double pts, double el_pts,
    struct dvbridge_geometry g, const struct dvbridge_curve_config *curve,
    const struct dvbridge_identity *prior)
{
    return prior?reference_curve_prepare(r,policy,id,source,metadata,bytes,pts,el_pts,g,curve,prior):DVBRIDGE_DV_UNSUPPORTED;
}

enum dvbridge_dv_policy_status dvbridge_render_dv_policy_prepare(struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy,const struct dvbridge_identity *id,const struct pl_frame *source,
    const void *metadata,size_t bytes,double pts,double el_pts,struct dvbridge_geometry geometry)
{
    return dv_policy_prepare(r,policy,id,source,metadata,bytes,pts,el_pts,geometry,NULL,false,NULL);
}

enum dvbridge_dv_policy_status dvbridge_render_dv_policy_prepare_packed(struct dvbridge_renderer *r,
    const struct dvbridge_policy *policy,const struct dvbridge_identity *id,const struct pl_frame *source,
    const void *metadata,size_t bytes,double pts,double el_pts,struct dvbridge_geometry geometry,
    pl_tex target,bool flip,const struct dvbridge_native_overlay *overlay)
{
    if(!target)return DVBRIDGE_DV_FAILED;
    return dv_policy_prepare(r,policy,id,source,metadata,bytes,pts,el_pts,geometry,target,flip,overlay);
}

static bool dve_refresh_candidate(struct dvbridge_renderer *r)
{
    struct dvbridge_dv_slot *s=&r->dv;const struct dvbridge_dv_policy_snapshot *v=&s->output.value;
    struct dvbridge_geometry geometry=s->reference_curve || s->ai_source || v->output_generation==DVBRIDGE_RECONSTRUCTED_ENHANCED?
        carrier_geometry(v->geometry):v->geometry;
    bool force=!r->dv_has_committed || r->dv_committed.identity.stream!=v->identity.stream ||
        r->dv_committed.identity.revision!=v->identity.revision ||
        r->dv_committed.output_generation!=v->output_generation ||
        (s->reference_curve && r->dv_committed.source_pq[1]!=v->source_pq[1]);
    struct dvbridge_candidate *candidate=(master_curve_ipt(s)?dvbridge_prepare_ipt_output:dvbridge_prepare_output)(
        r->context,s->output_metadata,s->output_bytes,s->pts,geometry,v->fel_reconstructed,force);
    if(!candidate)return false;
    dvbridge_candidate_destroy(r->pending);r->pending=candidate;s->output.candidate=candidate;
    s->overlay_dirty=false;return true;
}
bool dvbridge_render_dv_policy_update_overlay(struct dvbridge_renderer *r,
    const struct dvbridge_native_overlay *overlay,bool visible)
{
    if(!r)return false;
    struct dvbridge_dv_slot *s=&r->dv;
    if(!s->active || (!s->enhanced_pixels && !s->reference_curve) ||
       (s->reference_curve && overlay && !r->fragment_quad && !master_curve_ipt(s)) ||
       s->retiring || s->quarantined || s->packed_target || s->ai_direct_lean ||
       s->output.value.resolved || (overlay && (!overlay->texture || !overlay->degamma || !overlay->pq)))return false;
    /* Late GUI needs an uncomposed image, not a new source reconstruction.
     * Materialize it once; later redraws only replace the final overlay. */
    if(!s->reference_curve && !s->ai_source && r->enhanced_skip_aux && s->enhanced_plan.status==CB1_DVE_READY){
        r->enhanced_skip_aux=r->enhanced_prepack=false;
        pl_tex input=r->enhanced_input?r->enhanced_input:r->rgb;
        if(!input || !dve_immutable(r,&r->enhanced_rgb,&r->enhanced_texture,input->params.w,input->params.h,GL_RGBA32F) ||
           !dve_program(r,r->enhanced_pq_lookup) ||
           !dve_run(r,&s->enhanced_plan,input,r->enhanced_margins))
            return false;
        s->output.intermediate=r->enhanced_rgb;
    }
    bool changed=visible!=r->overlay_visible;
    /* Master keeps the L5 reservation selected for this frame at prepare time. */
    /* A late redraw cannot override an explicit transport decision. */
    if(!r->explicit_l5 && s->output.value.policy.mode!=DVBRIDGE_MODE_MASTER_REFERENCE){
        dvbridge_set_overlay_visible(r->context,visible);
        if(changed && s->ready && !dve_refresh_candidate(r)){
            dvbridge_set_overlay_visible(r->context,r->overlay_visible);return false;
        }
        s->overlay_dirty|=changed && !s->ready;
    }
    r->overlay_visible=visible;
    s->prepacked=false;
    s->enhanced_overlay=overlay!=NULL;if(overlay)s->overlay=*overlay;
    return true;
}
/* Recover the canonical PQ image only when the source-bound guard rejects expansion. */
static struct pl_hook_res dve_linear_decode(void *priv,const struct pl_hook_params *p)
{
    (void)priv;
    struct pl_custom_shader shader={.input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
        .body="color.rgb *= 10000.0/203.0;",.description="Decode normalized linear Enhanced storage"};
    return (struct pl_hook_res){.failed=!pl_shader_custom(p->sh,&shader),.output=PL_HOOK_SIG_NONE};
}
static bool dve_native_pq(struct dvbridge_renderer *r)
{
    pl_tex input=r->enhanced_input?r->enhanced_input:r->rgb;
    if(!input || !dve_immutable(r,&r->enhanced_rgb,&r->enhanced_texture,input->params.w,input->params.h,GL_RGBA32F))return false;
    struct pl_frame image={.num_planes=1,
        .planes={{.texture=input,.components=4,.component_mapping={0,1,2,3}}},
        .repr=pl_color_repr_rgb,.color=r->reconstructed_color,.crop={0,0,input->params.w,input->params.h}};
    struct pl_frame target=image;target.planes[0].texture=r->enhanced_rgb;
    if(r->dv.source_bound_alpha)image.planes[0].components=3;
    target.color.transfer=PL_COLOR_TRC_PQ;
    struct pl_render_params params=pl_render_default_params;
    const struct pl_hook hook={.stages=PL_HOOK_RGB,.input=PL_HOOK_SIG_COLOR,
        .hook=dve_linear_decode,.signature=0x4342314456450003ULL};
    const struct pl_hook *hooks[]={&hook};params.hooks=hooks;params.num_hooks=1;
    params.min_fbo_precision=32;params.peak_detect_params=NULL;params.dither_params=NULL;
    params.frame_mixer=NULL;params.skip_caching_single_frame=true;params.sigmoid_params=NULL;
    params.cb1_nearest_identity=true;params.border=PL_CLEAR_SKIP;
    bool ok=pl_render_image(r->renderer,&image,&target,&params);
    struct pl_render_errors errors=pl_renderer_get_errors(r->renderer);
    bool fenced=dv_last_use(r);
    return fenced && ok && !errors.errors && !errors.num_disabled_hooks;
}
/* Keep the authored scene description attached to its accepted expansion plan. */
static AVDOVIMetadata *dve_authored_metadata(const AVDOVIMetadata *source, size_t *output_bytes,
    const struct cb1_dv_enhanced_plan *plan, const unsigned margins[4], float measured_max_pq)
{
    AVDOVIMetadata *m=dve_clone_with_area(source,output_bytes,margins);
    if(!m)return NULL;
    AVDOVIDmData *l1=(AVDOVIDmData *)av_dovi_find_level(m,1);
    if(!l1){av_free(m);return NULL;}
    /* Transform authored scene statistics, not each frame's extrema. */
    AVDOVIDmData *l3=(AVDOVIDmData *)av_dovi_find_level(m,3);
    if(l3){
        l3->l3.min_pq_offset=l3->l3.max_pq_offset=l3->l3.avg_pq_offset=2048;
        memcpy(l3->dvbridge_original_bytes,(uint8_t[5]){0x80,0x08,0,0x80,0},5);
    }
    uint16_t analysis[3];
    if(!cb1_dv_enhanced_analysis(plan,analysis)){av_free(m);return NULL;}
    l1->l1.min_pq=analysis[0];l1->l1.max_pq=analysis[1];l1->l1.avg_pq=analysis[2];
    AVDOVIColorMetadata *c=av_dovi_get_color(m);
    /* Declare the applied transform's fixed envelope, not a per-frame master. */
    c->source_max_pq=fmax(c->source_max_pq,dv_wire_code(dv_ideal_pq(plan->envelope)));
    c->source_max_pq=fmax(c->source_max_pq,dv_wire_code(measured_max_pq));
    c->source_max_pq=fmax(c->source_max_pq,l1->l1.max_pq);
    return m;
}

static bool dve_derive(struct dvbridge_renderer *r,const uint32_t *record)
{
    struct dvbridge_dv_slot *s=&r->dv;struct dvbridge_dv_policy_snapshot *v=&s->output.value;
    if(!s->enhanced_pixels || record[3]!=s->groups || !record[3] || record[3]>8294400 ||
       record[10]!=1 || record[11]>1 ||
       ((uint64_t)record[4]|(uint64_t)record[5]<<32)!=v->identity.stream ||
       ((uint64_t)record[6]|(uint64_t)record[7]<<32)!=v->identity.picture ||
       ((uint64_t)record[8]|(uint64_t)record[9]<<32)!=v->identity.revision)return false;
    float raw[3];memcpy(raw,record,sizeof(raw));
    double mean=(double)raw[1]/record[3];
    if(!isfinite(raw[0]) || !isfinite(mean) || !isfinite(raw[2]) ||
       raw[0]<0 || raw[2]>1 || raw[0]>raw[2] || mean<raw[0]-1e-6 || mean>raw[2]+1e-6)return false;
    if(record[11]){
        if(s->reference_curve){
            s->enhanced_plan.status=CB1_DVE_IDENTITY;
            v->expansion_reason=CB1_DVE_SOURCE_BOUND;
            return reference_adaptive_original(r);
        }
        bool direct=(!r->spatial_fit || r->target_identity || r->enhanced_placed_y>=0) &&
            !s->ai_source && r->enhanced_skip_aux && r->fragment_quad &&
            v->policy.adaptive!=DVBRIDGE_ADAPTIVE_A;
        if(!direct && !s->ai_source && r->enhanced_linear && !dve_native_pq(r))return false;
        /* Keep the original metadata when expansion cannot be applied. */
        s->enhanced_plan.status=CB1_DVE_IDENTITY;s->enhanced_plan.reason=CB1_DVE_SOURCE_BOUND;
        v->expansion_reason=CB1_DVE_SOURCE_BOUND;
        if(s->ai_source)v->nominal_max_nits=v->source_reference_nits;
        s->output.intermediate=direct?NULL:s->ai_source && r->ai_enhanced_fused && r->ai_enhanced_prepack?r->ai_enhanced_native:
            !s->ai_source && r->enhanced_linear?r->enhanced_rgb:
            s->ai_source && ((r->spatial_fit && !r->target_identity) ||
                r->enhanced_rgb->params.w!=3840 || r->enhanced_rgb->params.h!=2160)?r->native_picture:r->rgb;
        return !s->overlay_dirty || dve_refresh_candidate(r);
    }
    size_t output_bytes=s->output_bytes;
    AVDOVIMetadata *m;
    if(!s->ai_source){
        /* The analytic path checks finite, non-darkening expansion for every source pixel. */
        if(!r->enhanced_analytic_pq){
            float before[3];memcpy(before,record+12,sizeof(before));
            double input[3]={before[0],(double)before[1]/record[3],before[2]};
            double output[3]={raw[0],mean,raw[2]};
            if(record[15]!=record[3] || !isfinite(input[0]) || !isfinite(input[1]) || !isfinite(input[2]) ||
               input[0]<0 || input[2]>1 || input[0]>input[1]+1e-6 || input[1]>input[2]+1e-6)return false;
            for(unsigned i=0;i<3;i++)if(output[i]<input[i]-1e-5)return false;
        }
        /* Guard statistics remain linear; only the wire maximum needs PQ. */
        const float measured_max_pq=r->enhanced_analytic_pq?dv_ideal_pq(raw[2]*10000.0):raw[2];
        m=dve_authored_metadata(s->reference_curve?s->source_metadata:s->output_metadata,
            &output_bytes,&s->enhanced_plan,output_area(&v->geometry,v->margins),measured_max_pq);
        if(!m)return false;
    }else{
    m=av_dovi_metadata_alloc(&output_bytes);if(!m)return false;
    m->num_ext_blocks=2;
    AVDOVIColorMetadata *c=av_dovi_get_color(m);c->signal_eotf=65535;
    c->source_max_pq=(uint16_t)floor(4095*dv_ideal_pq(s->enhanced_plan.envelope)+.5);
    c->scene_refresh_flag=av_dovi_get_color(s->output_metadata)->scene_refresh_flag;
    AVDOVIDmData *l1=av_dovi_get_ext(m,0),*l5=av_dovi_get_ext(m,1);l1->level=1;l5->level=5;
    if(s->enhanced_plan.policy.adaptive!=DVBRIDGE_ADAPTIVE_A){
        uint16_t analysis[3];
        if(!cb1_dv_enhanced_analysis(&s->enhanced_plan,analysis)){av_free(m);return false;}
        l1->l1.min_pq=analysis[0];l1->l1.max_pq=analysis[1];l1->l1.avg_pq=analysis[2];
        c->source_max_pq=fmax(dv_wire_code(dv_ideal_pq(s->enhanced_plan.envelope)),
            fmax(l1->l1.max_pq,dv_wire_code(raw[2])));
    }else{
    l1->l1.min_pq=dv_wire_code(raw[0]);l1->l1.max_pq=dv_wire_code(raw[2]);
    l1->l1.avg_pq=dv_wire_code(fmin(raw[2],fmax(raw[0],mean)));
    }
    const unsigned *wire=output_area(&v->geometry,v->margins);
    l5->l5.left_offset=wire[0];l5->l5.right_offset=wire[1];
    l5->l5.top_offset=wire[2];l5->l5.bottom_offset=wire[3];
    }
    av_dovi_get_header(m)->disable_residual_flag=1;
    AVDOVIColorMetadata *c=av_dovi_get_color(m);
    const AVDOVIDmData *l1=av_dovi_find_level(m,1);
    bool force=!r->dv_has_committed || r->dv_committed.identity.stream!=v->identity.stream ||
        r->dv_committed.identity.revision!=v->identity.revision ||
        r->dv_committed.output_generation!=DVBRIDGE_RECONSTRUCTED_ENHANCED;
    if(master_curve_ipt(s))canonical_source_metadata(m);
    struct dvbridge_candidate *candidate=(master_curve_ipt(s)?dvbridge_prepare_ipt_output:dvbridge_prepare_output)(
        r->context,m,output_bytes,s->pts,carrier_geometry(v->geometry),v->fel_reconstructed,force);
    if(!candidate){av_free(m);return false;}
    dvbridge_candidate_destroy(r->pending);r->pending=candidate;
    av_free(s->output_metadata);s->output_metadata=m;
    s->output_bytes=output_bytes;
    s->output.output_metadata=m;s->output.bytes=s->output_bytes;
    s->output.candidate=candidate;s->output.intermediate=s->ai_direct_lean || r->enhanced_skip_aux?NULL:r->enhanced_rgb;
    v->output_generation=DVBRIDGE_RECONSTRUCTED_ENHANCED;
    v->analysis_model=s->ai_source?(s->enhanced_plan.policy.adaptive!=DVBRIDGE_ADAPTIVE_A?
        "cb1-ai-scene-curve-v1":CB1_DVE_ANALYSIS):r->enhanced_analytic_pq?
        "cb1-authored-scene-curve-linear-guard-v1":"cb1-authored-scene-curve-v1";v->measured=true;
    v->raw_statistics[0]=v->statistics[0]=raw[0];v->raw_statistics[1]=v->statistics[1]=mean;
    v->raw_statistics[2]=v->statistics[2]=raw[2];v->raw_sum=raw[1];v->sample_count=record[3];
    v->l1[0]=l1->l1.min_pq;v->l1[1]=l1->l1.max_pq;v->l1[2]=l1->l1.avg_pq;
    v->source_pq[0]=c->source_min_pq;v->source_pq[1]=c->source_max_pq;
    if(!s->ai_source)v->nominal_max_nits=pl_hdr_rescale(PL_HDR_PQ,PL_HDR_NITS,c->source_max_pq/4095.0);
    if(!s->reference_curve)
        v->container=(struct pl_color_space){.primaries=PL_COLOR_PRIM_BT_2020,.transfer=PL_COLOR_TRC_PQ,
            .hdr={.min_luma=PL_COLOR_HDR_BLACK,.max_luma=s->ai_source?s->enhanced_plan.envelope:v->nominal_max_nits,
                .prim=*pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020)}};
    return true;
}

enum dvbridge_dv_policy_status dvbridge_render_dv_policy_wait(struct dvbridge_renderer *r,uint64_t timeout_ns)
{
    if(!r)return DVBRIDGE_DV_FAILED;
    struct dvbridge_dv_slot *s=&r->dv;
    if(s->quarantined || r->retired_packed.quarantined)return DVBRIDGE_DV_FAILED;
    if(!s->active)return dv_retire(r);
    if(s->retiring)return dv_retire(r);
    if(s->ready)return DVBRIDGE_DV_READY;
    GLenum status=s->wait_sync(s->fence,0,(s->reference_curve || (r->enhanced_authored && s->enhanced_pixels))?timeout_ns:0);
    if(status==GL_TIMEOUT_EXPIRED)return DVBRIDGE_DV_PENDING;
    if(status!=GL_ALREADY_SIGNALED && status!=GL_CONDITION_SATISFIED){s->quarantined=true;dvbridge_render_dv_policy_cancel(r);return DVBRIDGE_DV_FAILED;}
    s->delete_sync(s->fence);s->fence=NULL;
    if(s->mapped){
        uint32_t record[16]={0};memcpy(record,s->mapped,r->enhanced_authored?64:48);
        if(s->enhanced_pixels?dve_derive(r,record):dv_derive(r,record)){
            s->ready=r->ready=true;return DVBRIDGE_DV_READY;
        }
    }
    dvbridge_render_dv_policy_cancel(r);return DVBRIDGE_DV_FAILED;
}

enum dvbridge_dv_policy_status dvbridge_render_dv_policy_poll(struct dvbridge_renderer *r)
{
    return dvbridge_render_dv_policy_wait(r,0);
}

const struct dvbridge_dv_policy_output *dvbridge_render_dv_policy_output(const struct dvbridge_renderer *r)
{ return r && r->dv.active && r->dv.ready && !r->dv.retiring && !r->dv.quarantined ? &r->dv.output : NULL; }

static bool dv_final_framebuffer(unsigned framebuffer,unsigned alpha_bits)
{
    if(framebuffer && !glIsFramebuffer(framebuffer))return false;
    GLint draw,read,bits[4],encoding=0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING,&draw);glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING,&read);
    glBindFramebuffer(GL_FRAMEBUFFER,framebuffer);
    bool valid=glCheckFramebufferStatus(GL_FRAMEBUFFER)==GL_FRAMEBUFFER_COMPLETE;
    if(valid){
#if defined(DVBRIDGE_DESKTOP_GL)
        dvbridge_gl_color_bits(framebuffer,bits,&encoding);
        for(unsigned i=0;i<4;i++)valid=valid && bits[i]==(i==3?alpha_bits:8);
#else
        const GLenum channels[4]={GL_RED_BITS,GL_GREEN_BITS,GL_BLUE_BITS,GL_ALPHA_BITS};
        for(unsigned i=0;i<4;i++){glGetIntegerv(channels[i],&bits[i]);valid=valid && bits[i]==(i==3?alpha_bits:8);}
        glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER,framebuffer?GL_COLOR_ATTACHMENT0:GL_BACK,
            GL_FRAMEBUFFER_ATTACHMENT_COLOR_ENCODING,&encoding);
#endif
        valid=valid && encoding==GL_LINEAR;
    }
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER,draw);glBindFramebuffer(GL_READ_FRAMEBUFFER,read);
    return glGetError()==GL_NO_ERROR && valid;
}

static struct pl_hook_res dve_overlay_output(void *priv,const struct pl_hook_params *p)
{
    struct active_mask *mask=priv;const struct dvbridge_native_overlay *o=mask->overlay;
    struct pl_shader_desc desc[3]={0};
    const char *names[]={"dve_gui","dve_degamma","dve_pq"};
    pl_tex textures[]={o->texture,o->degamma,o->pq};
    for(unsigned i=0;i<3;i++){
        desc[i].desc.name=names[i];desc[i].desc.type=PL_DESC_SAMPLED_TEX;
        desc[i].binding.object=textures[i];desc[i].binding.sample_mode=PL_TEX_SAMPLE_LINEAR;
        desc[i].binding.address_mode=PL_TEX_ADDRESS_CLAMP;
    }
    struct pl_shader_var vars[]={
        {.var=pl_var_vec4("dve_rect"),.data=o->rect,.dynamic=true},
        {.var={.name="dve_gui_raster",.type=PL_VAR_SINT,.dim_v=2,.dim_m=1,.dim_a=1},.data=mask->raster,.dynamic=true}};
    struct pl_custom_shader shader={.input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
        .description="Compose GUI after Enhanced content analysis",.descriptors=desc,.num_descriptors=3,
        .variables=vars,.num_variables=2,.header=o->input_pq?"#define DVE_GUI_PQ 1\n":"",
        .body="vec2 p=gl_FragCoord.xy;if(p.x>=dve_rect.x&&p.x<dve_rect.z&&p.y>=dve_rect.y&&p.y<dve_rect.w){"
        "vec4 gui=texture(dve_gui,vec2(p.x/float(dve_gui_raster.x),1.0-p.y/float(dve_gui_raster.y)));\n"
        "#ifdef DVE_GUI_PQ\n"
        "color.rgb=clamp(gui.rgb+color.rgb*(1.0-gui.a),0.0,1.0);\n"
        "#else\n"
        "vec3 straight=gui.a>0.0?clamp(gui.rgb/gui.a,0.0,1.0):vec3(0);"
        "vec3 lin=vec3(texture(dve_degamma,vec2(straight.r,.5)).r,texture(dve_degamma,vec2(straight.g,.5)).r,texture(dve_degamma,vec2(straight.b,.5)).r);"
        "lin=mat3(.6274,.0691,.0164,.3293,.9195,.0880,.0433,.0114,.8956)*lin;"
        "vec3 q=vec3(texture(dve_pq,vec2(lin.r,.5)).r,texture(dve_pq,vec2(lin.g,.5)).r,texture(dve_pq,vec2(lin.b,.5)).r);"
        "color.rgb=clamp(q*gui.a+color.rgb*(1.0-gui.a),0.0,1.0);\n"
        "#endif\n}"
    };
    mask->called=true;mask->failed=!pl_shader_custom(p->sh,&shader);
    return (struct pl_hook_res){.failed=mask->failed,.output=PL_HOOK_SIG_NONE};
}
static pl_tex dve_compose(struct dvbridge_renderer *r,pl_tex input,bool compose)
{
    const struct dvbridge_native_overlay *o=&r->dv.overlay;
    struct dvbridge_geometry geometry=r->dv.output.value.geometry;
    int width,height;
    if(!dvbridge_geometry_raster(geometry,&width,&height))return NULL;
    if(!input || (compose && (!o->texture || !o->degamma || !o->pq)))return NULL;
    if(!compose && !ensure_rgb(r))return NULL;
    pl_fmt fmt=pl_find_fmt(r->gpu,PL_FMT_FLOAT,4,32,32,PL_FMT_CAP_SAMPLEABLE|PL_FMT_CAP_RENDERABLE);
    if(!fmt || (compose && !pl_tex_recreate(r->gpu,&r->ai_rgb,pl_tex_params(.w=width,.h=height,
        .format=fmt,.sampleable=true,.renderable=true))))return NULL;
    if(!compose && !p5_preserve_backing(r))return NULL;
    pl_tex output=compose?r->ai_rgb:r->rgb;
    if(output==input)return NULL;
    struct pl_frame image={.num_planes=1,.planes={{.texture=input,.components=4,.component_mapping={0,1,2,3}}},
        .repr=pl_color_repr_rgb,.color=r->dv.output.value.container,
        .crop={0,0,input->params.w,input->params.h}};
    struct pl_frame target=image;target.planes[0].texture=output;
    target.crop=(pl_rect2df){0,0,width,height};
    if(!(r->dv.final_fitted && input==r->dv.output.intermediate) &&
       !picture_crop(&image.crop,geometry,input))return NULL;
    const unsigned *m=r->dv.output.value.margins;
    struct active_mask mask={.overlay=o,.rect={m[0],m[2],width-m[1],height-m[3]}};
    if((image.crop.x1-image.crop.x0!=width || image.crop.y1-image.crop.y0!=height) &&
       r->dv.enhanced_plan.status==CB1_DVE_READY)
        mask.maximum_pq=dv_ideal_pq(r->dv.enhanced_plan.envelope);
    const struct pl_hook blank={.stages=PL_HOOK_OUTPUT,.input=PL_HOOK_SIG_COLOR,
        .priv=&mask,.hook=mask_active_area,.signature=0x4342314456450004ULL};
    const struct pl_hook overlay={.stages=PL_HOOK_OUTPUT,.input=PL_HOOK_SIG_COLOR,
        .priv=&mask,.hook=dve_overlay_output,.signature=0x4342314456450001ULL};
    const struct pl_hook *hooks[]={&blank,&overlay};struct pl_render_params params=pl_render_default_params;
    params.min_fbo_precision=32;params.peak_detect_params=NULL;params.dither_params=NULL;
    params.frame_mixer=NULL;params.skip_caching_single_frame=true;params.sigmoid_params=NULL;
    params.cb1_nearest_identity=true;params.cb1_stable_pq=true;params.border=PL_CLEAR_SKIP;
    params.hooks=hooks;params.num_hooks=compose?2:1;
    bool rendered=render_image(r,&image,&target,&params,&mask,NULL,false,NULL);
    /* Analysis has retired; final composition owns a new outstanding use. */
    return dv_last_use(r) && rendered?output:NULL;
}

pl_tex dvbridge_render_dv_policy_rgb(struct dvbridge_renderer *r)
{
    const struct dvbridge_dv_policy_output *out=dvbridge_render_dv_policy_output(r);
    if(!out || !out->intermediate)return NULL;
    pl_tex image=out->intermediate;
    if(r->dv.final_fitted)return image;
    pl_rect2df crop;int width,height;
    if(!dvbridge_geometry_raster(out->value.geometry,&width,&height) ||
       !picture_crop(&crop,out->value.geometry,image))return NULL;
    if(image->params.w==width && image->params.h==height &&
       !crop.x0 && !crop.y0 && crop.x1==width && crop.y1==height){
        r->dv.final_fitted=true;return image;
    }
    image=dve_compose(r,image,false);
    if(image){r->dv.output.intermediate=image;r->dv.final_fitted=true;}
    return image;
}

/* Compose after content analysis, directly into the existing packed transport. */
static bool canonical_ipt_plan(struct cb1_master_ipt *out)
{
    pl_matrix3x3 encode,linear,rgb_to_lms;
    for(int i=0;i<3;i++)for(int j=0;j<3;j++){
        encode.m[i][j]=cb1_ipt_output_ycc[3*i+j]/8192.0f;
        linear.m[i][j]=cb1_ipt_output_lms[3*i+j]/16384.0f;
        rgb_to_lms.m[i][j]=dvbridge_output_lms[3*i+j]/16384.0f;
    }
    if(!invert_overlay_matrix(&encode) || !invert_overlay_matrix(&linear))return false;
    pl_matrix3x3_mul(&linear,&rgb_to_lms);
    *out=(struct cb1_master_ipt){0};
    for(int i=0;i<3;i++){
        // The existing source-domain shader normalizes by 4095/4096; cancel
        // it for already-normalized canonical PQ RGB, with zero offsets.
        out->decode[3*i+i]=4096.0/4095.0;
        for(int j=0;j<3;j++){
            out->linear[3*i+j]=linear.m[i][j];out->encode[3*i+j]=encode.m[i][j];
        }
    }
    return true;
}

static bool dve_pack_overlay(struct dvbridge_renderer *r,pl_tex input,pl_tex output,
    bool flip,const uint32_t *packets,unsigned count,bool linear)
{
    struct pl_frame image={.num_planes=1,.planes={{.texture=input,.components=4,.component_mapping={0,1,2,3}}},
        .repr=pl_color_repr_rgb,.color=linear?r->reconstructed_color:r->dv.output.value.container,
        .crop={0,0,input->params.w,input->params.h}};
    struct pl_frame target=image;target.planes[0].texture=output;target.planes[0].flipped=flip;
    if(linear && r->dv.source_bound_alpha)image.planes[0].components=3;
    struct dvbridge_geometry geometry=r->dv.output.value.geometry;
    int width,height;
    if(!dvbridge_geometry_raster(geometry,&width,&height))return false;
    target.crop=(pl_rect2df){0,0,width,height};
    if(!(r->dv.final_fitted && input==r->dv.output.intermediate) &&
       !picture_crop(&image.crop,geometry,input))return false;
    target.color.transfer=PL_COLOR_TRC_PQ;
    const unsigned *m=r->dv.output.value.margins;
    struct active_mask mask={.rect={m[0],m[2],width-m[1],height-m[3]},.packets=packets,.count=count,
        .flip=flip,.overlay=r->dv.enhanced_overlay?&r->dv.overlay:NULL,.straight_overlay=!r->dv.reference_curve};
    mask.gui_quad=mask.overlay && mask.overlay->optimized && !mask.overlay->input_pq && r->fragment_quad;
    struct cb1_master_ipt ipt;
    if(master_curve_ipt(&r->dv)){
        if(linear || !r->dv.final_fitted || input->params.w!=width || input->params.h!=height ||
           !canonical_ipt_plan(&ipt))return false;
        mask.canonical_ipt=true;mask.scaled_reference=input;mask.ipt=&ipt;mask.ipt_pq=r->ipt_pq;
        mask.gui_quad=false;mask.ipt_quad=r->fragment_quad;
    }
    if(!linear && (image.crop.x1-image.crop.x0!=width || image.crop.y1-image.crop.y0!=height) &&
       r->dv.enhanced_plan.status==CB1_DVE_READY)
        mask.maximum_pq=dv_ideal_pq(r->dv.enhanced_plan.envelope);
    /* Reuse only an identical source rectangle, without border realignment. */
    if(!linear && !image.crop.x0 && !image.crop.y0 &&
       image.crop.x1==input->params.w && image.crop.y1==input->params.h &&
       (input->params.w!=width || input->params.h!=height))
        mask.reference_source=input;
    const struct pl_hook decode={.stages=PL_HOOK_RGB,.input=PL_HOOK_SIG_COLOR,
        .hook=dve_linear_decode,.signature=0x4342314456450003ULL};
    const struct pl_hook hook={.stages=PL_HOOK_OUTPUT|(mask.reference_source?PL_HOOK_RGB:0),.input=PL_HOOK_SIG_COLOR,
        .priv=&mask,.hook=pack_active_area,.signature=0x4342314456450002ULL};
    const struct pl_hook *hooks[]={&decode,&hook};struct pl_render_params params=pl_render_default_params;
    params.min_fbo_precision=32;params.peak_detect_params=NULL;params.dither_params=NULL;
    params.frame_mixer=NULL;params.skip_caching_single_frame=true;params.sigmoid_params=NULL;
    params.cb1_nearest_identity=true;params.cb1_stable_pq=!linear;params.border=PL_CLEAR_SKIP;
    params.hooks=linear?hooks:hooks+1;params.num_hooks=linear?2:1;
    params.cb1_quad_scaler=!r->spatial_fit && !linear && !r->dv.ai_source && r->fragment_quad && r->gpu->glsl.subgroup_size &&
        r->dv.enhanced_plan.status==CB1_DVE_READY && mask.reference_source &&
        input->params.w==1920 && input->params.h==1080;
    if(glGetError()!=GL_NO_ERROR)return false;
    const GLenum caps[]={GL_BLEND,GL_DEPTH_TEST,GL_STENCIL_TEST,GL_SCISSOR_TEST,
        GL_DITHER,GL_CULL_FACE,GL_RASTERIZER_DISCARD,GL_SAMPLE_ALPHA_TO_COVERAGE,GL_SAMPLE_COVERAGE};
    GLboolean enabled[sizeof(caps)/sizeof(*caps)],write_mask[4];glGetBooleanv(GL_COLOR_WRITEMASK,write_mask);
    for(unsigned i=0;i<sizeof(caps)/sizeof(*caps);i++){enabled[i]=glIsEnabled(caps[i]);glDisable(caps[i]);}
    glColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE);
    bool ok;
    if(mask.canonical_ipt){
        if(!r->player_led_dispatch)r->player_led_dispatch=pl_dispatch_create(NULL,r->gpu);
        ok=r->player_led_dispatch!=NULL;
        if(ok){
            pl_dispatch dispatch=r->player_led_dispatch;
            pl_dispatch_reset_frame(dispatch);
            pl_shader sh=pl_dispatch_begin(dispatch);
            struct pl_hook_params hook_params={.stage=PL_HOOK_OUTPUT,.sh=sh,.dispatch=dispatch};
            mask.raster[0]=width;mask.raster[1]=height;
            ok=sh && !pack_active_area(&mask,&hook_params).failed;
            if(ok)ok=pl_dispatch_finish(dispatch,pl_dispatch_params(.shader=&sh,.target=output));
            pl_dispatch_abort(dispatch,&sh);
        }
    }else ok=render_image(r,&image,&target,&params,&mask,NULL,false,NULL);
    ok=glGetError()==GL_NO_ERROR && ok;
    glColorMask(write_mask[0],write_mask[1],write_mask[2],write_mask[3]);
    for(unsigned i=0;i<sizeof(caps)/sizeof(*caps);i++){
        if(enabled[i])glEnable(caps[i]);else glDisable(caps[i]);
    }
    return glGetError()==GL_NO_ERROR && ok;
}
static bool dve_copy_packed(struct dvbridge_renderer *r,unsigned framebuffer,bool flip,
    const uint32_t *packets,unsigned count)
{
    unsigned first=0,end=2160;
    const unsigned *margins=r->dv.output.value.margins;
    if(r->enhanced_authored && (r->dv.output.value.fel_reconstructed || r->enhanced_placed_y>=0) &&
       !r->dv.enhanced_overlay && margins[2]<2160 && margins[3]<2160-margins[2]){
        first=margins[2];end=2160-margins[3];
        if(!dve_clear_rows(framebuffer,flip?2160-end:first,flip?2160-first:end))return false;
    }
    GLint read,draw;glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING,&read);glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING,&draw);
    GLboolean scissor=glIsEnabled(GL_SCISSOR_TEST);glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER,r->enhanced_packed_fbo);glBindFramebuffer(GL_DRAW_FRAMEBUFFER,framebuffer);
    glBlitFramebuffer(0,first,3840,end,0,flip?2160-first:first,3840,flip?2160-end:end,GL_COLOR_BUFFER_BIT,GL_NEAREST);
    bool ok=glGetError()==GL_NO_ERROR;
    glBindFramebuffer(GL_READ_FRAMEBUFFER,read);glBindFramebuffer(GL_DRAW_FRAMEBUFFER,draw);
    if(scissor)glEnable(GL_SCISSOR_TEST);
    return ok && dvbridge_gl_patch(r->dv.packer,r->enhanced_packed_texture,framebuffer,3840,2160,packets,count,flip);
}
/* Reuse the prepack scratch for only the metadata rows when framebuffer fetch
 * is unavailable. The remaining movie pixels never leave the final target. */
static bool ai_patch_direct(struct dvbridge_renderer *r,unsigned framebuffer,
    const uint32_t *packets,unsigned count,bool flip)
{
    if(pl_opengl_has_ext(pl_opengl_get(r->gpu),"GL_EXT_shader_framebuffer_fetch_non_coherent"))
        return r->dv.ai_direct_target && dvbridge_gl_patch_inplace(r->dv.packer,framebuffer,
            r->dv.ai_direct_target->params.w,r->dv.ai_direct_target->params.h,packets,count,flip);
    if(!count || count>5 || !r->enhanced_packed_fbo)return false;
    unsigned rows=(count*3072+3839)/3840;
    GLint read,draw;glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING,&read);glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING,&draw);
    GLboolean scissor=glIsEnabled(GL_SCISSOR_TEST);glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER,framebuffer);glBindFramebuffer(GL_DRAW_FRAMEBUFFER,r->enhanced_packed_fbo);
    glBlitFramebuffer(0,flip?2160:0,3840,flip?2160-rows:rows,0,0,3840,rows,GL_COLOR_BUFFER_BIT,GL_NEAREST);
    bool ok=glGetError()==GL_NO_ERROR;
    glBindFramebuffer(GL_READ_FRAMEBUFFER,read);glBindFramebuffer(GL_DRAW_FRAMEBUFFER,draw);
    if(scissor)glEnable(GL_SCISSOR_TEST);
    return ok && dvbridge_gl_patch(r->dv.packer,r->enhanced_packed_texture,framebuffer,3840,2160,packets,count,flip);
}
bool dvbridge_render_dv_policy_resolve(struct dvbridge_renderer *r,pl_tex target,unsigned framebuffer,bool flip)
{
    const struct dvbridge_dv_policy_output *out=dvbridge_render_dv_policy_output(r);
    int width=0,height=0;
    if(!out || !dvbridge_geometry_raster(out->value.geometry,&width,&height) ||
       !target || target==out->intermediate || r->resolve_serial==UINT64_MAX ||
       target->params.w!=width || target->params.h!=height || !target->params.renderable ||
       target->params.format->type!=PL_FMT_UNORM ||
       (target->params.format->num_components!=3 && target->params.format->num_components!=4)){dvbridge_render_dv_policy_cancel(r);return false;}
    /* Transport uses RGB only. Match absent alpha to the real RGB8 framebuffer. */
    unsigned alpha_bits=target->params.format->num_components==3?0:8;
    for(unsigned i=0;i<4;i++)if(target->params.format->component_depth[i]!=(i==3?alpha_bits:8)){dvbridge_render_dv_policy_cancel(r);return false;}
    /* Pinned LP texture formats belong to the public GPU registry. An opaque
     * framebuffer wrap owns a distinct queried format, and cannot be unwrapped
     * as a texture. Its explicit pair remains the native owner's assertion. */
    for(int i=0;i<r->gpu->num_formats;i++)if(target->params.format==r->gpu->formats[i]){
        unsigned attachment;
        if(!pl_opengl_unwrap(r->gpu,target,NULL,NULL,&attachment) || attachment!=framebuffer){
            dvbridge_render_dv_policy_cancel(r);return false;
        }
        break;
    }
    if(!dv_final_framebuffer(framebuffer,alpha_bits)){dvbridge_render_dv_policy_cancel(r);return false;}
    if(r->dv.packed_target){
        if(r->dv.packed_target!=target || r->dv.packed_flip!=flip){dvbridge_render_dv_policy_cancel(r);return false;}
        r->dv.output.value.resolved=true;r->dv.output.value.final_target=target;
        r->dv.output.value.final_framebuffer=framebuffer;
        r->dv.output.resolve_serial=++r->resolve_serial;return true;
    }
    unsigned texture_target,count;
    pl_tex intermediate=out->intermediate;
    const uint32_t *packets=dvbridge_packets(r->pending,&count);
    bool composed=(r->dv.reference_curve || r->dv.enhanced_pixels) && r->dv.enhanced_overlay;
    bool fitting=false;
    if(intermediate && !r->dv.final_fitted){
        pl_rect2df crop;
        if(!picture_crop(&crop,out->value.geometry,intermediate)){
            dvbridge_render_dv_policy_cancel(r);return false;
        }
        fitting=intermediate->params.w!=width || intermediate->params.h!=height ||
            crop.x0 || crop.y0 || crop.x1!=width || crop.y1!=height;
    }
    bool ok;
    if(r->dv.ai_direct_target && r->dv.prepacked && r->dv.enhanced_plan.status==CB1_DVE_READY){
        ok=target==r->dv.ai_direct_target && framebuffer==r->dv.ai_direct_framebuffer && flip==r->dv.ai_direct_flip &&
            ai_patch_direct(r,framebuffer,packets,count,flip);
    }else if(r->dv.prepacked && r->dv.enhanced_plan.status==CB1_DVE_READY){
        ok=dve_copy_packed(r,framebuffer,flip,packets,count);
    }else if(!intermediate && r->dv.enhanced_pixels && r->enhanced_skip_aux &&
        r->dv.output.value.policy.adaptive!=DVBRIDGE_ADAPTIVE_A &&
        r->dv.output.value.expansion_reason==CB1_DVE_SOURCE_BOUND && !r->dv.ai_source && r->fragment_quad){
        /* Keep the guard, fusing native PQ recovery and transport in one draw. */
        ok=dve_pack_overlay(r,r->enhanced_input?r->enhanced_input:r->rgb,target,flip,packets,count,r->enhanced_linear);
    }else if(master_curve_ipt(&r->dv) || (r->fragment_quad && (composed || fitting))){
        ok=dve_pack_overlay(r,intermediate,target,flip,packets,count,false);
    }else{
        if(composed || fitting){
            intermediate=dve_compose(r,intermediate,composed);
            if(!intermediate){dv_last_use(r);dvbridge_render_dv_policy_cancel(r);return false;}
        }
        unsigned texture=pl_opengl_unwrap(r->gpu,intermediate,&texture_target,NULL,NULL);
        ok=texture_target==GL_TEXTURE_2D && dvbridge_gl_pack(r->dv.packer,texture,framebuffer,width,height,packets,count,flip);
    }
    bool fenced=dv_last_use(r);
    if(!ok || !fenced){dvbridge_render_dv_policy_cancel(r);return false;}
    r->dv.output.value.resolved=true;r->dv.output.value.final_target=target;
    r->dv.output.value.final_framebuffer=framebuffer;
    r->dv.output.resolve_serial=++r->resolve_serial;return true;
}
bool dvbridge_render_dv_policy_commit(struct dvbridge_renderer *r,
    const struct dvbridge_identity *id,pl_tex target,uint64_t serial)
{
    const struct dvbridge_dv_policy_output *out=dvbridge_render_dv_policy_output(r);
    if(!out || !out->value.resolved || !serial || serial!=out->resolve_serial || !target ||
       target!=out->value.final_target || !dvbridge_identity_equal(id,&out->value.identity) || !dvbridge_commit(r->context,r->pending))return false;
    /* A committed dark scene has a known zero curve. Keep it as the starting
     * point for the next picture, unlike missing analysis or a rejected expansion. */
    const bool dark=!r->dv.ai_source && r->dv.enhanced_plan.status==CB1_DVE_IDENTITY &&
        out->value.expansion_reason==CB1_DVE_DARK_SCENE;
    if(dark || (r->dv.enhanced_pixels && r->dv.enhanced_plan.status==CB1_DVE_READY)){
        r->enhanced_committed=r->dv.enhanced_plan;r->enhanced_pts=r->dv.pts;
        r->enhanced_stream=id->stream;r->enhanced_has_committed=true;
        r->enhanced_profile_id=r->dv.reference_profile_id;
        r->enhanced_profile_revision=r->dv.reference_profile_revision;
    }else r->enhanced_has_committed=false;
    /* All resolved authored Adaptive frames have finished analysis. The final
     * draw can still read image storage, which the ordered handoff protects. */
    bool handoff=r->dv.borrowed_storage && r->dv.enhanced_pixels && !r->dv.ai_source &&
        out->value.policy.adaptive!=DVBRIDGE_ADAPTIVE_A;
    r->sdr_l1_committed=r->sdr_l1_pending;
    const bool keep=r->dv.reference_curve && !r->dv.reference_writable &&
        r->dv.source_metadata && r->dv.reference_profile_id && r->dv.reference_profile_revision &&
        out->intermediate==r->rgb;
    void *source=keep?r->dv.source_metadata:NULL;
    if(keep)r->dv.source_metadata=NULL;
    r->reference_ceiling_receipt.profile=r->dv.reference_profile_id;
    r->reference_ceiling_receipt.revision=r->dv.reference_profile_revision;
    r->reference_ceiling_receipt.ceiling=r->dv.reference_ceiling;
    r->dv_committed=out->value;r->dv_has_committed=true;dvbridge_render_dv_policy_cancel(r);
    if(keep){
        r->reference_cache.metadata=source;
        r->reference_cache.bytes=r->dv.reference_source_bytes;
        r->reference_cache.profile_id=r->dv.reference_profile_id;
        r->reference_cache.profile_revision=r->dv.reference_profile_revision;
        r->reference_cache.source=r->dv.reference_source_key;
        r->reference_cache.film=r->rgb;
    }
    r->dv.ordered_handoff=handoff;return true;
}
bool dvbridge_render_dv_policy_committed(const struct dvbridge_renderer *r,struct dvbridge_dv_policy_snapshot *out)
{ if(!r || !out || !r->dv_has_committed)return false;*out=r->dv_committed;return true; }

static AVDOVIMetadata *ai_output_metadata(const struct cb1_ai_result *prediction,
    const struct pl_color_space *color,const unsigned margins[4],size_t *bytes)
{
    const struct cb1_l1l3 *raw=&prediction->raw;
    if(raw->l1_min>raw->l1_avg || raw->l1_avg>raw->l1_max ||
       (!raw->l1_max && !(prediction->source_flags & CB1_SOURCE_SDR_EXPANDED)) ||
       raw->l1_max>4095 || raw->l3_min>4095 || raw->l3_max>4095 || raw->l3_avg>4095)return NULL;
    AVDOVIMetadata *m=av_dovi_metadata_alloc(bytes);if(!m)return NULL;
    av_dovi_get_header(m)->disable_residual_flag=1;
    AVDOVIColorMetadata *c=av_dovi_get_color(m);c->signal_eotf=65535;
    /* Missing mastering data stays unknown. PQ capacity is a transport envelope. */
    double peak=color->hdr.max_luma;
    c->source_max_pq=isfinite(peak) && peak>0 && peak<=10000?dv_wire_code(dv_ideal_pq(peak)):4095;
    c->source_min_pq=(prediction->source_flags&CB1_SOURCE_HDR10PLUS) &&
        isfinite(color->hdr.min_luma) && color->hdr.min_luma>0 ?
        dv_wire_code(dv_ideal_pq(color->hdr.min_luma)) : 0;
    c->scene_refresh_flag=(prediction->source_flags&CB1_SOURCE_SCENE_REFRESH)!=0;m->num_ext_blocks=3;
    AVDOVIDmData *l1=av_dovi_get_ext(m,0),*l5=av_dovi_get_ext(m,1),*l3=av_dovi_get_ext(m,2);
    l1->level=1;l1->l1.min_pq=raw->l1_min;l1->l1.max_pq=raw->l1_max;l1->l1.avg_pq=raw->l1_avg;
    l5->level=5;l5->l5.left_offset=margins[0];l5->l5.right_offset=margins[1];
    l5->l5.top_offset=margins[2];l5->l5.bottom_offset=margins[3];
    l3->level=3;l3->dvbridge_raw_magic=0x41424456;l3->dvbridge_original_length=5;
    l3->l3.min_pq_offset=raw->l3_min;l3->l3.max_pq_offset=raw->l3_max;l3->l3.avg_pq_offset=raw->l3_avg;
    uint64_t bits=(uint64_t)raw->l3_min<<28|(uint64_t)raw->l3_max<<16|(uint64_t)raw->l3_avg<<4;
    for(unsigned i=0;i<5;++i)l3->dvbridge_original_bytes[i]=bits>>(32-8*i);
    return m;
}

/* Preserve native PQ for whole-frame rejection; publish expansion and its
 * content-only statistic alongside the native conversion. */
static struct pl_hook_res ai_enhanced_output(void *priv,const struct pl_hook_params *p)
{
    struct active_mask *mask=priv;struct dvbridge_renderer *r=mask->ai_renderer;
    const struct cb1_dv_enhanced_plan *plan=&r->dv.enhanced_plan;
    float curve[257],colors[67],bounds[2]={plan->master,plan->envelope},matrix[9];
    float master=dv_ideal_pq(plan->master);
    float display_peak=plan->target;
    uint32_t ai_flip=r->dv.ai_direct_flip;
    int guidance[2]={0};
    for(unsigned i=0;i<257;i++)curve[i]=plan->extra[i];
    for(unsigned i=0;i<67;i++){
        colors[i]=plan->color[i];guidance[0]|=colors[i]!=0;guidance[1]|=i>=2 && colors[i]!=0;
    }
    pl_matrix3x3 lms=pl_ipt_rgb2lms(pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020));
    for(unsigned i=0;i<3;i++)for(unsigned j=0;j<3;j++)matrix[j*3+i]=lms.m[i][j];
    struct pl_shader_var vars[]={
        {.var={.name="extra",.type=PL_VAR_FLOAT,.dim_v=1,.dim_m=1,.dim_a=257},.data=curve,.dynamic=true},
        {.var={.name="colors",.type=PL_VAR_FLOAT,.dim_v=1,.dim_m=1,.dim_a=67},.data=colors,.dynamic=true},
        {.var=pl_var_vec2("bounds"),.data=bounds,.dynamic=true},
        {.var=pl_var_float("master_pq"),.data=&master,.dynamic=true},
        {.var=pl_var_mat3("lms"),.data=matrix,.dynamic=true},
        {.var={.name="guidance",.type=PL_VAR_SINT,.dim_v=2,.dim_m=1,.dim_a=1},.data=guidance,.dynamic=true},
        {.var=pl_var_vec4("ai_area"),.data=mask->rect,.dynamic=true},
        {.var=pl_var_uint("ai_flip"),.data=&ai_flip,.dynamic=true},
        {.var=pl_var_float("display_peak"),.data=&display_peak,.dynamic=true},
    };
    struct pl_shader_desc desc[2];unsigned descriptors=0;
    const char *names[]={"pq_decode","pq_encode"};
    if(r->enhanced_pq_lookup)for(unsigned i=0;i<2;i++)desc[descriptors++]=(struct pl_shader_desc){
        .desc={.name=names[i],.type=PL_DESC_SAMPLED_TEX},
        .binding={.object=r->processing.pq_texture[i],.sample_mode=PL_TEX_SAMPLE_LINEAR}};
    char header[sizeof(dve_math)+512];
    /* Clipped RGB, positive LMS coefficients and expansion keep LUT inputs nonnegative. */
    snprintf(header,sizeof(header),"%s%s%s%s#define CB1_AI_NONNEGATIVE_PQ 1\n#define color_guidance (guidance.x!=0)\n#define hue_guidance (guidance.y!=0)\n%s",
        r->ai_enhanced_prepack?"#define CB1_AI_PREPACK 1\n":"",
        r->enhanced_pq_lookup?"#define CB1_DVE_PQ_LOOKUP 1\n":"",
        r->ai_enhanced_prepack && r->dv.ai_direct_lean?"#define CB1_AI_SKIP_AUX 1\n":"",
        r->ai_enhanced_prepack?"#define CB1_AI_QUAD_STATS 1\n":"",dve_math);
    struct pl_custom_shader shader={.input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
        .prelude=r->ai_enhanced_prepack?
            "#extension GL_KHR_shader_subgroup_basic:require\n#extension GL_KHR_shader_subgroup_quad:require\n"
            "layout(rgba16f,binding=0)writeonly uniform highp image2D cb1_ai_expanded;\n"
            "layout(rgba16ui,binding=1)writeonly uniform highp uimage2D cb1_ai_statistics;\n"
            "layout(rgba16f,binding=2)writeonly uniform highp image2D cb1_ai_native;\n":
            "layout(rgba32f,binding=0)writeonly uniform highp image2D cb1_ai_expanded;\n"
            "layout(r32f,binding=1)writeonly uniform highp image2D cb1_ai_statistics;\n",
        .header=header,.variables=vars,.num_variables=9,
        .descriptors=desc,.num_descriptors=descriptors,
        .body="{ivec2 pos=ivec2(gl_FragCoord.xy);if(ai_flip!=0u)pos.y=2159-pos.y;vec3 q=clamp(color.rgb,0.0,1.0);float s=-1.0;"
            "\n#ifdef CB1_AI_PREPACK\nimageStore(cb1_ai_native,pos,vec4(q,color.a));\n#endif\n"
            "bool bad=any(isnan(color.rgb))||any(isinf(color.rgb));"
            "if(!bad){vec3 rgb=vec3(decode_pq(q.r),decode_pq(q.g),decode_pq(q.b));"
            "float y=dot(rgb,vec3(.262700212,.677998072,.059301716));"
            "bool bound=y>bounds.x*1.0001+.001||max(rgb.r,max(rgb.g,rgb.b))>bounds.y*1.0001+.001;"
            "vec3 expanded=expansion(rgb);if(any(notEqual(expanded,rgb)))"
            "q=vec3(encode_pq(expanded.r),encode_pq(expanded.g),encode_pq(expanded.b));"
            "vec3 cone=lms*expanded;s=encode_pq(max(cone.r,max(cone.g,cone.b)));if(bound)s+=2.0;}"
            "\n#ifndef CB1_AI_SKIP_AUX\nimageStore(cb1_ai_expanded,pos,vec4(q,color.a));\n#endif\n"
            "\n#ifdef CB1_AI_QUAD_STATS\n"
            "bool inside=float(pos.x)>=ai_area.x&&float(pos.y)>=ai_area.y&&float(pos.x)<ai_area.z&&float(pos.y)<ai_area.w;"
            "float actual=s>=2.0?s-2.0:s;"
            "vec4 a=inside?vec4(bad?-2.0:s>=2.0?-1.0:actual,bad?0.0:actual,bad?0.0:actual,1.0):"
            "vec4(uintBitsToFloat(0x7f800000u),0.0,uintBitsToFloat(0xff800000u),0.0);"
            "vec4 b=subgroupQuadSwapHorizontal(a);"
            "a=vec4(min(a.x,b.x),a.y+b.y,max(a.z,b.z),a.w+b.w);b=subgroupQuadSwapVertical(a);"
            "a=vec4(min(a.x,b.x),a.y+b.y,max(a.z,b.z),a.w+b.w);"
            "if((pos.x&1)==0&&(pos.y&1)==0){uint flags=uint(a.w)|(a.x<-.5?8u:0u)|(a.x<-1.5?16u:0u);"
            "imageStore(cb1_ai_statistics,pos/2,uvec4(floor(clamp(vec3(a.x,a.y*.25,a.z),0.0,1.0)*65535.0+.5),flags));}\n"
            "#else\nimageStore(cb1_ai_statistics,pos,vec4(s));\n#endif\n"
            "\n#ifdef CB1_AI_PREPACK\ncolor.rgb=q;\n#endif\n}",
        .description="HDR10 Enhanced conversion and expansion"};
    bool ok=p->stage==PL_HOOK_OUTPUT && !pl_shader_is_compute(p->sh) && pl_shader_custom(p->sh,&shader);
    if(ok && ai_pack_output(r))return pack_active_area(mask,p);
    return (struct pl_hook_res){.failed=!ok,.output=PL_HOOK_SIG_NONE};
}

static struct pl_hook_res ai_native_transport(void *priv,const struct pl_hook_params *p)
{
    const struct active_mask *mask=priv;
    // The packed HDR10 fast path has not decoded YCbCr. Observe the actual
    // decoded/unscaled native picture without changing its carrier values.
    if(mask && mask->studio_peak){
        if(!pl_shader_custom(p->sh,&(struct pl_custom_shader){
            .input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
            .header="vec4 cb1_ai_peak_signal;\n",.body="cb1_ai_peak_signal=color;\n"}))
            return (struct pl_hook_res){.failed=true};
        struct pl_color_repr repr=p->repr;
        pl_shader_decode_color_ex(p->sh,&(struct pl_color_decode_args){.repr=&repr,.primaries=p->color.primaries});
        pl_shader_linearize(p->sh,&p->color);
        const float area[4]={p->rect.x0,p->rect.y0,p->rect.x1,p->rect.y1};
        pl_shader_cb1_sample_source_peak(p->sh,mask->studio_peak,&p->color,true,area);
        pl_shader_cb1_sample_peak(p->sh,mask->studio_peak,pl_raw_primaries_get(p->color.primaries),area);
        if(!pl_shader_custom(p->sh,&(struct pl_custom_shader){
            .input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,.body="color=cb1_ai_peak_signal;\n"}))
            return (struct pl_hook_res){.failed=true};
    }
    /* Native UNORM16 sampling to the carrier's 12-bit code normalization. */
    float scale=65535.f/65520.f;
    struct pl_shader_var v={.var=pl_var_float("ai_source_scale"),.data=&scale,.dynamic=true};
    bool ok=pl_shader_custom(p->sh,&(struct pl_custom_shader){
        .input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,.output_w=3840,.output_h=2160,
        .variables=&v,.num_variables=1,.body="color.rgb*=ai_source_scale;"});
    return (struct pl_hook_res){.failed=!ok,.output=PL_HOOK_SIG_COLOR,.sh=p->sh,
        .repr=pl_color_repr_rgb,.color=p->color,.components=3,.rect=p->rect};
}

static bool ai_render_pixels(struct dvbridge_renderer *r,
    const struct pl_frame *source,struct dvbridge_geometry g,
    pl_tex packed,bool flip,const struct dvbridge_native_overlay *overlay,
    struct direct_output *sdr)
{
    bool native=r->dv.active && r->dv.ai_source && r->dv.enhanced_plan.status==CB1_DVE_READY &&
        r->enhanced_rgb && ((r->spatial_fit && !r->target_identity) ||
            r->enhanced_rgb->params.w!=3840 || r->enhanced_rgb->params.h!=2160);
    if(native){
        pl_fmt fmt=pl_find_fmt(r->gpu,PL_FMT_FLOAT,4,32,32,PL_FMT_CAP_SAMPLEABLE|PL_FMT_CAP_RENDERABLE);
        if(!fmt || !pl_tex_recreate(r->gpu,&r->native_picture,pl_tex_params(
            .w=g.source_width,.h=g.source_height,.format=fmt,.sampleable=true,.renderable=true)))return false;
        g=source_geometry(g);
    }
    bool fused=r->dv.active && r->dv.ai_source &&
        r->dv.enhanced_plan.status==CB1_DVE_READY && r->ai_enhanced_fused;
    bool prepack=fused && r->ai_enhanced_prepack;
    bool direct=prepack && r->dv.ai_direct_target;
    if(direct)flip=r->dv.ai_direct_flip;
    if(!packed && !prepack && !p5_preserve_backing(r))return false;
    pl_tex rgb=native?r->native_picture:prepack?r->ai_enhanced_native:r->rgb;
    pl_tex effective=sdr?sdr->texture:packed?packed:direct?r->dv.ai_direct_target:prepack?r->ai_enhanced_packed:rgb;
    /* Keep the native PQ result at FP32 precision for shared validation. */
    struct pl_frame image=*source,target={.num_planes=1,
        .planes={{.texture=effective,
            .flipped=sdr?sdr->flip:(packed || direct) && flip,.components=4,.component_mapping={0,1,2,3}}},
        .repr=pl_color_repr_rgb,.color=source->color,.crop={g.x,g.y,g.x+g.width,g.y+g.height}};
    if(sdr){
        target.color=*sdr->sdr_target;
        target.repr.levels=sdr->limited?PL_COLOR_LEVELS_LIMITED:PL_COLOR_LEVELS_FULL;
        target.repr.bits.sample_depth=target.repr.bits.color_depth=sdr->bits;
    }
    if(source->color.transfer==PL_COLOR_TRC_HLG){
        image.color=cb1_hlg_reference_color(PL_COLOR_TRC_HLG);
        target.color=cb1_hlg_reference_color(PL_COLOR_TRC_PQ);
    }
    int width,height;
    if(!dvbridge_geometry_raster(g,&width,&height))return false;
    if(packed || prepack || (!sdr && !native && r->spatial_fit)){
        /* Cover transport borders without materializing a padded RGB image. */
        if(!picture_crop(&image.crop,g,image.planes[0].texture))return false;
        target.crop=(pl_rect2df){0,0,width,height};
    }
    bool raw=false;
#ifdef CB1_HAS_HDR10_AI
    raw=source->color.transfer==PL_COLOR_TRC_PQ && packed && r->target_identity && !r->dv.active && !overlay &&
        g.source_width==3840 && g.source_height==2160 && !g.x && !g.y && g.width==3840 && g.height==2160 &&
        source->crop.x0==0 && source->crop.y0==0 &&
        source->num_planes>1 && cb1_hdr10_ingress_validate(source)==CB1_AI_READY &&
        source->planes[1].texture->params.w==1920 && source->planes[1].texture->params.h==1080;
#endif
    struct pl_render_params params=pl_render_default_params;
    params.cb1_fast_chroma=true;
    if (r->processing_optimizations && cb1_processing_prepare(&r->processing,r->gpu,
            source,NULL,0,false,CB1_PROCESSING_ALL&~r->processing_failed_groups))
        params.cb1_processing=&r->processing.view;
    params.min_fbo_precision=32;params.peak_detect_params=NULL;params.dither_params=NULL;
    params.frame_mixer=NULL;params.skip_caching_single_frame=true;params.border=PL_CLEAR_SKIP;
    params.cb1_nearest_identity=true;params.cb1_stable_pq=true;params.cb1_fp32_scaler_lut=true;
    params.sigmoid_params=NULL;params.disable_linear_scaling=raw;
    if(sdr)sdr_final_params(&params,&image);
    /* Integer placement needs no intermediate RGB image. Keep the existing
     * packed RGB transform, including GUI and out-of-gamut handling. */
    const bool placed=packed && !r->dv.active && g.height==g.source_height &&
        dvbridge_renderer_can_fit_hdr10_rows(r,source,g);
    if(!placed && !sdr && r->spatial_fit && !r->target_identity && !native && !fused && image.num_planes>1){
        pl_fmt fmt=pl_find_fmt(r->gpu,PL_FMT_FLOAT,4,32,32,PL_FMT_CAP_SAMPLEABLE|PL_FMT_CAP_RENDERABLE);
        if(!fmt || !pl_tex_recreate(r->gpu,&r->native_picture,pl_tex_params(
            .w=g.source_width,.h=g.source_height,.format=fmt,.sampleable=true,.renderable=true)))return false;
        struct pl_frame decoded={.num_planes=1,
            .planes={{.texture=r->native_picture,.components=4,.component_mapping={0,1,2,3}}},
            .repr=pl_color_repr_rgb,.color=target.color,.crop={0,0,g.source_width,g.source_height}};
        struct pl_frame full_source=*source;
        full_source.color=image.color;
        full_source.crop=(pl_rect2df){0,0,g.source_width,g.source_height};
        if(!pl_render_image(r->renderer,&full_source,&decoded,&params))return false;
        image=decoded;
        if(!picture_crop(&image.crop,g,image.planes[0].texture))return false;
        params.cb1_processing=NULL;
    }
    struct active_mask mask={.rect={g.x,g.y,g.x+g.width,g.y+g.height},.flip=flip,.source_domain=raw};
    if(sdr){
        // The film draw is clipped to its target rectangle, even when flipped.
        mask.rect[0]=mask.rect[1]=0;
        mask.rect[2]=width;mask.rect[3]=height;
    }
    mask.ai_renderer=fused?r:NULL;
    // Observe the actual input to read-only generated-DV mapping too.
    // SDR expansion already sampled its target, and staged HDR->SDR will
    // sample its own final resolve rather than this reconstructed backing.
    if(sdr || (!r->sdr_reconstruction && !r->studio_peak_expansion))
        mask.studio_peak=r->studio_peak;
    mask.overlay=overlay;
    mask.gui_quad=overlay && overlay->optimized && !overlay->input_pq && r->fragment_quad;
    mask.straight_overlay=r->optimized_dv && overlay && !overlay->input_pq;
    // Enhanced analysis consumes normalized PQ, including on the FP32 fallback.
    if(!sdr && !packed && !fused && r->dv.active && r->dv.ai_source &&
       r->dv.enhanced_plan.status==CB1_DVE_READY)
        mask.maximum_pq=1.0f;
    if(packed)mask.packets=dvbridge_packets(r->pending,&mask.count);
    const uint32_t empty_packets[640]={0};
    if(prepack)mask.packets=empty_packets;
    const struct pl_hook reference={.stages=PL_HOOK_OUTPUT,.input=PL_HOOK_SIG_COLOR,
        .priv=&mask,.hook=packed?pack_active_area:mask_active_area,
        .signature=packed?0x4342314149500001ULL:0x4342314149520001ULL};
    const struct pl_hook expansion={.stages=PL_HOOK_OUTPUT,.input=PL_HOOK_SIG_COLOR,
        .priv=&mask,.hook=ai_enhanced_output,.signature=prepack?0x4342314149450002ULL:0x4342314149450001ULL};
    const struct pl_hook native_transport={.stages=PL_HOOK_NATIVE,.input=PL_HOOK_SIG_COLOR,
        .priv=&mask,.hook=ai_native_transport,.signature=0x43423141494e0001ULL};
    const struct pl_hook *hooks[]={&native_transport,&reference,&expansion};
    params.hooks=raw?hooks:hooks+1;params.num_hooks=raw || fused?2:1;
    const struct pl_hook intermediate={.stages=PL_HOOK_SCALED,.input=PL_HOOK_SIG_COLOR,
        .hook=sdr_intermediate,.signature=0x4342315344520002ULL};
    const struct pl_hook *sdr_hooks[]={&reference,&intermediate,sdr?&sdr->hook:NULL};
    if(sdr){params.hooks=sdr_hooks;params.num_hooks=sdr->custom_gamma?3:2;}
    pl_tex clear_target=sdr?effective:rgb;
    if(!packed && (g.x || g.y || g.width!=clear_target->params.w || g.height!=clear_target->params.h)){
        // Blank the carrier in signal range before drawing only the film.
        const float black=sdr?sdr->sdr_gamma[1]:0;
        pl_tex_clear(r->gpu,clear_target,(float[4]){black,black,black,1});
        if(fused){
            pl_tex_clear(r->gpu,r->enhanced_rgb,(float[4]){0,0,0,1});
            pl_tex_clear_ex(r->gpu,r->ai_enhanced_stats,(union pl_clear_color){0});
        }
    }
    GLint bindings[3][6];
    const GLenum queries[]={GL_IMAGE_BINDING_NAME,GL_IMAGE_BINDING_LEVEL,GL_IMAGE_BINDING_LAYERED,
        GL_IMAGE_BINDING_LAYER,GL_IMAGE_BINDING_ACCESS,GL_IMAGE_BINDING_FORMAT};
    if(fused){
        for(unsigned unit=0;unit<(prepack?3:2);unit++)for(unsigned i=0;i<6;i++)glGetIntegeri_v(queries[i],unit,&bindings[unit][i]);
        glBindImageTexture(0,r->enhanced_texture,0,GL_FALSE,0,GL_WRITE_ONLY,prepack?GL_RGBA16F:GL_RGBA32F);
        glBindImageTexture(1,r->ai_enhanced_stats_texture,0,GL_FALSE,0,GL_WRITE_ONLY,
            prepack?GL_RGBA16UI:GL_R32F);
        if(prepack)glBindImageTexture(2,r->ai_enhanced_native_texture,0,GL_FALSE,0,GL_WRITE_ONLY,GL_RGBA16F);
    }
    bool ok=render_image(r,&image,&target,&params,&mask,NULL,false,sdr?sdr->curve:NULL);
    if(fused){
        glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT|GL_TEXTURE_FETCH_BARRIER_BIT|GL_FRAMEBUFFER_BARRIER_BIT);
        for(unsigned unit=0;unit<(prepack?3:2);unit++)glBindImageTexture(unit,bindings[unit][0],bindings[unit][1],
            bindings[unit][2],bindings[unit][3],bindings[unit][4],bindings[unit][5]);
        ok=ok && glGetError()==GL_NO_ERROR;
    }
    if(!ok)return false;
    r->reconstructed_color=target.color;
    r->dv.output.intermediate=packed || sdr?NULL:rgb;
    if(sdr)r->direct_output=true;
    r->dv.final_fitted=!native;
    r->ready=true;return true;
}

static struct dvbridge_candidate *ai_prepare_candidate(struct dvbridge_renderer *r,
    const AVDOVIMetadata *metadata,size_t bytes,const struct cb1_ai_result *prediction,
    struct dvbridge_geometry geometry)
{
    const struct dvbridge_geometry carrier=carrier_geometry(geometry);
    bool force=!r->dv_has_committed || r->dv_committed.identity.stream!=prediction->id.stream ||
        r->dv_committed.identity.revision!=prediction->id.revision;
    if ((prediction->source_flags&CB1_SOURCE_SDR_EXPANDED) && r->dv_has_committed &&
        r->sdr_l1_committed.id.stream==prediction->id.stream) {
        const struct dvbridge_geometry previous=carrier_geometry(r->dv_committed.geometry);
        const AVDOVIDmData *l5=av_dovi_find_level(metadata,5);
        const unsigned *m=r->dv_committed.margins;
        /* Renderer/GUI rekeys do not mark a new scene when the actual carrier
         * and active area stay unchanged. Core still owns PTS gaps and overlay edges. */
        if (previous.ignore_l5==carrier.ignore_l5 && previous.width==carrier.width &&
            previous.height==carrier.height && (carrier.ignore_l5 || (l5 &&
            m[0]==l5->l5.left_offset && m[1]==l5->l5.right_offset &&
            m[2]==l5->l5.top_offset && m[3]==l5->l5.bottom_offset)))
            force=false;
    }
    if (prediction->source_flags&CB1_SOURCE_SDR_EXPANDED)
        force|=(prediction->source_flags&CB1_SOURCE_SCENE_REFRESH)!=0;
    return dvbridge_prepare_output(r->context,metadata,bytes,prediction->pts,carrier,false,force);
}

static bool ai_enhanced_plan(struct cb1_dv_enhanced_plan *plan,
    AVDOVIMetadata *metadata,size_t bytes,const struct cb1_ai_result *prediction,
    const struct pl_color_space *color,const struct dvbridge_policy *policy)
{
    struct dvbridge_creative_plan creative;
    if(dvbridge_creative_resolve(&creative,metadata,bytes,policy)==DVBRIDGE_CREATIVE_INVALID)return false;
    struct cb1_dv_enhanced_source guidance={.master=color->hdr.max_luma>0?color->hdr.max_luma:10000,
        .l1_present=creative.l1_present};
    memcpy(guidance.analysis,creative.analysis,sizeof(guidance.analysis));
    return cb1_dv_enhanced_build_ai(plan,&guidance,policy)!=CB1_DVE_INVALID;
}

/* HDR10 enters the shared executor as PQ pixels, never synthetic DV reshaping. */
static pl_tex ai_enhanced(struct dvbridge_renderer *r,const struct dvbridge_policy *policy,
    const struct cb1_ai_result *prediction,const struct pl_frame *source,struct dvbridge_geometry g,
    AVDOVIMetadata *metadata,size_t bytes,const unsigned margins[4],pl_tex direct,bool flip,
    const struct dvbridge_native_overlay *overlay)
{
    struct cb1_dv_enhanced_plan plan;
    if(!ai_enhanced_plan(&plan,metadata,bytes,prediction,&source->color,policy)){
        av_free(metadata);return NULL;
    }
    bool reset=!r->enhanced_has_committed || r->enhanced_stream!=prediction->id.stream ||
        prediction->pts<r->enhanced_pts || prediction->pts-r->enhanced_pts>1;
    cb1_dv_enhanced_transition(&plan,&r->enhanced_committed,prediction->pts-r->enhanced_pts,reset);
    bool pixels=plan.status==CB1_DVE_READY;
    r->enhanced_linear=false;
    r->enhanced_authored=false;
    r->enhanced_skip_aux=false;
    r->enhanced_authored_curve=false;
    if(!r->owner){av_free(metadata);return NULL;}
    bool native=pixels && ((r->spatial_fit && !r->target_identity) ||
        g.source_width!=3840 || g.source_height!=2160);
    bool allocated=pixels?dve_allocate(r,native?g.source_width:3840,native?g.source_height:2160,!native,false,-1):dv_allocate_transport(r);
    if(!allocated && pixels && r->ai_enhanced_fused && !pl_gpu_is_failed(r->gpu)){
        r->ai_fusion_failed=true;
        allocated=dve_allocate(r,3840,2160,false,false,-1);
    }
    if(!allocated){av_free(metadata);return NULL;}
    if(direct && pixels && !native && !r->ai_enhanced_prepack){av_free(metadata);return NULL;}
    struct dvbridge_dv_slot *s=&r->dv;
    s->active=true;s->ai_source=true;s->pts=prediction->pts;
    s->output_metadata=metadata;s->output_bytes=bytes;
    s->enhanced_pixels=true;s->enhanced_plan=plan;
    s->ai_direct_target=direct;s->ai_direct_flip=direct && flip;
    s->ai_direct_lean=direct && pixels && !overlay && !native;
    s->enhanced_overlay=overlay!=NULL;if(overlay)s->overlay=*overlay;
    bool rendered=ai_render_pixels(r,source,g,NULL,false,overlay,NULL);
    if(!rendered && !direct && pixels && r->ai_enhanced_fused && !pl_gpu_is_failed(r->gpu)){
        /* Same-context retry keeps all submitted resources leased until the
         * final fence. Only the optional fusion is disabled. */
        r->ai_fusion_failed=true;r->ai_enhanced_fused=r->ai_enhanced_prepack=false;
        pl_renderer_reset_errors(r->renderer,NULL);
        rendered=dve_program(r,r->enhanced_pq_lookup) && ai_render_pixels(r,source,g,NULL,false,NULL,NULL);
    }
    if(!rendered){
        dv_last_use(r);dvbridge_render_dv_policy_cancel(r);return NULL;
    }
    s->output.value=(struct dvbridge_dv_policy_snapshot){
        .identity={prediction->id.stream,prediction->id.picture,prediction->id.revision},.policy=*policy,
        .output_generation=DVBRIDGE_ETSI_LEGACY_LITERAL,.geometry=g,.container=source->color,
        .nominal_max_nits=source->color.hdr.max_luma,.pixel_algorithm=CB1_DVE_ALGORITHM,
        .expansion_reason=plan.reason,.source_reference_nits=source->color.hdr.max_luma,
        .display_reference_nits=plan.target,
        .l1={prediction->raw.l1_min,prediction->raw.l1_max,prediction->raw.l1_avg},
        .source_pq={0,av_dovi_get_color(metadata)->source_max_pq}};
    memcpy(s->output.value.margins,margins,sizeof(s->output.value.margins));
    r->pending=ai_prepare_candidate(r,metadata,bytes,prediction,g);
    s->output.output_metadata=metadata;s->output.bytes=bytes;s->output.candidate=r->pending;
    r->policy_ready=false;r->packed=false;
    if(!r->pending){dv_last_use(r);dvbridge_render_dv_policy_cancel(r);return NULL;}
    if(pixels){
        s->output.value.nominal_max_nits=plan.envelope;
        const unsigned native_margins[4]={0};
        if(!dve_run(r,&plan,r->ai_enhanced_fused?r->ai_enhanced_stats:native?r->native_picture:r->rgb,
            native?native_margins:margins)){
            dv_last_use(r);dvbridge_render_dv_policy_cancel(r);return NULL;
        }
        s->output.intermediate=r->enhanced_rgb;s->ready=r->ready=false;
    }else{
        if(!dv_last_use(r)){dvbridge_render_dv_policy_cancel(r);return NULL;}
        s->ready=r->ready=true;
    }
    return s->output.intermediate;
}

/* A full-raster no-headroom plan changes metadata only, not HDR10 pixels. */
static bool ai_identity_transport(const struct dvbridge_policy *policy,const struct pl_frame *source,
    const struct dvbridge_geometry *g,const struct dvbridge_native_overlay *overlay)
{
#ifdef CB1_HAS_HDR10_AI
    if(!policy || policy->mode!=DVBRIDGE_MODE_ENHANCED_DV || policy->adaptive!=DVBRIDGE_ADAPTIVE_A ||
       dvbridge_policy_validate(policy)!=DVBRIDGE_POLICY_VALID || !source || !g || overlay ||
       g->source_width!=3840 || g->source_height!=2160 || g->x || g->y || g->width!=3840 || g->height!=2160 ||
       source->crop.x0 || source->crop.y0 || source->num_planes<2 || cb1_hdr10_ingress_validate(source)!=CB1_AI_READY ||
       source->planes[1].texture->params.w!=1920 || source->planes[1].texture->params.h!=1080)return false;
    double master=source->color.hdr.max_luma;
    if(!isfinite(master) || master<0 || master>10000)return false;
    if(!master)master=10000;
    return master>10 && policy->tv.peak_nits<=master;
#else
    (void)policy;(void)source;(void)g;(void)overlay;return false;
#endif
}

bool dvbridge_renderer_can_fit_hdr10_rows(const struct dvbridge_renderer *r,
    const struct pl_frame *source,struct dvbridge_geometry g)
{
    float crop[4],dest[4];
    if(!r || !source || !r->optimized_dv || !r->spatial_fit || r->studio_peak ||
       g.full_source_zoom || g.source_width!=3840 || g.source_width!=g.width || g.x ||
       g.target_width!=3840 || g.target_height!=2160 || g.source_height%2 ||
       g.height>g.source_height || g.height<=0 || g.y<=0 || g.y>g.target_height ||
       !dvbridge_geometry_source(g,crop) || !dvbridge_geometry_destination(g,dest) ||
       crop[0] || crop[1] || crop[2]!=g.source_width || crop[3]!=g.source_height ||
       dest[0] || dest[2]!=g.width || floorf(dest[1])!=g.y || ceilf(dest[3])!=g.y+g.height ||
       (g.height==g.source_height ? dest[1]!=g.y || dest[3]!=g.y+g.height : !g.linear_zoom) ||
       source->acquire || source->release || source->field || source->film_grain.type ||
       source->rotation || source->num_overlays || source->profile.len || source->icc || source->lut ||
       source->enhancement_layer || source->repr.dovi || source->color.primaries!=PL_COLOR_PRIM_BT_2020 ||
       source->color.transfer!=PL_COLOR_TRC_PQ ||
       source->crop.x1!=g.source_width || source->crop.y1!=g.source_height ||
       source->crop.x0 || source->crop.y0 || source->num_planes!=2 ||
       source->repr.sys!=PL_COLOR_SYSTEM_BT_2020_NC ||
       source->repr.levels!=PL_COLOR_LEVELS_LIMITED ||
       source->repr.bits.sample_depth!=16 || source->repr.bits.color_depth!=10 ||
       source->repr.bits.bit_shift!=6 || source->planes[1].component_mapping[1]!=2)
        return false;
    for(int i=0;i<2;++i){
        const struct pl_plane *p=&source->planes[i];
        if(!p->texture || p->address_mode!=PL_TEX_ADDRESS_CLAMP)return false;
        const struct pl_tex_params *t=&p->texture->params;
        if(p->flipped || p->shift_x || p->shift_y || p->components!=i+1 ||
           p->component_mapping[0]!=i || t->d || !t->sampleable ||
           t->w!=(g.source_width>>i) || t->h!=(g.source_height>>i) ||
           t->format->sample_order[0]!=0 || (i && t->format->sample_order[1]!=1) ||
           t->format->type!=PL_FMT_UNORM || t->format->num_components!=i+1 ||
           t->format->component_depth[0]!=16 ||
           (i && (t->format->component_depth[1]!=16 || !(t->format->caps&PL_FMT_CAP_LINEAR))))
            return false;
    }
    return true;
}

/* BT.2020 NC decode is affine in the encoded domain. Reconstruct the chroma
 * of each source row before interpolating, just as when fitting decoded RGB. */
static bool fit_hdr10_rows(struct dvbridge_renderer *r,const struct pl_frame *source,
    struct dvbridge_geometry g,pl_tex packed,bool flip,const struct dvbridge_native_overlay *overlay)
{
    float dest[4];
    pl_dispatch dp=picture_dispatch(r);
    if(!dp || !dvbridge_geometry_destination(g,dest) || (!packed && !p5_preserve_backing(r)))
        return false;
    const struct pl_shader_desc planes[]={
        {.desc={.name="fit_y",.type=PL_DESC_SAMPLED_TEX},
         .binding={.object=source->planes[0].texture,.sample_mode=PL_TEX_SAMPLE_NEAREST}},
        {.desc={.name="fit_uv",.type=PL_DESC_SAMPLED_TEX},
         .binding={.object=source->planes[1].texture,.sample_mode=PL_TEX_SAMPLE_LINEAR}}};
    /* Interpolate the small phase drift independently of the integer row. */
    const float span=dest[3]-dest[1];
    const float rows[]={dest[1],(g.source_height-span)/span,g.y,g.y+g.height};
    const struct pl_shader_var var={.var=pl_var_vec4("fit_rows"),.data=rows,.dynamic=true};
    pl_dispatch_reset_frame(dp);
    pl_shader sh=pl_dispatch_begin(dp);
    bool ok=sh && pl_shader_custom(sh,&(struct pl_custom_shader){
        .description="Fit bilinear P010 rows to TV-led picture",
        .output=PL_SHADER_SIG_COLOR,.descriptors=planes,.num_descriptors=2,
        .variables=&var,.num_variables=1,
        .prelude=flip?"#define CB1_FLIP_FIT 1\n":NULL,
        .body="vec2 pos=gl_FragCoord.xy; ivec2 size=textureSize(fit_y,0);\n"
              "#ifdef CB1_FLIP_FIT\npos.y=2160.0-pos.y;\n#endif\n"
              "float shift=(pos.y-fit_rows.x)*fit_rows.y-fit_rows.x;"
              "int y=int(pos.y)+int(floor(shift));"
              "ivec2 a=ivec2(int(pos.x),clamp(y,0,size.y-1));"
              "ivec2 b=ivec2(a.x,clamp(y+1,0,size.y-1));"
              "vec3 lo=vec3(texelFetch(fit_y,a,0).r,textureLod(fit_uv,(vec2(a)+0.5)/vec2(size),0.0).rg);"
              "vec3 hi=vec3(texelFetch(fit_y,b,0).r,textureLod(fit_uv,(vec2(b)+0.5)/vec2(size),0.0).rg);"
              "color=vec4(mix(lo,hi,fract(shift)),1.0);"});
    if(ok){
        struct pl_color_repr repr=source->repr;
        pl_shader_decode_color_ex(sh,&(struct pl_color_decode_args){.repr=&repr,.primaries=source->color.primaries});
        if(packed){
            struct active_mask mask={.rect={g.x,g.y,g.x+g.width,g.y+g.height},
                .raster={g.target_width,g.target_height},.flip=flip,.overlay=overlay,.fitted_gui=true};
            mask.packets=dvbridge_packets(r->pending,&mask.count);
            const struct pl_hook_params params={.stage=PL_HOOK_OUTPUT,.sh=sh,.dispatch=dp};
            ok=mask.packets && !pack_active_area(&mask,&params).failed;
        }else{
            ok=pl_shader_custom(sh,&(struct pl_custom_shader){
                .input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
                .body="if(gl_FragCoord.y<fit_rows.z || gl_FragCoord.y>=fit_rows.w) color=vec4(0,0,0,1);"});
        }
        if(ok)ok=pl_dispatch_finish(dp,pl_dispatch_params(.shader=&sh,.target=packed?packed:r->rgb));
    }
    pl_dispatch_abort(dp,&sh);
    return ok;
}

static pl_tex render_hdr10_ai(struct dvbridge_renderer *r,const struct dvbridge_policy *policy,
    const struct cb1_ai_result *prediction,const struct pl_frame *source,const struct dvbridge_geometry *geometry,
    pl_tex packed,bool flip,const struct dvbridge_native_overlay *overlay)
{
    struct pl_frame hlg;
    const bool expanded = prediction && (prediction->source_flags & CB1_SOURCE_SDR_EXPANDED);
    if (expanded && (!r || !policy || policy->mode != DVBRIDGE_MODE_STANDARD ||
        !cb1_sdr_expansion_matches_dv(r->sdr_expansion, prediction, source))) return NULL;
    const bool original_hlg=source && source->color.transfer==PL_COLOR_TRC_HLG;
    if(original_hlg){
        if(!policy || policy->mode!=DVBRIDGE_MODE_STANDARD || source->repr.dovi ||
           source->enhancement_layer || source->color.primaries!=PL_COLOR_PRIM_BT_2020)return NULL;
        hlg=*source;hlg.color=cb1_hlg_reference_color(PL_COLOR_TRC_HLG);source=&hlg;
    }
    if(r){r->l2_trims_disabled=false;dvbridge_renderer_set_cmv40(r,NULL);r->cmv40_status=CB1_CMV40_OFF;}
    if(!r || !geometry)return NULL;
    if(r->dv.active){dvbridge_render_dv_policy_cancel(r);return NULL;}
    if(!configure_target(r,*geometry))return NULL;
    bool identity=packed && ai_identity_transport(policy,source,geometry,overlay);
    if((!packed || !policy || (policy->mode!=DVBRIDGE_MODE_STANDARD && !identity)) && !ensure_rgb(r))return NULL;
    dvbridge_render_policy_cancel(r);dvbridge_candidate_destroy(r->pending);r->pending=NULL;r->packed=false;
    if(!policy || !prediction || !source || !geometry || prediction->id.revision!=policy->revision ||
       !isfinite(prediction->pts) || (!expanded && prediction->pts<0) || dvbridge_policy_validate(policy)!=DVBRIDGE_POLICY_VALID ||
       (policy->mode!=DVBRIDGE_MODE_STANDARD && policy->mode!=DVBRIDGE_MODE_ENHANCED_DV) ||
       source->rotation || source->num_overlays ||
       source->profile.len || source->icc || source->lut || source->enhancement_layer || source->repr.dovi ||
       (source->repr.sys!=PL_COLOR_SYSTEM_RGB && source->repr.sys!=PL_COLOR_SYSTEM_BT_2020_NC) ||
       (source->color.transfer!=PL_COLOR_TRC_PQ && !original_hlg) ||
       source->color.primaries!=PL_COLOR_PRIM_BT_2020 || source->num_planes<1 || source->num_planes>4 ||
       !isfinite(source->color.hdr.max_luma) || !isfinite(source->color.hdr.min_luma) ||
       !isfinite(source->color.hdr.max_cll) || !isfinite(source->color.hdr.max_fall) ||
       source->color.hdr.min_luma<0 || source->color.hdr.max_luma<0 || source->color.hdr.max_luma>10000 ||
       (source->color.hdr.max_luma>0 && source->color.hdr.min_luma>source->color.hdr.max_luma) ||
       source->crop.x1-source->crop.x0!=geometry->source_width ||
       source->crop.y1-source->crop.y0!=geometry->source_height)return NULL;
    for(int i=0;i<source->num_planes;++i)if(!source->planes[i].texture)return NULL;
    const struct dvbridge_geometry g=*geometry;
    if(g.source_width<=0 || g.source_width>3840 || g.source_height<=0 || g.source_height>2160 ||
       g.x<0 || g.y<0 || g.x>r->target_width || g.y>r->target_height ||
       g.width<=0 || g.width>r->target_width-g.x || g.height<=0 || g.height>r->target_height-g.y ||
       ((!g.crop[2] && !g.crop[3]) && ((g.x&1) || (g.width&1) ||
        fabs((double)g.width*g.source_height/g.source_width-g.height)>1.01)))return NULL;
    unsigned margins[4]={g.x,r->target_width-g.x-g.width,g.y,r->target_height-g.y-g.height};size_t bytes;
    const struct pl_color_space normalized_color=original_hlg?cb1_hlg_reference_color(PL_COLOR_TRC_PQ):source->color;
    struct cb1_sdr_l1_history sdr_history={0};
    struct cb1_ai_result signalled;
    if (expanded) {
        cb1_sdr_l1_stabilize(&r->sdr_l1_committed,prediction,g.source_width,g.source_height,
                             normalized_color.hdr.max_luma,&sdr_history,&signalled);
        prediction=&signalled; /* raw measurement remains owned by the caller */
    }
    AVDOVIMetadata *metadata=ai_output_metadata(prediction,&normalized_color,output_area(&g,margins),&bytes);if(!metadata)return NULL;
    struct cb1_dv_enhanced_plan identity_plan;
    if(identity && (!ai_enhanced_plan(&identity_plan,metadata,bytes,prediction,&source->color,policy) ||
        identity_plan.status!=CB1_DVE_IDENTITY || identity_plan.reason!=CB1_DVE_NO_HEADROOM)){
        av_free(metadata);return NULL;
    }
    if(policy->mode==DVBRIDGE_MODE_ENHANCED_DV && !identity)
        return ai_enhanced(r,policy,prediction,source,g,metadata,bytes,margins,packed,flip,overlay);
    if(!r->owner || !dv_allocate_transport(r)){av_free(metadata);return NULL;}
    /* Standard metadata is already complete; the output hook needs its exact packets. */
    if(packed && !(r->pending=ai_prepare_candidate(r,metadata,bytes,prediction,g))){
        r->dv.active=true;dvbridge_render_dv_policy_cancel(r);av_free(metadata);return NULL;
    }
    const bool fitted=g.linear_zoom && !original_hlg && !expanded && policy->mode==DVBRIDGE_MODE_STANDARD &&
        dvbridge_renderer_can_fit_hdr10_rows(r,source,g) &&
        (!packed || !overlay || !overlay->input_pq) &&
        fit_hdr10_rows(r,source,g,packed,flip,overlay);
    if(fitted){
        r->reconstructed_color=source->color;
        r->dv.output.intermediate=packed?NULL:r->rgb;
        r->dv.final_fitted=true;
        r->ready=true;
    }else if((packed && g.linear_zoom) || !ai_render_pixels(r,source,g,packed,flip,overlay,NULL)){
        r->dv.active=true;dv_last_use(r);dvbridge_render_dv_policy_cancel(r);
        av_free(metadata);return NULL;
    }
    struct dvbridge_dv_slot *s=&r->dv;s->active=true;s->pts=prediction->pts;
    s->output.value=(struct dvbridge_dv_policy_snapshot){
        .identity={prediction->id.stream,prediction->id.picture,prediction->id.revision},.policy=*policy,
        .source_cm_version=0,.output_generation=DVBRIDGE_ETSI_LEGACY_LITERAL,.geometry=g,
        .container=r->reconstructed_color,.nominal_target=normalized_color,
        .nominal_max_nits=normalized_color.hdr.max_luma};
    s->output.value.source_pq[0]=av_dovi_get_color(metadata)->source_min_pq;
    s->output.value.source_pq[1]=av_dovi_get_color(metadata)->source_max_pq;
    if(identity){
        s->ai_source=s->enhanced_pixels=true;s->enhanced_plan=identity_plan;
        s->output.value.pixel_algorithm=CB1_DVE_ALGORITHM;
        s->output.value.expansion_reason=identity_plan.reason;
        s->output.value.source_reference_nits=source->color.hdr.max_luma;
        s->output.value.display_reference_nits=identity_plan.target;
    }
    memcpy(s->output.value.margins,margins,sizeof(margins));r->policy_ready=false;
    s->output_metadata=metadata;s->output_bytes=bytes;
    if(!packed)r->pending=ai_prepare_candidate(r,metadata,bytes,prediction,g);
    if(!r->pending || !dv_last_use(r)){dvbridge_render_dv_policy_cancel(r);return NULL;}
    s->output.output_metadata=metadata;s->output.bytes=bytes;s->output.candidate=r->pending;
    s->packed_target=packed;s->packed_flip=flip;
    s->output.value.l1[0]=prediction->raw.l1_min;s->output.value.l1[1]=prediction->raw.l1_max;
    s->output.value.l1[2]=prediction->raw.l1_avg;s->ready=true;
    r->sdr_l1_pending=sdr_history;
    r->packed=packed!=NULL;return packed?packed:s->output.intermediate;
}

pl_tex dvbridge_render_hdr10_ai_rgb(struct dvbridge_renderer *r,const struct dvbridge_policy *policy,
    const struct cb1_ai_result *prediction,const struct pl_frame *source,const struct dvbridge_geometry *geometry)
{
    return render_hdr10_ai(r,policy,prediction,source,geometry,NULL,false,NULL);
}

/* Private optional API: full-raster Standard AI only; caller retains output/imports. */
bool dvbridge_render_hdr10_ai_packed(struct dvbridge_renderer *r,const struct dvbridge_policy *policy,
    const struct cb1_ai_result *prediction,const struct pl_frame *source,const struct dvbridge_geometry *geometry,
    pl_tex target,unsigned framebuffer,bool flip)
{
    return dvbridge_render_hdr10_ai_packed_overlay(r,policy,prediction,source,geometry,target,framebuffer,flip,NULL);
}

bool dvbridge_render_hdr10_ai_packed_overlay(struct dvbridge_renderer *r,const struct dvbridge_policy *policy,
    const struct cb1_ai_result *prediction,const struct pl_frame *source,const struct dvbridge_geometry *geometry,
    pl_tex target,unsigned framebuffer,bool flip,const struct dvbridge_native_overlay *overlay)
{
    /* Capability/admission rejection does not touch GL or an existing prepared output. */
    int width,height;
    if(!geometry || !target || !dvbridge_geometry_raster(*geometry,&width,&height) ||
       target->params.w!=width || target->params.h!=height)return false;
    bool rgb_scanout=policy && (policy->mode==DVBRIDGE_MODE_STANDARD || policy->mode==DVBRIDGE_MODE_ENHANCED_DV) && r && r->fragment_quad &&
        target && target->params.w>0 && target->params.h>0 && !(target->params.w&1) &&
        (uint64_t)target->params.w*target->params.h>=5*3072u && target->params.renderable &&
        target->params.format->type==PL_FMT_UNORM && target->params.format->num_components==3 &&
        target->params.format->component_depth[0]==8 && target->params.format->component_depth[1]==8 &&
        target->params.format->component_depth[2]==8;
    if(!policy || (policy->mode!=DVBRIDGE_MODE_STANDARD && policy->mode!=DVBRIDGE_MODE_ENHANCED_DV) || !geometry ||
       (!packed_transport_supported(r,target,false) && !rgb_scanout) ||
       !overlay_valid(overlay,target->params.w,target->params.h))return false;
    if(policy->mode==DVBRIDGE_MODE_ENHANCED_DV && !r->fragment_quad)return false;
    if(!source || source->num_planes<1 || source->num_planes>4)return false;
    for(int p=0;p<source->num_planes;p++)
        if(!source->planes[p].texture || source->planes[p].texture==target)return false;
    if(glGetError()!=GL_NO_ERROR)return false;
    /* Match the existing resolve contract: registered texture/FBO pairs are
     * checked; an opaque framebuffer wrap carries the owner's explicit FBO. */
    GLuint output_texture=0;
    for(int i=0;i<r->gpu->num_formats;i++)if(target->params.format==r->gpu->formats[i]){
        unsigned actual_framebuffer=0;
        output_texture=pl_opengl_unwrap(r->gpu,target,NULL,NULL,&actual_framebuffer);
        if(!output_texture || actual_framebuffer!=framebuffer)return false;
        break;
    }
    if(!dv_final_framebuffer(framebuffer,rgb_scanout?0:8))return false;
    /* Separate wrappers can still alias. The pinned public unwrap API cannot
     * unwrap pseudo-textures, so inspect the explicitly owned FBO attachment. */
    if(!output_texture && framebuffer){
        GLint draw,type=0,name=0;glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING,&draw);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER,framebuffer);
        glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,
            GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE,&type);
        if(type==GL_TEXTURE)glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,
            GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME,&name);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER,draw);
        if(type==GL_TEXTURE)output_texture=(GLuint)name;
        else if(type!=GL_RENDERBUFFER)return false;
    }
    bool alias=false;
    for(int p=0;p<source->num_planes;p++){
        GLuint input_texture=pl_opengl_unwrap(r->gpu,source->planes[p].texture,NULL,NULL,NULL);
        alias=alias || !input_texture || (output_texture && input_texture==output_texture);
    }
    if(glGetError()!=GL_NO_ERROR || alias)return false;
    const GLenum caps[]={GL_BLEND,GL_DEPTH_TEST,GL_STENCIL_TEST,GL_SCISSOR_TEST,
        GL_DITHER,GL_CULL_FACE,GL_RASTERIZER_DISCARD,GL_SAMPLE_ALPHA_TO_COVERAGE,GL_SAMPLE_COVERAGE};
    GLboolean enabled[sizeof(caps)/sizeof(*caps)],mask[4];glGetBooleanv(GL_COLOR_WRITEMASK,mask);
    for(unsigned i=0;i<sizeof(caps)/sizeof(*caps);i++){enabled[i]=glIsEnabled(caps[i]);glDisable(caps[i]);}
    glColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE);
    bool ok=render_hdr10_ai(r,policy,prediction,source,geometry,target,flip,overlay)!=NULL;
    if(ok && policy->mode==DVBRIDGE_MODE_ENHANCED_DV)r->dv.ai_direct_framebuffer=framebuffer;
    ok=glGetError()==GL_NO_ERROR && ok;
    glColorMask(mask[0],mask[1],mask[2],mask[3]);
    for(unsigned i=0;i<sizeof(caps)/sizeof(*caps);i++){
        if(enabled[i])glEnable(caps[i]);else glDisable(caps[i]);
    }
    ok=glGetError()==GL_NO_ERROR && ok;
    if(!ok)dvbridge_render_dv_policy_cancel(r);
    return ok;
}
