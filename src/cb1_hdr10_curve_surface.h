/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "cb1_hdr10_ingress.h"
#include "dvbridge_policy.h"
#include "dvbridge_placebo.h"
#include <libplacebo/renderer.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/shaders/sampling.h>
#include <string.h>
#include <math.h>

/* The reference planar path materializes the encoded YUV image, then samples
 * it through the pinned exact 1:1 sampler before snapping to the 12-bit grid. */
static struct pl_hook_res preserve_planar_precision(void *priv, const struct pl_hook_params *p)
{
  if (!p->tex)
    return (struct pl_hook_res){.failed=true};
  pl_shader sample=pl_dispatch_begin(p->dispatch);
  if (!pl_shader_sample_nearest(sample,pl_sample_src(.tex=p->tex,.new_w=p->tex->params.w,.new_h=p->tex->params.h)) ||
      !pl_shader_custom(sample,&(struct pl_custom_shader){.input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
          .output_w=p->tex->params.w,.output_h=p->tex->params.h})) {
    pl_dispatch_abort(p->dispatch,&sample);
    return (struct pl_hook_res){.failed=true};
  }
  *(bool *)priv=true;
  return (struct pl_hook_res){.output=PL_HOOK_SIG_COLOR,.sh=sample,.repr=p->repr,.color=p->color,
      .components=p->components,.rect=p->rect};
}
static const struct pl_hook exact_curve_intermediate = {
  .stages = PL_HOOK_OUTPUT, .input = PL_HOOK_SIG_TEX,
  .signature = 0x4342315945563434ULL, .hook = preserve_planar_precision,
};

/* Both analysis and presentation must consume the same absolute-PQ correction.
 * The caller owns the textures and drains their GPU uses before resizing or
 * releasing them. There is no display/EDID target in this intermediate. */
static inline bool cb1_ai_curve_identity(const struct dvbridge_curve_config *c)
{
  if (!c || !c->source_hdr || !c->output_hdr10 ||
      !dvbridge_curve_controls_validate(c) || c->hdr_mapping.target_peak || pl_cb1_processing_active(&c->processing))
    return false;
  for (unsigned i=0; i<c->num_points; ++i)
    if (c->points[i].source_nits != c->points[i].output_nits)
      return false;
  return true;
}

static inline void cb1_ai_curve_release(pl_gpu gpu, struct pl_frame *surface)
{
  for (int p=0; p<3; ++p)
    pl_tex_destroy(gpu, &surface->planes[p].texture);
  memset(surface, 0, sizeof(*surface));
}

static inline bool cb1_ai_curve_render_measured(pl_gpu gpu, pl_renderer renderer,
    const struct pl_frame *input, enum pl_chroma_location chroma,
    const struct dvbridge_curve_config *c, struct pl_frame *surface, pl_tex *hlg_pq, pl_buf histogram,
    const struct pl_cb1_adaptive_curve *adaptive)
{
  if (!gpu || !renderer || !surface || !input || input->num_planes<2 || surface==input || !c || !c->source_hdr || !c->output_hdr10 ||
      !dvbridge_curve_active(c) || !dvbridge_curve_controls_validate(c) ||
      cb1_hdr10_ingress_validate(input) != CB1_AI_READY ||
      (input->color.transfer != PL_COLOR_TRC_PQ && input->color.transfer != PL_COLOR_TRC_HLG) || input->rotation || input->crop.x0 || input->crop.y0 ||
      input->crop.x1!=input->planes[0].texture->params.w || input->crop.y1!=input->planes[0].texture->params.h)
    return false;
  const struct pl_hdr_metadata *original=&input->color.hdr;
  if (!isfinite(original->max_luma) || !isfinite(original->min_luma) ||
      !isfinite(original->max_cll) || !isfinite(original->max_fall) ||
      original->min_luma<0 || original->max_luma<0 || original->max_luma>10000 ||
      (original->max_luma>0 && original->min_luma>original->max_luma))
    return false;
  const unsigned mapping=pl_cb1_processing_value(&c->processing,PL_CB1_TWEAK_MAPPING);
  const float target=c->processing_target_nits > 0 ? c->processing_target_nits : c->target_nits;
  float mapped_black;
  // Do not substitute the HLG reference display, content-light metadata or
  // the canonical PQ carrier for an actual source mastering display.
  if (mapping && (input->color.transfer!=PL_COLOR_TRC_PQ || c->num_points ||
      original->min_luma>=original->max_luma ||
      !pl_cb1_processing_map(mapping,0,original->max_luma,target,c->sdr_white_nits,&mapped_black)))
    return false;
  struct pl_frame source=*input;
  if (source.color.transfer==PL_COLOR_TRC_HLG) {
    if (!hlg_pq) return false;
    const pl_fmt f=pl_find_fmt(gpu,PL_FMT_FLOAT,4,32,32,PL_FMT_CAP_SAMPLEABLE|PL_FMT_CAP_RENDERABLE);
    if (!f || !pl_tex_recreate(gpu,hlg_pq,pl_tex_params(.format=f,.w=(int)source.crop.x1,
        .h=(int)source.crop.y1,.sampleable=true,.renderable=true))) return false;
    source.color=cb1_hlg_reference_color(PL_COLOR_TRC_HLG);
    pl_frame_set_chroma_location(&source,chroma);
    struct pl_frame pq={.num_planes=1,.planes={{.texture=*hlg_pq,.components=4,.component_mapping={0,1,2,3}}},
        .repr=pl_color_repr_rgb,.color=cb1_hlg_reference_color(PL_COLOR_TRC_PQ),.crop=source.crop};
    struct pl_render_params conversion=pl_render_default_params;
    conversion.cb1_fast_chroma=true;
    conversion.min_fbo_precision=32;
    conversion.peak_detect_params=NULL;
    conversion.frame_mixer=NULL;
    conversion.dither_params=NULL;
    conversion.skip_caching_single_frame=true;
    if (!pl_render_image(renderer,&source,&pq,&conversion) ||
        (pl_renderer_get_errors(renderer).errors & (PL_RENDER_ERR_FBO|PL_RENDER_ERR_SAMPLING))) return false;
    source=pq;
    chroma=PL_CHROMA_CENTER;
  }
  struct pl_hdr_metadata hdr; memset(&hdr,0,sizeof(hdr));
  hdr.max_luma=10000;
  source.color.hdr=hdr;
  pl_frame_set_chroma_location(&source, chroma);
  surface->num_planes=1;
  surface->crop=source.crop;
  surface->color=source.color;
  surface->repr.sys=PL_COLOR_SYSTEM_BT_2020_NC;
  surface->repr.levels=PL_COLOR_LEVELS_LIMITED;
  surface->repr.bits.sample_depth=16;
  surface->repr.bits.color_depth=12;
  surface->repr.bits.bit_shift=4;
  const pl_fmt fmt=pl_find_fmt(gpu, PL_FMT_UNORM, 4, 16, 16,
      PL_FMT_CAP_SAMPLEABLE|PL_FMT_CAP_RENDERABLE);
  if (!fmt)
    return false;
  struct pl_tex_params tex; memset(&tex,0,sizeof(tex));
  tex.w=(int)source.crop.x1;
  tex.h=(int)source.crop.y1;
  tex.format=fmt;
  tex.sampleable=tex.renderable=tex.host_readable=true;
  struct pl_plane *plane=&surface->planes[0];
  if (!pl_tex_recreate(gpu,&plane->texture,&tex))
    return false;
  plane->components=3;
  plane->component_mapping[0]=0;
  plane->component_mapping[1]=1;
  plane->component_mapping[2]=2;
  struct pl_cb1_luminance_curve curve; memset(&curve,0,sizeof(curve));
  curve.revision=c->revision;
  curve.count=c->num_points;
  curve.processing=&c->processing;
  curve.hdr_mapping=c->hdr_mapping;
  curve.dynamic_peak=histogram;
  curve.adaptive=adaptive;
  if (pl_cb1_hdr_peak_expansion(curve.hdr_mapping)) {
    if (input->color.transfer == PL_COLOR_TRC_HLG)
      curve.hdr_mapping.source_peak=1000;
    else if (original->max_luma > 0 && original->max_luma <= 10000)
      curve.hdr_mapping.source_peak=original->max_luma;
    else if (original->max_cll > 0 && original->max_cll <= 10000)
      curve.hdr_mapping.source_peak=original->max_cll;
    else if (!curve.hdr_mapping.source_peak)
      curve.hdr_mapping.source_peak=1000;
  }
  if (mapping) {
    curve.mastering_peak=original->max_luma;
    curve.reference_white_nits=c->sdr_white_nits;
    curve.mapping_target_nits=target;
  }
  for (unsigned i=0; i<c->num_points; ++i)
  {
    curve.source[i]=c->points[i].source_nits;
    curve.output[i]=c->points[i].output_nits;
  }
  struct pl_render_params params=pl_render_default_params;
  params.dither_params=NULL;
  params.peak_detect_params=NULL;
  params.cb1_stable_pq=true;
  params.cb1_nearest_identity=true;
  params.skip_caching_single_frame=true;
  bool sampled=false;
  struct pl_hook hook=exact_curve_intermediate;
  hook.priv=&sampled;
  const struct pl_hook *hooks[]={&hook};
  params.hooks = hooks;
  params.num_hooks = 1;
  return pl_render_image_cb1_curve(renderer,&source,surface,&params,&curve) && sampled &&
      !(pl_renderer_get_errors(renderer).errors & (PL_RENDER_ERR_FBO|PL_RENDER_ERR_SAMPLING|PL_RENDER_ERR_HOOKS));
}

static inline bool cb1_ai_curve_render_source(pl_gpu gpu, pl_renderer renderer,
    const struct pl_frame *input, enum pl_chroma_location chroma,
    const struct dvbridge_curve_config *c, struct pl_frame *surface, pl_tex *hlg_pq)
{
  return cb1_ai_curve_render_measured(gpu,renderer,input,chroma,c,surface,hlg_pq,NULL,NULL);
}
static inline bool cb1_ai_curve_render(pl_gpu gpu, pl_renderer renderer,
    const struct pl_frame *input, enum pl_chroma_location chroma,
    const struct dvbridge_curve_config *c, struct pl_frame *surface)
{
  return cb1_ai_curve_render_source(gpu,renderer,input,chroma,c,surface,NULL);
}
