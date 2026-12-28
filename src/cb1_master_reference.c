/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "cb1_master_reference.h"
#include "dvbridge_placebo.h"
#include "dvbridge_metadata_bounds.h"
#include "dvbridge_metadata.h"
#include <libavutil/dovi_meta.h>
#include <libplacebo/shaders/colorspace.h>
#include <limits.h>
#include <string.h>

static unsigned __int128 magnitude(int64_t value)
{
    return value<0?-( __int128)value:value;
}

bool cb1_master_reference_transport(const void *metadata,size_t bytes)
{
    return metadata && !((uintptr_t)metadata%_Alignof(AVDOVIMetadata)) &&
        dvbridge_metadata_bounds(metadata,bytes) &&
        (dvbridge_dv_source_transport(metadata) || dvbridge_dv_profile5_transport(metadata));
}

static enum cb1_master_status reference_map(struct pl_cb1_dovi_reference *out,
    struct dvbridge_color *color_map,const void *metadata,size_t bytes,bool paired)
{
    if(!out)return CB1_MASTER_INVALID;
    memset(out,0,sizeof(*out));
    if(!metadata || (uintptr_t)metadata%_Alignof(AVDOVIMetadata) ||
       !dvbridge_metadata_bounds(metadata,bytes))return CB1_MASTER_INVALID;
    const AVDOVIMetadata *m=metadata;
    const AVDOVIRpuDataHeader *h=av_dovi_get_header(m);
    const AVDOVIDataMapping *map=av_dovi_get_mapping(m);
    const AVDOVIColorMetadata *color=av_dovi_get_color(m);
    const bool residual=!h->disable_residual_flag && !dvbridge_dv_is_mel(m);
    const bool profile5=dvbridge_dv_profile5(m);
    if((h->bl_bit_depth!=8 && h->bl_bit_depth!=10) ||
       (h->vdr_bit_depth!=10 && h->vdr_bit_depth!=12) ||
       h->coef_log2_denom>23 ||
       (profile5 ? !dvbridge_dv_profile5_transport(m) : color->signal_color_space!=0) ||
       color->signal_eotf!=65535 || color->signal_eotf_param0 ||
       color->signal_eotf_param1 || color->signal_eotf_param2 ||
       map->mapping_color_space || map->mapping_chroma_format_idc ||
       map->num_x_partitions>1 || map->num_y_partitions>1 ||
       h->spatial_resampling_filter_flag || h->el_spatial_resampling_filter_flag>1 ||
       h->chroma_resampling_explicit_filter_flag)return CB1_MASTER_UNSUPPORTED;
    if(!dvbridge_map_color(color_map,metadata,bytes,true))return CB1_MASTER_INVALID;
    struct pl_cb1_dovi_reference next={.contract=1,.bl_depth=h->bl_bit_depth,
        .el_depth=h->el_bit_depth,.output_depth=h->vdr_bit_depth,.denom=h->coef_log2_denom};
    for(int c=0;c<3;c++)next.residual|=residual && map->nlq[c].vdr_in_max;
    if(next.residual && !paired)return CB1_MASTER_INVALID;
    if(next.residual && h->el_bit_depth!=8 && h->el_bit_depth!=10)return CB1_MASTER_UNSUPPORTED;
    for(int c=0;c<3;c++){
        const AVDOVIReshapingCurve *in=&map->curves[c];
        struct pl_cb1_dovi_component *dest=&next.comp[c];
        dest->num_pivots=in->num_pivots;
        memcpy(dest->pivots,in->pivots,in->num_pivots*sizeof(*in->pivots));
        for(int p=0;p+1<in->num_pivots;p++){
            unsigned __int128 bound=0;
            dest->method[p]=in->mapping_idc[p];
            if(in->mapping_idc[p]==AV_DOVI_MAPPING_POLYNOMIAL){
                dest->order[p]=in->poly_order[p];
                memcpy(dest->poly[p],in->poly_coef[p],sizeof(dest->poly[p]));
                for(int i=0;i<=in->poly_order[p];i++)bound+=magnitude(in->poly_coef[p][i]);
            }else{
                if(c==0)return CB1_MASTER_UNSUPPORTED;
                dest->order[p]=in->mmr_order[p];dest->constant[p]=in->mmr_constant[p];
                memcpy(dest->mmr[p],in->mmr_coef[p],sizeof(dest->mmr[p]));
                bound=magnitude(in->mmr_constant[p]);
                for(int order=0;order<in->mmr_order[p];order++)
                    for(int term=0;term<7;term++)bound+=magnitude(in->mmr_coef[p][order][term]);
            }
            if((bound<<20)>INT64_MAX)return CB1_MASTER_UNSUPPORTED;
        }
        if(next.residual){
            const AVDOVINLQParams *q=&map->nlq[c];
            unsigned bits=11-h->el_bit_depth;
            unsigned __int128 bound=((unsigned __int128)131071*q->linear_deadzone_slope<<
                (10-h->el_bit_depth))+((unsigned __int128)q->linear_deadzone_threshold<<bits);
            unsigned __int128 limit=(unsigned __int128)q->vdr_in_max<<bits;
            if(bound>INT64_MAX || limit>INT64_MAX)return CB1_MASTER_UNSUPPORTED;
            int shift=h->coef_log2_denom-5-h->el_bit_depth;
            /* Bound each reachable sign separately: positive shifts round down,
             * negative arithmetic shifts round away from zero in magnitude. */
            for(unsigned negative=0;negative<2;negative++){
                unsigned delta=negative?q->nlq_offset:65535-q->nlq_offset;
                if(!delta)continue;
                unsigned __int128 reachable=((unsigned __int128)(2*delta-1)*
                    q->linear_deadzone_slope<<(10-h->el_bit_depth))+
                    ((unsigned __int128)q->linear_deadzone_threshold<<bits);
                if(reachable>limit)reachable=limit;
                if(shift>=0?(negative?reachable>((unsigned __int128)65535<<shift):
                                      (reachable>>shift)>65535):
                             (reachable<<-shift)>65535)return CB1_MASTER_UNSUPPORTED;
            }
            next.nlq[c].offset=q->nlq_offset;next.nlq[c].slope=q->linear_deadzone_slope;
            next.nlq[c].threshold=q->linear_deadzone_threshold;next.nlq[c].maximum=q->vdr_in_max;
        }
    }
    *out=next;return CB1_MASTER_READY;
}

enum cb1_master_status cb1_master_reference_map(struct pl_cb1_dovi_reference *out,
    const void *metadata,size_t bytes,bool paired)
{
    struct dvbridge_color mapped;
    return reference_map(out,&mapped,metadata,bytes,paired);
}

int cb1_master_chroma_phase(const struct pl_frame *source)
{
    if(!source || source->num_planes<2 || source->num_planes>3)return -1;
    int phase=-1;
    for(int p=0;p<source->num_planes;p++){
        const struct pl_plane *plane=&source->planes[p];
        if(plane->components<1 || plane->components>4)return -1;
        for(int c=0;c<plane->components;c++)if(plane->component_mapping[c]>0){
            if(plane->shift_x!=-.5f || (plane->shift_y!=0 && plane->shift_y!=-.5f))return -1;
            int current=plane->shift_y==-.5f;
            if(phase>=0 && phase!=current)return -1;
            phase=current;
        }
    }
    return phase;
}

bool cb1_master_reference_select_el(struct pl_cb1_dovi_reference *raw,
    const struct pl_frame *source,const void *metadata,const struct cb1_master_el_source *hint)
{
    if(!raw || !source || !metadata)return false;
    raw->el_filter=PL_CB1_DOVI_EL_MASTER;
    if(!raw->residual)return true;
    const struct pl_frame *el=source->enhancement_layer;
    if(!el || el->num_overlays)return false;
    const int phase=cb1_master_chroma_phase(source);
    if(phase<0)return false;
    int scale=av_dovi_get_header(metadata)->el_spatial_resampling_filter_flag?2:1;
    enum pl_cb1_dovi_el_filter filter=hint?hint->filter:PL_CB1_DOVI_EL_MASTER;
    if(filter==PL_CB1_DOVI_EL_PREFILTERED){
        if(scale!=2 || hint->native_width<=0 || hint->native_width!=source->crop.x1/2 ||
           hint->native_height<=0 || hint->native_height!=source->crop.y1/2 || hint->native_phase!=phase ||
           !pl_cb1_dovi_reference_prefiltered_supported(el,raw->el_depth,source->crop.x1,source->crop.y1))
            return false;
    }else{
        if(filter!=PL_CB1_DOVI_EL_MASTER && filter!=PL_CB1_DOVI_EL_BILINEAR)return false;
        if(!pl_cb1_dovi_reference_frame_supported(el,raw->el_depth) ||
           el->crop.x1*scale!=source->crop.x1 || el->crop.y1*scale!=source->crop.y1 ||
           cb1_master_chroma_phase(el)!=phase)return false;
    }
    raw->el_filter=filter;
    return true;
}

static enum cb1_master_status master_reconstruct(pl_renderer renderer,
    const struct pl_frame *source,const void *metadata,size_t bytes,
    double pts,double el_pts,pl_tex target,const struct pl_hook *const *hooks,int num_hooks,
    const int active_rows[2],pl_buf host,bool regrade,const struct cb1_master_el_source *el_source,
    const pl_rect2d *probe)
{
    if(!renderer || !source || !target || !isfinite(pts))return CB1_MASTER_INVALID;
    const struct pl_frame *el=source->enhancement_layer;
    struct pl_cb1_dovi_reference raw;
    struct dvbridge_color mapped;
    enum cb1_master_status status=reference_map(&raw,&mapped,metadata,bytes,el && pts==el_pts);
    if(status!=CB1_MASTER_READY)return status;
    if(!pl_cb1_dovi_reference_frame_supported(source,raw.bl_depth) || source->num_overlays ||
       !cb1_master_reference_select_el(&raw,source,metadata,el_source))
        return CB1_MASTER_UNSUPPORTED;
    const struct pl_tex_params *out=&target->params;
    const pl_fmt fmt=out->format;
    if(!out->renderable || !fmt || out->w!=source->crop.x1 || out->h!=source->crop.y1 ||
       fmt->num_components!=4)
        return CB1_MASTER_UNSUPPORTED;
    if(host){
        if(!num_hooks || fmt->type!=PL_FMT_UNORM || fmt->component_depth[0]!=8 ||
           out->w!=3840 || out->h!=2160 || !host->data || !host->params.storable ||
           host->params.size<3840ULL*2160*16)
            return CB1_MASTER_UNSUPPORTED;
    }else{
        bool fp32=fmt->type==PL_FMT_FLOAT && fmt->component_depth[0]==32 &&
                  fmt->component_depth[1]==32 && fmt->component_depth[2]==32;
        bool compact=((regrade && num_hooks) || probe) && fmt->type==PL_FMT_UNORM;
        for(int i=0;i<4;i++)compact=compact && fmt->component_depth[i]==16;
        if(!fp32 && !compact)return CB1_MASTER_UNSUPPORTED;
    }

    struct pl_frame image=*source;
    image.enhancement_layer=raw.residual?el:NULL;
    if(raw.residual){
        /* libplacebo acquires the EL only for a DOVI frame with active NLQ.
         * The exact shader still reads the original decoder storage bits. */
        image.repr=mapped.repr;
        image.repr.bits=source->repr.bits;
        image.color=mapped.color;
    }
    struct pl_frame output={.num_planes=1,.planes={{.texture=target,.components=4,
        .component_mapping={0,1,2,3}}},.repr=pl_color_repr_rgb,.crop=source->crop};
    /* Transport here only disables libplacebo colour conversion. The texture
     * contains components, with no packing, HDMI signaling or metadata edits. */
    raw.contract=2;
    struct pl_render_params params=pl_render_default_params;
    params.cb1_dovi_reference=&raw;
#ifdef PL_HAVE_CB1_LLDV_HOST
    params.cb1_lldv_host=host;
#else
    if(host)return CB1_MASTER_UNSUPPORTED;
#endif
    params.cb1_dovi_transport=true;
    params.min_fbo_precision=32;
    params.disable_linear_scaling=true;
    params.sigmoid_params=NULL;
    params.peak_detect_params=NULL;
    params.dither_params=NULL;
    params.frame_mixer=NULL;
    params.hooks=hooks;
    params.num_hooks=num_hooks;
#ifdef PL_HAVE_CB1_REFERENCE_REGION
    if(probe && out->w==3840 && out->h==2160)
        return pl_render_image_cb1_reference_region(renderer,&image,&output,&params,*probe)
            ? CB1_MASTER_READY : CB1_MASTER_FAILED;
#endif
    const bool prune=num_hooks && active_rows && out->w==3840 && out->h==2160 &&
        !output.crop.x0 && !output.crop.y0 && !image.rotation &&
        (active_rows[0]>0 || active_rows[1]<out->h);
    const bool ok=prune?pl_render_image_cb1_active_rows(renderer,&image,&output,&params,
        active_rows[0],active_rows[1]):pl_render_image(renderer,&image,&output,&params);
    return ok?CB1_MASTER_READY:CB1_MASTER_FAILED;
}

bool cb1_master_probe_rows(pl_renderer renderer,const struct pl_frame *paired_source,
    const void *metadata,size_t bytes,pl_tex target,const struct cb1_master_el_source *el,
    int first,int end)
{
    if(!target || first<0 || first>=end || end>target->params.h)return false;
    const pl_rect2d region={0,first,target->params.w,end};
    /* The decoder has already paired the layers before import. */
    return master_reconstruct(renderer,paired_source,metadata,bytes,0,0,target,
        NULL,0,NULL,NULL,false,el,&region)==CB1_MASTER_READY;
}

enum cb1_master_status cb1_master_reconstruct(pl_renderer renderer,
    const struct pl_frame *source,const void *metadata,size_t bytes,
    double pts,double el_pts,pl_tex target,const struct pl_hook *finish,const int active_rows[2],pl_buf host)
{
    return cb1_master_reconstruct_hooks(renderer,source,metadata,bytes,pts,el_pts,target,
        finish?&finish:NULL,finish?1:0,active_rows,host);
}

enum cb1_master_status cb1_master_reconstruct_hooks(pl_renderer renderer,
    const struct pl_frame *source,const void *metadata,size_t bytes,
    double pts,double el_pts,pl_tex target,const struct pl_hook *const *hooks,
    int num_hooks,const int active_rows[2],pl_buf host)
{
    return master_reconstruct(renderer,source,metadata,bytes,pts,el_pts,target,
        hooks,num_hooks,active_rows,host,false,NULL,NULL);
}

enum cb1_master_status cb1_master_reconstruct_regrade_filtered(pl_renderer renderer,
    const struct pl_frame *source,const void *metadata,size_t bytes,
    double pts,double el_pts,pl_tex target,const struct pl_hook *finish,const int active_rows[2],
    const struct cb1_master_el_source *el_source)
{
    return master_reconstruct(renderer,source,metadata,bytes,pts,el_pts,target,
        finish?&finish:NULL,finish?1:0,active_rows,NULL,true,el_source,NULL);
}

enum cb1_master_status cb1_master_reconstruct_regrade(pl_renderer renderer,
    const struct pl_frame *source,const void *metadata,size_t bytes,
    double pts,double el_pts,pl_tex target,const struct pl_hook *finish,const int active_rows[2])
{
    return cb1_master_reconstruct_regrade_filtered(renderer,source,metadata,bytes,pts,el_pts,target,finish,active_rows,NULL);
}
