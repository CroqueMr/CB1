/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "cb1_sdr_expansion.h"
#include <libplacebo/dispatch.h>
#include <libplacebo/shaders/colorspace.h>
#include <libplacebo/shaders/custom.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

static const float sdr_dv_peak_nits = 600.f;

/* An 8x8 reduction needs at most four passes for 3840x2160. */
struct cb1_sdr_expansion {
    pl_gpu gpu;
    pl_dispatch dispatch;
    pl_shader_obj processing_state;
    pl_tex image, reductions[4];
    pl_buf readback;
    struct dvbridge_identity id;
    struct pl_frame frame;
    struct cb1_ai_result description;
    double pts;
    uint64_t profile_id, profile_revision, processing_revision;
    bool dv, pending, profile_active;
};

void cb1_sdr_expansion_destroy(struct cb1_sdr_expansion **ptr)
{
    struct cb1_sdr_expansion *s = *ptr;
    if (!s) return;
    pl_buf_destroy(s->gpu, &s->readback);
    for (unsigned i = 0; i < 4; ++i) pl_tex_destroy(s->gpu, &s->reductions[i]);
    pl_tex_destroy(s->gpu, &s->image);
    pl_shader_obj_destroy(&s->processing_state);
    pl_dispatch_destroy(&s->dispatch);
    free(s);
    *ptr = NULL;
}

static bool valid_source(const struct pl_frame *f)
{
    if (!f || f->rotation || f->num_overlays || f->enhancement_layer || f->repr.dovi ||
        f->icc || f->profile.len || f->lut || f->num_planes < 1 || f->num_planes > 3 ||
        f->crop.x0 != 0 || f->crop.y0 != 0 || !(f->crop.x1 >= 1 && f->crop.x1 <= 3840) ||
        !(f->crop.y1 >= 1 && f->crop.y1 <= 2160) || floorf(f->crop.x1) != f->crop.x1 ||
        floorf(f->crop.y1) != f->crop.y1) return false;
    unsigned channels=0;
    for (int i=0; i<f->num_planes; ++i) {
        const struct pl_plane *plane=&f->planes[i];
        if (!plane->texture || !plane->texture->params.sampleable || plane->components<1 ||
            plane->components>plane->texture->params.format->num_components) return false;
        for (int j=0; j<plane->components; ++j) {
            int c=plane->component_mapping[j];
            if (c < 0) continue;
            if (c > 3 || (channels & (1u<<c))) return false;
            channels |= 1u<<c;
        }
    }
    if ((channels & 7) != 7) return false;
    if (f->planes[0].texture->params.w < f->crop.x1 ||
        f->planes[0].texture->params.h < f->crop.y1) return false;
    const enum pl_color_transfer trc = f->color.transfer;
    return (trc == PL_COLOR_TRC_BT_1886 || trc == PL_COLOR_TRC_SRGB ||
            trc == PL_COLOR_TRC_GAMMA22 || trc == PL_COLOR_TRC_GAMMA24 ||
            trc == PL_COLOR_TRC_GAMMA28) &&
        (f->repr.levels == PL_COLOR_LEVELS_LIMITED || f->repr.levels == PL_COLOR_LEVELS_FULL) &&
        (f->repr.sys == PL_COLOR_SYSTEM_RGB || f->repr.sys == PL_COLOR_SYSTEM_BT_601 ||
         f->repr.sys == PL_COLOR_SYSTEM_BT_709 || f->repr.sys == PL_COLOR_SYSTEM_BT_2020_NC) &&
        (f->color.primaries == PL_COLOR_PRIM_BT_601_525 || f->color.primaries == PL_COLOR_PRIM_BT_601_625 ||
         f->color.primaries == PL_COLOR_PRIM_BT_709 || f->color.primaries == PL_COLOR_PRIM_BT_2020);
}

struct expansion_curve {
    struct pl_color_space source, target;
    float matrix[9];
    const struct dvbridge_curve_config *profile;
    pl_shader_obj *processing_state;
    pl_buf studio_peak;
    bool applied, quantize16;
};

// BT.1886 linear values at 90% diffuse white and 109% super-white.
static const float expansion_anchors[2] = {0.776572528f, 1.22976959f};

float dvbridge_sample_sdr_expansion(float source_nits, float target_nits)
{
    return pl_cb1_sdr_expansion_sample(source_nits, target_nits, PL_COLOR_SDR_WHITE);
}

static bool identity_base(const struct dvbridge_curve_config *profile)
{
    return profile && profile->hdr_mapping.mode == PL_CB1_BASE_IDENTITY;
}

static bool explicit_target(const struct dvbridge_curve_config *profile)
{
    return profile && (profile->conversion_preset || identity_base(profile) ||
        profile->hdr_mapping.mode == PL_CB1_BASE_SDR_EXPANSION);
}

static struct pl_hook_res apply_curve(void *priv, const struct pl_hook_params *p)
{
    struct expansion_curve *curve = priv;
    /* The output hook can be size-agnostic until its final dispatch. Use the
     * known film bounds for the full analyzer grid and the lightweight peak probe. */
    const float area[4] = {p->rect.x0, p->rect.y0, p->rect.x1, p->rect.y1};
    const bool identity = identity_base(curve->profile);
    const struct pl_raw_primaries *primaries = pl_raw_primaries_get(curve->target.primaries);
    pl_shader_linearize(p->sh, &curve->source);
    pl_shader_cb1_sample_source_peak(p->sh,curve->studio_peak,&curve->source,true,area);
    float peak = curve->target.hdr.max_luma / PL_COLOR_SDR_WHITE;
    struct pl_shader_var vars[] = {
        {.var=pl_var_mat3("to2020"), .data=curve->matrix},
        {.var=pl_var_float("peak"), .data=&peak},
        {.var=pl_var_vec2("anchors"), .data=expansion_anchors},
    };
    /* Fixed diffuse white at 90% BT.1886. Only the tangent-continuous
     * highlight term depends on the target. Keep hue when limiting RGB. */
    bool ok;
    if (identity) {
        const float white = 100.0f / PL_COLOR_SDR_WHITE;
        const struct pl_shader_var identity_vars[] = {
            vars[0], {.var=pl_var_float("sdr_white"), .data=&white},
        };
        ok = pl_shader_custom(p->sh, &(struct pl_custom_shader){
            .input=PL_SHADER_SIG_COLOR, .output=PL_SHADER_SIG_COLOR,
            .variables=identity_vars, .num_variables=2,
            .body="color.rgb=max(to2020*color.rgb,0.0)*sdr_white;",
        });
    } else if (curve->profile && pl_cb1_standard_sdr_expansion(curve->profile->hdr_mapping.mode)) {
        ok = pl_shader_custom(p->sh, &(struct pl_custom_shader){
            .input=PL_SHADER_SIG_COLOR, .output=PL_SHADER_SIG_COLOR,
            .variables=vars, .num_variables=1, .body="color.rgb=to2020*color.rgb;",
        }) && pl_shader_cb1_sdr_preset(p->sh, curve->processing_state, curve->profile->hdr_mapping.mode);
    } else if (curve->profile && curve->profile->num_points) {
        /* A user-authored SDR curve owns the original-light to output-light
         * mapping. Interpolating the original 0..100-nit authoring domain
         * directly is equivalent to inverting the legacy expansion first,
         * but avoids a second tone mapper and supports a clipped source.
         * Chroma and peak limiting still belong to this circuit. */
        const struct dvbridge_curve_config *profile=curve->profile;
        float knots[DVBRIDGE_CURVE_MAX_POINTS][2];
        for (unsigned i=0;i<profile->num_points;++i) {
            knots[i][0]=profile->points[i].source_nits;
            knots[i][1]=profile->points[i].output_nits / PL_COLOR_SDR_WHITE;
        }
        struct pl_var knot_var=pl_var_vec2("sdr_knots");
        knot_var.dim_a=profile->num_points;
        int count=profile->num_points;
        struct pl_shader_var authored_vars[]={
            vars[0],vars[1],
            {.var=knot_var,.data=knots,.dynamic=true},
            {.var={.name="sdr_knot_count",.type=PL_VAR_SINT,.dim_v=1,.dim_m=1,.dim_a=1},
             .data=&count,.dynamic=true},
        };
        ok=pl_shader_custom(p->sh,&(struct pl_custom_shader){
            .input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
            .variables=authored_vars,.num_variables=4,
            .body="vec3 rgb=max(to2020*color.rgb,0.0);"
                  "float y=dot(rgb,vec3(.2627,.6780,.0593));"
                  "float x=clamp(100.0*y,0.0,100.0),out_y=sdr_knots[sdr_knot_count-1].y;"
                  "for(int i=1;i<sdr_knot_count;i++){"
                  "vec2 a=sdr_knots[i-1],b=sdr_knots[i];"
                  "if(x<=b.x){float span=b.x-a.x;out_y=span>0.0?mix(a.y,b.y,clamp((x-a.x)/span,0.0,1.0)):b.y;break;}}"
                  "rgb*=y>0.0 ? out_y/y : 0.0;"
                  "float largest=max(rgb.r,max(rgb.g,rgb.b));"
                  "color.rgb=rgb*(largest>peak ? peak/largest : 1.0);",
        });
    } else {
        ok = pl_shader_custom(p->sh, &(struct pl_custom_shader){
            .input=PL_SHADER_SIG_COLOR, .output=PL_SHADER_SIG_COLOR,
            .variables=vars, .num_variables=3,
            .body="vec3 rgb=max(to2020*color.rgb,0.0);"
                  "float y=dot(rgb,vec3(.2627,.6780,.0593));"
                  "float anchor=anchors.x,top=anchors.y;"
                  "float white=max(anchor,top/peak);"
                  "float h=clamp((y-anchor)/(top-anchor),0.0,1.0);"
                  "float out_y=y/white+max(0.0,peak-top/white)*h*h*h;"
                  "rgb*=y>0.0 ? out_y/y : 0.0;"
                  "float largest=max(rgb.r,max(rgb.g,rgb.b));"
                  "color.rgb=rgb*(largest>peak ? peak/largest : 1.0);",
        });
    }
    /* The same output-linear operator as every other managed circuit.
     * The optional scalar/imported LUT work occurs only on film pixels,
     * before PQ and before any generated Dolby metadata is measured. */
    if (ok && curve->studio_peak)
        pl_shader_cb1_sample_peak(p->sh,curve->studio_peak,primaries,area);
    const struct pl_cb1_processing *processing = curve->profile ? &curve->profile->processing : NULL;
    struct pl_cb1_processing display;
    if (ok && identity) {
        struct pl_cb1_processing tone = *processing;
        tone.mask = 0;
        tone.lut_count = 0;
        tone.lut = NULL;
        /* Highlights above the output target can still be recovered by a tonal filter. */
        const float domain_nits = pl_cb1_processing_quick_active(&tone) ? tone.quick.domain_nits :
            fmaxf(curve->target.hdr.max_luma,100.0f * expansion_anchors[1]);
        ok = pl_shader_cb1_apply_processing(p->sh,curve->processing_state,&tone,primaries,domain_nits) &&
            pl_shader_custom(p->sh, &(struct pl_custom_shader){
                .input=PL_SHADER_SIG_COLOR, .output=PL_SHADER_SIG_COLOR,
                .variables=&vars[1], .num_variables=1,
                .body="float largest=max(color.r,max(color.g,color.b));"
                      "if(largest>peak)color.rgb=min(color.rgb*(peak/largest),vec3(peak));",
            });
        display = *processing;
        display.quick = (struct pl_cb1_quick_tone){0};
        processing = &display;
    }
    if (ok && pl_cb1_processing_active(processing))
        ok=pl_shader_cb1_apply_processing(p->sh,curve->processing_state,
            processing,primaries,curve->target.hdr.max_luma);
    if (ok && curve->studio_peak)
        pl_shader_cb1_sample_output_peak(p->sh,curve->studio_peak,primaries,area);
    if (!ok) return (struct pl_hook_res){.failed=true};
    pl_shader_delinearize(p->sh, &curve->target);
    /* ST 2084 maps zero light to a tiny positive code before quantization. */
    ok = ok && pl_shader_custom(p->sh, &(struct pl_custom_shader){
        .input=PL_SHADER_SIG_COLOR, .output=PL_SHADER_SIG_COLOR,
        .body="color.rgb=mix(vec3(0.0),color.rgb,greaterThan(color.rgb,vec3(0.000001)));",
    });
    if (ok && curve->quantize16)
        ok = pl_shader_custom(p->sh, &(struct pl_custom_shader){
            .input=PL_SHADER_SIG_COLOR, .output=PL_SHADER_SIG_COLOR,
            .body="color=roundEven(clamp(color,0.0,1.0)*65535.0)/65535.0;",
        });
    curve->applied = ok;
    return (struct pl_hook_res){.failed=!ok, .output=PL_HOOK_SIG_NONE};
}

static pl_fmt image_format(pl_gpu gpu)
{
    return pl_find_fmt(gpu, PL_FMT_UNORM, 4, 16, 16,
        PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR);
}

static pl_fmt reduction_format(pl_gpu gpu)
{
    return pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
        PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_HOST_READABLE);
}

bool cb1_sdr_expansion_supported(pl_gpu gpu, bool dv)
{
    return gpu && image_format(gpu) && (!dv || (gpu->limits.buf_transfer &&
        gpu->limits.max_buf_size >= 16 && gpu->glsl.version >= (gpu->glsl.gles ? 300 : 130) &&
        reduction_format(gpu)));
}

static bool expansion_profile_valid(const struct dvbridge_curve_config *p,bool dv)
{
    return !p || (!p->source_hdr && p->output_hdr10 &&
        (explicit_target(p) || p->target_nits==(dv?600.f:1000.f)) && !p->black_nits &&
        (p->gamut==DVBRIDGE_GAMUT_UNSET || p->gamut==DVBRIDGE_GAMUT_BT2020) &&
        pl_cb1_processing_value(&p->processing,PL_CB1_TWEAK_MAPPING)==0 &&
        dvbridge_curve_controls_validate(p));
}

static struct cb1_sdr_expansion *expansion_context(struct cb1_sdr_expansion **ptr,pl_gpu gpu)
{
    if (!ptr || !gpu) return NULL;
    if (!*ptr) {
        *ptr=calloc(1,sizeof(**ptr));
        if (*ptr) (*ptr)->gpu=gpu;
    }
    return *ptr && (*ptr)->gpu==gpu ? *ptr : NULL;
}

static bool convert(pl_renderer renderer, const struct pl_frame *source, bool dv,
                    pl_tex dst, struct pl_frame *frame, const struct dvbridge_curve_config *profile,
                    pl_shader_obj *processing_state,pl_buf peak)
{
    const int w=dst->params.w, h=dst->params.h;
    struct expansion_curve curve = {
        /* Match the normalized 16-bit intermediate when drawing into the GUI backing. */
        .quantize16=dst->params.format->type==PL_FMT_FLOAT,
        .profile=profile,.processing_state=processing_state,.studio_peak=peak,
        .source={.primaries=source->color.primaries, .transfer=source->color.transfer,
                 .hdr={.max_luma=PL_COLOR_SDR_WHITE, .min_luma=PL_COLOR_HDR_BLACK}},
        .target={.primaries=PL_COLOR_PRIM_BT_2020, .transfer=PL_COLOR_TRC_PQ,
                 .hdr={.max_luma=explicit_target(profile) ? profile->target_nits :
                                  (dv ? sdr_dv_peak_nits : 1000), .min_luma=PL_COLOR_HDR_BLACK}},
    };
    pl_matrix3x3 m = pl_get_color_mapping_matrix(pl_raw_primaries_get(curve.source.primaries),
        pl_raw_primaries_get(curve.target.primaries), PL_INTENT_RELATIVE_COLORIMETRIC);
    for (int i=0;i<3;++i)
        for (int j=0;j<3;++j) curve.matrix[3*j+i]=m.m[i][j];
    const struct pl_hook hook = {.stages=PL_HOOK_OUTPUT, .input=PL_HOOK_SIG_COLOR,
        .priv=&curve, .hook=apply_curve,
        .signature=UINT64_C(0x4342315344524501) + (identity_base(profile) ? 2 : (profile != NULL))};
    const struct pl_hook *hooks[] = {&hook};
    struct pl_render_params params = pl_render_fast_params;
    params.hooks=hooks;
    params.num_hooks=1;
    params.peak_detect_params=NULL;
    params.dither_params=NULL;
    params.cb1_fast_chroma=true;
    params.min_fbo_precision=16;
    params.skip_caching_single_frame=true;
    struct pl_frame input = *source;
    input.color = curve.source;
    *frame = (struct pl_frame){.num_planes=1, .repr=pl_color_repr_rgb, .color=curve.target,
        .crop={0,0,w,h}, .planes={{.texture=dst, .components=4, .component_mapping={0,1,2,3}}}};
    /* Decode and reconstruct chroma in the original signal space. The final
     * hook owns the only transfer and gamut conversion into the PQ texture. */
    struct pl_frame target = *frame;
    target.color = input.color;
    bool rendered=pl_render_image(renderer,&input,&target,&params) && curve.applied;
    if (peak) {
        const struct pl_render_errors errors=pl_renderer_get_errors(renderer);
        rendered=rendered && !errors.errors && !errors.num_disabled_hooks;
    }
    if (!rendered && (profile || peak)) {
        // A malformed/unsupported optional profile cannot permanently disable
        // this shader hook on the shared renderer after the user selects a
        // corrected profile or the slot rolls back to raw.
        const uint64_t signature=hook.signature;
        pl_renderer_reset_errors(renderer,&(struct pl_render_errors){
            .errors=PL_RENDER_ERR_HOOKS,.disabled_hooks=&signature,.num_disabled_hooks=1,
        });
    }
    return rendered;
}

bool cb1_sdr_expansion_hdr10_into(pl_renderer renderer, const struct pl_frame *source,
    pl_tex target, struct pl_frame *frame)
{
    if (!target || !frame || !renderer || !valid_source(source) ||
        target->params.w!=source->crop.x1 || target->params.h!=source->crop.y1) return false;
    for (int i=0; i<source->num_planes; ++i)
        if (source->planes[i].texture==target) return false;
    return convert(renderer,source,false,target,frame,NULL,NULL,NULL);
}

bool cb1_sdr_expansion_hdr10_into_peak(struct cb1_sdr_expansion **ptr,
    pl_gpu gpu, pl_renderer renderer, const struct pl_frame *source,
    pl_tex target, struct pl_frame *frame, const struct dvbridge_curve_config *profile,pl_buf peak)
{
    if (!expansion_profile_valid(profile,false)) return false;
    if (!dvbridge_curve_active(profile)) profile=NULL;
    if (!profile && !peak)
        return cb1_sdr_expansion_hdr10_into(renderer,source,target,frame);
    if (!target || !frame || !renderer || !valid_source(source) ||
        target->params.w!=source->crop.x1 || target->params.h!=source->crop.y1) return false;
    for (int i=0;i<source->num_planes;++i)
        if (source->planes[i].texture==target) return false;
    struct cb1_sdr_expansion *s=expansion_context(ptr,gpu);
    return s && convert(renderer,source,false,target,frame,profile,&s->processing_state,peak);
}

bool cb1_sdr_expansion_hdr10_into_curve(struct cb1_sdr_expansion **ptr,
    pl_gpu gpu, pl_renderer renderer, const struct pl_frame *source,
    pl_tex target, struct pl_frame *frame, const struct dvbridge_curve_config *profile)
{
    return cb1_sdr_expansion_hdr10_into_peak(ptr,gpu,renderer,source,target,frame,profile,NULL);
}

/* Min, max and arithmetic mean of maximum PQ channel, over every video pixel.
 * A final 16-byte record is the only download, with no read of a live film texture. */
static bool measure(struct cb1_sdr_expansion *s)
{
    if (!s->dispatch) s->dispatch = pl_dispatch_create(NULL, s->gpu);
    if (!s->readback) s->readback = pl_buf_create(s->gpu, pl_buf_params(.size=16, .host_readable=true));
    pl_fmt fmt = reduction_format(s->gpu);
    if (!s->dispatch || !s->readback || !fmt) return false;
    pl_tex input=s->image;
    pl_dispatch_reset_frame(s->dispatch);
    for (unsigned i=0; i<4; ++i) {
        int w=(input->params.w+7)/8, h=(input->params.h+7)/8;
        pl_tex *dst=&s->reductions[i];
        if (!pl_tex_recreate(s->gpu, dst, pl_tex_params(.w=w, .h=h, .format=fmt,
            .sampleable=true, .renderable=true, .host_readable=w==1 && h==1))) return false;
        struct pl_shader_desc sampler={.desc={.name="pixels", .type=PL_DESC_SAMPLED_TEX},
                                      .binding={.object=input, .sample_mode=PL_TEX_SAMPLE_NEAREST}};
        pl_shader sh=pl_dispatch_begin(s->dispatch);
        bool ok=pl_shader_custom(sh, &(struct pl_custom_shader){
            .output=PL_SHADER_SIG_COLOR, .descriptors=&sampler, .num_descriptors=1,
            .prelude=i ? "#define REDUCTION_INPUT 1\n" : "",
            .body="ivec2 start=8*ivec2(gl_FragCoord.xy), size=textureSize(pixels,0);"
                  "color=vec4(1.0,0.0,0.0,0.0);"
                  "for(int y=0;y<8 && start.y+y<size.y;++y)"
                  "for(int x=0;x<8 && start.x+x<size.x;++x){"
                  "vec4 v=texelFetch(pixels,start+ivec2(x,y),0);"
                  "\n#ifndef REDUCTION_INPUT\nfloat q=max(v.r,max(v.g,v.b));v=vec4(q,q,q,1);\n#endif\n"
                  "color=vec4(min(color.r,v.r),max(color.g,v.g),color.ba+v.ba);}",
        });
        if (ok) ok=pl_dispatch_finish(s->dispatch, pl_dispatch_params(.shader=&sh,.target=*dst));
        pl_dispatch_abort(s->dispatch,&sh);
        if (!ok) return false;
        input=*dst;
        if (w==1 && h==1)
            return pl_tex_download(s->gpu, pl_tex_transfer_params(.tex=input,.buf=s->readback));
    }
    return false;
}

/* SDR expansion describes a fixed virtual mastering display. Use the same
 * synthetic L1 envelope for every picture, not an estimate of scene content.
 * Otherwise a TV-led display can remap an unchanged patch as its surroundings
 * change. Keep the actual measurements separate from the signalled guidance. */
void cb1_sdr_l1_stabilize(const struct cb1_sdr_l1_history *committed,
    const struct cb1_ai_result *measured, int width, int height, float nominal_peak,
    struct cb1_sdr_l1_history *pending, struct cb1_ai_result *signal)
{
    *signal=*measured;
    *pending=(struct cb1_sdr_l1_history){.id=measured->id,.pts=measured->pts,
        .nominal_peak=nominal_peak,.width=width,.height=height};
    const double dt=measured->pts-committed->pts;
    const bool same_source=committed->id.stream==measured->id.stream &&
        committed->width==width && committed->height==height &&
        committed->nominal_peak==nominal_peak;
    const bool repeat=same_source && committed->id.picture==measured->id.picture && dt==0;
    const bool continuous=same_source && measured->id.picture>committed->id.picture &&
        dt>0 && dt<=1.0;
    if (!repeat && !continuous)
        signal->source_flags|=CB1_SOURCE_SCENE_REFRESH;
    // The virtual display has fixed black, reference white and peak luminance.
    signal->raw.l1_min=0;
    signal->raw.l1_avg=(uint16_t)lroundf(pl_hdr_rescale(PL_HDR_NITS,PL_HDR_PQ,fminf(100.f,nominal_peak))*4095);
    signal->raw.l1_max=(uint16_t)ceilf(pl_hdr_rescale(PL_HDR_NITS,PL_HDR_PQ,nominal_peak)*4095);
}

static unsigned pq_code(float q)
{
    return (unsigned)lroundf(fminf(1, fmaxf(0, q))*4095);
}

enum cb1_ai_status cb1_sdr_expansion_prepare_peak(struct cb1_sdr_expansion **ptr,
    pl_gpu gpu, pl_renderer renderer, const struct dvbridge_identity *id,
    const struct pl_frame *source, double pts, bool dv, struct pl_frame *pq,
    struct cb1_ai_result *description,const struct dvbridge_curve_config *profile,pl_buf peak, bool *probe_sampled)
{
    if (!ptr || !gpu || !renderer || !id || !id->stream || !id->picture || !id->revision || !pq || (dv && !description) ||
        !isfinite(pts)) return CB1_AI_INVALID;
    if (!expansion_profile_valid(profile,dv)) return CB1_AI_INCOMPATIBLE;
    if (!dvbridge_curve_active(profile)) profile=NULL;
    if (profile && profile->revision!=id->revision) return CB1_AI_INVALID;
    struct cb1_sdr_expansion *s=*ptr;
    if (s && s->gpu!=gpu) return CB1_AI_INVALID;
    const bool cached = s && dvbridge_identity_equal(&s->id,id);
    if (cached && (pts!=s->pts || dv!=s->dv || s->profile_active!=(profile!=NULL) ||
        (profile && (s->profile_id!=profile->profile_id ||
         s->profile_revision!=profile->profile_revision ||
         s->processing_revision!=profile->processing.profile_revision)))) return CB1_AI_INVALID;
    // A probe can be attached after conversion started. Reuse the normal
    // conversion once with the exact source and await its matching reduction.
    const bool refresh_probe = cached && source && peak && probe_sampled && !*probe_sampled;
    if (!cached || refresh_probe) {
        if (!source) return CB1_AI_INVALID;
        if (!valid_source(source) || ((!s || s->dv!=dv) && !cb1_sdr_expansion_supported(gpu,dv)))
            return CB1_AI_INCOMPATIBLE;
        if (!s && !(s=expansion_context(ptr,gpu))) return CB1_AI_INCOMPATIBLE;
        /* Only a new DV reduction overwrites the asynchronous transfer buffer. */
        if (dv && s->readback && pl_buf_poll(gpu,s->readback,0)) return CB1_AI_PENDING;
        s->id=(struct dvbridge_identity){0};
        s->pending=false;
        pl_fmt fmt=image_format(gpu);
        if (!fmt || !pl_tex_recreate(gpu,&s->image,pl_tex_params(
                .w=source->crop.x1,.h=source->crop.y1,.format=fmt,.renderable=true,.sampleable=true)) ||
            !convert(renderer,source,dv,s->image,&s->frame,profile,&s->processing_state,peak) ||
            (dv && !measure(s)))
            return CB1_AI_INCOMPATIBLE;
        s->id=*id;
        s->pts=pts;
        s->dv=dv;
        s->pending=dv;
        s->profile_active=profile!=NULL;
        s->profile_id=profile?profile->profile_id:0;
        s->profile_revision=profile?profile->profile_revision:0;
        s->processing_revision=profile?profile->processing.profile_revision:0;
        if (peak && probe_sampled) *probe_sampled=true;
    }
    if (s->pending) {
        if (pl_buf_poll(gpu,s->readback,0)) return CB1_AI_PENDING;
        float record[4];
        if (!pl_buf_read(gpu,s->readback,0,record,sizeof(record)) ||
            record[3]!=s->image->params.w*s->image->params.h ||
            !isfinite(record[0]) || !isfinite(record[1]) || !isfinite(record[2]))
            return CB1_AI_INVALID;
        s->description=(struct cb1_ai_result){.id={id->stream,id->picture,id->revision},
            .pts=pts,.source_flags=CB1_SOURCE_SDR_EXPANDED | CB1_SOURCE_STATISTICS,
            .raw={.l1_min=pq_code(record[0]), .l1_max=pq_code(record[1]),
                  .l1_avg=pq_code(fminf(record[1], fmaxf(record[0],record[2]/record[3]))),
                  .l3_min=2048, .l3_avg=2048, .l3_max=2048}};
        s->pending=false;
    }
    *pq=s->frame;
    if (dv) *description=s->description;
    return CB1_AI_READY;
}

enum cb1_ai_status cb1_sdr_expansion_prepare_curve(struct cb1_sdr_expansion **ptr,
    pl_gpu gpu, pl_renderer renderer, const struct dvbridge_identity *id,
    const struct pl_frame *source, double pts, bool dv, struct pl_frame *pq,
    struct cb1_ai_result *description,const struct dvbridge_curve_config *profile)
{
    return cb1_sdr_expansion_prepare_peak(ptr,gpu,renderer,id,source,pts,dv,pq,description,profile,NULL,NULL);
}

enum cb1_ai_status cb1_sdr_expansion_prepare(struct cb1_sdr_expansion **ptr,
    pl_gpu gpu, pl_renderer renderer, const struct dvbridge_identity *id,
    const struct pl_frame *source, double pts, bool dv, struct pl_frame *pq,
    struct cb1_ai_result *description)
{
    return cb1_sdr_expansion_prepare_curve(ptr,gpu,renderer,id,source,pts,dv,pq,description,NULL);
}

bool cb1_sdr_expansion_matches_dv(const struct cb1_sdr_expansion *s,
    const struct cb1_ai_result *description, const struct pl_frame *source)
{
    return s && s->dv && !s->pending && source && source->num_planes==1 &&
        source->planes[0].texture==s->image && description->id.stream==s->id.stream &&
        description->id.picture==s->id.picture && description->id.revision==s->id.revision &&
        description->pts==s->pts && description->source_flags==s->description.source_flags &&
        !memcmp(&description->raw,&s->description.raw,sizeof(description->raw));
}

const struct pl_frame *cb1_sdr_expansion_hdr10(const struct cb1_sdr_expansion *s,
    const struct dvbridge_identity *id)
{
    return s && id && !s->dv && s->id.stream && dvbridge_identity_equal(&s->id,id) ? &s->frame : NULL;
}
