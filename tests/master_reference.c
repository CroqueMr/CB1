/* SPDX-License-Identifier: GPL-3.0-or-later */
#define main preview7_native_control_main
#include "native_fidelity.c"
#undef main
#if __has_include("cb1_master_reference.h")
#include "cb1_master_reference.h"
#include "cb1_circuit.h"
#include <libplacebo/shaders/custom.h>
static unsigned reference_intermediates;
static bool scaled_quad_proof;
static bool actual_scaled_quad;
static bool track_reference_render(pl_renderer,const struct pl_frame *,const struct pl_frame *,const struct pl_render_params *);
#define pl_render_image track_reference_render
#include "../src/dvbridge_render.c"
#undef pl_render_image
#include "reference/master_vectors.h"
#include "hdr10_expert_fixture.h"
extern bool pl_shader_dovi_reference_component(pl_shader,const struct pl_cb1_dovi_reference *,
    int,pl_shader,pl_shader) __attribute__((weak));
#endif

static const struct pl_render_params *reference_test_params(const struct pl_render_params *,
    struct pl_render_params *,struct pl_cb1_dovi_reference *);
static bool track_reference_render(pl_renderer renderer,const struct pl_frame *source,
    const struct pl_frame *target,const struct pl_render_params *params)
{
    if(params->cb1_dovi_reference && target->planes[0].texture->params.format->type==PL_FMT_FLOAT)
        reference_intermediates++;
    struct pl_render_params copy;
    struct pl_cb1_dovi_reference legacy;
    params=reference_test_params(params,&copy,&legacy);
    if(scaled_quad_proof && !params->cb1_dovi_reference && params->num_hooks==1)
        actual_scaled_quad=((const struct active_mask *)params->hooks[0]->priv)->scaled_quad;
    return pl_render_image(renderer,source,target,params);
}

static bool full_reference_rows;
static int reference_rows[2];
static bool paired_reference_contract;
static bool expect_identity_fusion;
static bool expect_identity_quad;
static unsigned observed_reference_passes;
static void count_reference_pass(void *priv,const struct pl_render_info *info)
{
    (void)priv;observed_reference_passes++;
    if(expect_identity_quad && info->pass->shader->params.gpu->glsl.subgroup_size)
        assert(strstr(info->pass->shader->description,"Exact identity chroma"));
}
static const struct pl_render_params *reference_test_params(const struct pl_render_params *params,
    struct pl_render_params *copy,struct pl_cb1_dovi_reference *legacy)
{
    if(paired_reference_contract && params->cb1_dovi_reference){
        /* The adapter must select the existing exact paired-row implementation. */
        assert(params->cb1_dovi_reference->contract==2);
        if(full_reference_rows){
            *copy=*params;*legacy=*params->cb1_dovi_reference;
            legacy->contract=1;copy->cb1_dovi_reference=legacy;params=copy;
        }else if(expect_identity_fusion){
            assert(!params->info_callback);
            *copy=*params;copy->info_callback=count_reference_pass;params=copy;
        }
    }
    if(scaled_quad_proof){
        *copy=*params;copy->info_callback=count_reference_pass;params=copy;
    }
    return params;
}
bool __real_pl_render_image_cb1_active_rows(pl_renderer,const struct pl_frame *,
    const struct pl_frame *,const struct pl_render_params *,int,int);
bool __wrap_pl_render_image_cb1_active_rows(pl_renderer r,const struct pl_frame *source,
    const struct pl_frame *target,const struct pl_render_params *params,int y0,int y1)
{
    struct pl_render_params copy;
    struct pl_cb1_dovi_reference legacy;
    reference_rows[0]=y0;reference_rows[1]=y1;
    params=reference_test_params(params,&copy,&legacy);
    return full_reference_rows?pl_render_image(r,source,target,params):
        __real_pl_render_image_cb1_active_rows(r,source,target,params,y0,y1);
}

static void current_stages(void)
{
    struct reference_gpu g=reference_gpu_create();
    size_t bytes;AVDOVIMetadata *m=task3_fixture(&bytes);
    AVDOVIRpuDataHeader *h=av_dovi_get_header(m);
    h->vdr_bit_depth=12;h->coef_log2_denom=23;
    AVDOVIDataMapping *mapping=av_dovi_get_mapping(m);
    for(int c=0;c<3;c++){
        mapping->curves[c].pivots[0]=256;mapping->curves[c].pivots[1]=768;
        mapping->curves[c].poly_order[0]=2;
        mapping->curves[c].poly_coef[0][1]=0;
        mapping->curves[c].poly_coef[0][2]=1<<23;
    }
    float value=sample(&g,m,900.f/1024,0,true);
    printf("{\"stage\":\"polynomial\",\"reference_code\":2304,\"current_code\":%u,\"current_value\":%.9g}\n",
        (unsigned)floorf(value*4096+.5f),value);
    av_free(m);reference_gpu_destroy(&g);
}

static void raw_contract(void)
{
#ifdef CB1_MASTER_REFERENCE_API
    assert(CB1_DV_DV_MASTER_REFERENCE==9 && DVBRIDGE_MODE_MASTER_REFERENCE==5);
    assert(!strcmp(cb1_circuit_version(CB1_DV_DV_REFERENCE),"CB1-DVDVR.1.1"));
    assert(!strcmp(cb1_circuit_version(CB1_DV_DV_MASTER_REFERENCE),"CB1-DVDVMR.1.1"));
    struct dvbridge_policy policy={.revision=1,.mode=DVBRIDGE_MODE_MASTER_REFERENCE};
    assert(dvbridge_policy_validate(&policy)==DVBRIDGE_POLICY_VALID);
    size_t bytes;AVDOVIMetadata *m=task3_fixture(&bytes);
    AVDOVIRpuDataHeader *h=av_dovi_get_header(m);
    AVDOVIColorMetadata *color=av_dovi_get_color(m);
    h->vdr_bit_depth=12;h->coef_log2_denom=23;
    color->signal_bit_depth=12;
    struct pl_cb1_dovi_reference result={0};
    int64_t exact=(INT64_C(1)<<24)+1;
    av_dovi_get_mapping(m)->curves[0].poly_coef[0][1]=exact;
    assert(cb1_master_reference_map(&result,m,bytes,false)==CB1_MASTER_READY);
    assert(result.comp[0].poly[0][1]==exact);
    assert(result.contract==1 && result.bl_depth==10 && result.output_depth==12);
    h->bl_bit_depth=16;
    assert(cb1_master_reference_map(&result,m,bytes,false)==CB1_MASTER_UNSUPPORTED);
    struct pl_cb1_dovi_reference zero={0};assert(!memcmp(&result,&zero,sizeof(result)));
    h->bl_bit_depth=10;h->disable_residual_flag=0;
    assert(cb1_master_reference_map(&result,m,bytes,false)==CB1_MASTER_READY);
    av_dovi_get_mapping(m)->nlq[0].vdr_in_max=131072;
    av_dovi_get_mapping(m)->nlq[0].linear_deadzone_slope=8192;
    assert(cb1_master_reference_map(&result,m,bytes,false)==CB1_MASTER_INVALID);
    assert(cb1_master_reference_map(&result,m,bytes,true)==CB1_MASTER_READY);
    av_dovi_get_mapping(m)->nlq[0].linear_deadzone_slope=UINT64_MAX;
    assert(cb1_master_reference_map(&result,m,bytes,true)==CB1_MASTER_UNSUPPORTED);
    assert(!memcmp(&result,&zero,sizeof(result)));
    h->disable_residual_flag=1;
    color->signal_eotf=18;
    assert(cb1_master_reference_map(&result,m,bytes,false)==CB1_MASTER_UNSUPPORTED);
    assert(!memcmp(&result,&zero,sizeof(result)));
    color->signal_eotf=65535;
    h->spatial_resampling_filter_flag=1;
    assert(cb1_master_reference_map(&result,m,bytes,false)==CB1_MASTER_UNSUPPORTED);
    h->spatial_resampling_filter_flag=0;
    /* MEL's unused EL filter and canonical zero NLQ require no EL image. */
    for(int c=0;c<3;c++)av_dovi_get_mapping(m)->nlq[c]=(AVDOVINLQParams){.vdr_in_max=1u<<23};
    av_dovi_get_mapping(m)->nlq_method_idc=AV_DOVI_NLQ_LINEAR_DZ;
    h->disable_residual_flag=0;h->el_spatial_resampling_filter_flag=1;
    assert(cb1_master_reference_map(&result,m,bytes,false)==CB1_MASTER_READY);
    assert(!result.residual);
    for(int c=0;c<3;c++)av_dovi_get_mapping(m)->nlq[c]=(AVDOVINLQParams){.nlq_offset=512,
        .vdr_in_max=1048576,.linear_deadzone_slope=2048};
    assert(cb1_master_reference_map(&result,m,bytes,true)==CB1_MASTER_READY && result.residual);
    h->el_spatial_resampling_filter_flag=2;
    assert(cb1_master_reference_map(&result,m,bytes,true)==CB1_MASTER_UNSUPPORTED);
    h->el_spatial_resampling_filter_flag=0;h->disable_residual_flag=1;
    av_dovi_get_mapping(m)->num_x_partitions=2;
    assert(cb1_master_reference_map(&result,m,bytes,false)==CB1_MASTER_UNSUPPORTED);
    av_dovi_get_mapping(m)->num_x_partitions=0;
    av_dovi_get_mapping(m)->curves[0].poly_coef[0][1]=INT64_MAX;
    assert(cb1_master_reference_map(&result,m,bytes,false)==CB1_MASTER_UNSUPPORTED);
    av_free(m);
#else
    assert(!"Master Reference raw API missing");
#endif
}

static void arithmetic(void)
{
#ifdef CB1_MASTER_REFERENCE_API
    assert(pl_shader_dovi_reference_component && "exact GPU component primitive missing");
    struct reference_gpu g=reference_gpu_create();
    pl_dispatch dispatch=pl_dispatch_create(NULL,g.gl->gpu);
    int vector_count=sizeof(master_vectors)/sizeof(*master_vectors);
    for(int witness=0;witness<39+vector_count;witness++){
        size_t bytes;AVDOVIMetadata *m=task3_fixture(&bytes);
        AVDOVIRpuDataHeader *h=av_dovi_get_header(m);
        h->vdr_bit_depth=12;h->coef_log2_denom=23;
        AVDOVIDataMapping *mapping=av_dovi_get_mapping(m);
        int component=0,bl[3]={900,0,0},el=512;
        unsigned expected=2304;
        if(witness>=31+vector_count){
            int edge=witness-31-vector_count;
            bl[0]=512;mapping->curves[0].poly_coef[0][1]=1<<23;
            if(edge<5){
                h->disable_residual_flag=0;
                mapping->nlq[0]=(AVDOVINLQParams){.nlq_offset=512,.vdr_in_max=1048576,
                    .linear_deadzone_slope=edge==2?UINT64_C(1)<<33:16384+(edge==1),
                    .linear_deadzone_threshold=edge==4?UINT64_C(1)<<35:0};
                el=edge==3?0:65535;expected=edge==3?1536:2560;
            }else{
                mapping->curves[0].poly_coef[0][0]=edge==6?-INT64_C(2147483649):INT64_C(2147483647)+(edge==5);
                mapping->curves[0].poly_coef[0][1]=0;expected=edge==6?0:4095;
            }
        }else if(witness>=29+vector_count){
            h->coef_log2_denom=6;h->disable_residual_flag=0;
            mapping->curves[0].poly_coef[0][0]=32;mapping->curves[0].poly_coef[0][1]=0;
            mapping->nlq[0]=(AVDOVINLQParams){.nlq_offset=512,.vdr_in_max=1,.linear_deadzone_slope=1};
            el=witness==29+vector_count?513:511;expected=el==513?2080:2016;
        }else if(witness>=22+vector_count){
            static const int samples[]={63,64,511,512,513,940,941};
            int value=samples[witness-22-vector_count];bl[0]=value;
            AVDOVIReshapingCurve *curve=&mapping->curves[0];
            curve->num_pivots=3;curve->pivots[0]=64;curve->pivots[1]=512;curve->pivots[2]=940;
            curve->poly_coef[0][1]=1<<23;
            curve->mapping_idc[1]=AV_DOVI_MAPPING_POLYNOMIAL;curve->poly_order[1]=2;curve->poly_coef[1][2]=1<<23;
            expected=value<512?4*(value<64?64:value):(((value>940?940:value)*(value>940?940:value)+128)>>8);
        }else if(witness>=22){
            const struct master_vector *v=&master_vectors[witness-22];
            h->vdr_bit_depth=v->depth;h->disable_residual_flag=0;
            memcpy(bl,v->bl,sizeof(bl));el=v->el;expected=v->expected;
            component=v->method?1:0;
            AVDOVIReshapingCurve *curve=&mapping->curves[component];
            curve->mapping_idc[0]=v->method;
            if(v->method){
                curve->mmr_order[0]=v->order;curve->mmr_constant[0]=v->coeff[0];
                memcpy(curve->mmr_coef[0],v->coeff+1,sizeof(curve->mmr_coef[0]));
            }else{
                curve->poly_order[0]=v->order;
                memcpy(curve->poly_coef[0],v->coeff,sizeof(curve->poly_coef[0]));
            }
            mapping->nlq[component]=(AVDOVINLQParams){.nlq_offset=512,.vdr_in_max=131072,
                .linear_deadzone_slope=8192,.linear_deadzone_threshold=4096};
        }else if(witness==0){
            mapping->curves[0].pivots[0]=256;mapping->curves[0].pivots[1]=768;
            mapping->curves[0].poly_order[0]=2;
            mapping->curves[0].poly_coef[0][1]=0;mapping->curves[0].poly_coef[0][2]=1<<23;
        }else if(witness<=3){
            h->disable_residual_flag=0;
            mapping->curves[0].poly_coef[0][0]=1<<21;mapping->curves[0].poly_coef[0][1]=0;
            mapping->nlq[0]=(AVDOVINLQParams){.nlq_offset=512,.vdr_in_max=131072,
                .linear_deadzone_slope=8192,.linear_deadzone_threshold=4096};
            el=witness==1?768:witness==2?256:512;
            expected=witness==1?1088:witness==2?960:1024;
        }else{
            component=1;bl[0]=513;bl[1]=511;bl[2]=979;
            AVDOVIReshapingCurve *curve=&mapping->curves[1];
            curve->mapping_idc[0]=AV_DOVI_MAPPING_MMR;
            bool nonlinear=witness!=5;
            unsigned bias=witness>=6?witness-6:0;
            curve->mmr_order[0]=nonlinear?3:1;
            curve->mmr_coef[0][nonlinear?2:0][nonlinear?6:0]=1<<23;
            curve->mmr_constant[0]=128*bias;
            /* Literal mapped V=894. Sweep all low bits through final rounding. */
            expected=nonlinear?((894+bias+8)>>4):2052;
        }
        struct pl_cb1_dovi_reference raw;
        assert(cb1_master_reference_map(&raw,m,bytes,true)==CB1_MASTER_READY);
        pl_shader shader=pl_dispatch_begin(dispatch);
        pl_shader base=pl_shader_alloc(NULL,pl_shader_params(.gpu=g.gl->gpu,.id=1));
        pl_shader enhancement=pl_shader_alloc(NULL,pl_shader_params(.gpu=g.gl->gpu,.id=2));
        char body[160];snprintf(body,sizeof(body),"color=vec4(%d.0,%d.0,%d.0,1.0);",bl[0],bl[1],bl[2]);
        assert(pl_shader_custom(base,&(struct pl_custom_shader){.input=PL_SHADER_SIG_NONE,
            .output=PL_SHADER_SIG_COLOR,.body=body}));
        snprintf(body,sizeof(body),"color=vec4(%d.0);",el);
        assert(pl_shader_custom(enhancement,&(struct pl_custom_shader){.input=PL_SHADER_SIG_NONE,
            .output=PL_SHADER_SIG_COLOR,.body=body}));
        assert(pl_shader_dovi_reference_component(shader,&raw,component,base,enhancement));
        pl_shader_free(&base);pl_shader_free(&enhancement);
        pl_tex target=reference_texture(g.gl->gpu,1,1,NULL);
        assert(pl_dispatch_finish(dispatch,pl_dispatch_params(.shader=&shader,.target=target)));
        float value[4];reference_read(g.gl->gpu,target,0,0,1,1,value);
        fprintf(stderr,"Master witness %d: %.9g, expected %u\n",witness,value[0],expected);
        assert(value[0]==expected);
        pl_tex_destroy(g.gl->gpu,&target);av_free(m);
    }
    pl_dispatch_destroy(&dispatch);reference_gpu_destroy(&g);
#else
    assert(!"Master Reference GPU component API missing");
#endif
}

static int chroma_code(int c,int x,int y)
{ x=x<0?0:x>15?15:x;y=y<0?0:y>15?15:y;return ((c==1?43:19)*x+(c==1?107:87)*y)%1024; }

// Scalar reference for the missing TOP_LEFT row. The range can grow
// only at a crest or trough supported on both sides of the interval.
static int half_chroma(const int q[6])
{
    int lo=q[2]<q[3]?q[2]:q[3],hi=q[2]+q[3]-lo;
    int detail=abs(q[2]-q[3]);
    if(abs(q[1]-q[0])>detail)detail=abs(q[1]-q[0]);
    if(abs(q[5]-q[4])>detail)detail=abs(q[5]-q[4]);
    if(q[1]<q[2] && q[4]<q[3])
        hi+=fmin(detail,fmin(q[2]-q[1],q[3]-q[4]));
    if(q[1]>q[2] && q[4]>q[3])
        lo-=fmin(detail,fmin(q[1]-q[2],q[4]-q[3]));
    const int sum=9*q[0]-50*q[1]+225*q[2]+225*q[3]-50*q[4]+9*q[5];
    return fmax(lo,fmin(hi,round(sum/368.0)));
}

static void spatial_case(int storage,int shift,bool top,bool interleaved,int mmr,bool paired)
{
#ifdef CB1_MASTER_REFERENCE_API
    struct reference_gpu g=reference_gpu_create();
    pl_renderer renderer=pl_renderer_create(g.log,g.gl->gpu);
    size_t bytes;AVDOVIMetadata *m=task3_fixture(&bytes);
    AVDOVIRpuDataHeader *h=av_dovi_get_header(m);
    h->vdr_bit_depth=12;h->coef_log2_denom=23;
    for(int c=0;c<3;c++)av_dovi_get_mapping(m)->curves[c].poly_coef[0][1]=1<<23;
    struct dvbridge_color mapped;assert(dvbridge_map_color(&mapped,m,bytes,false));
    struct pl_cb1_dovi_reference raw;
    assert(cb1_master_reference_map(&raw,m,bytes,false)==CB1_MASTER_READY);
    if(paired)raw.contract=2;
    if(storage==8){
        raw.bl_depth=8;
        for(int c=0;c<3;c++)raw.comp[c].pivots[1]=255;
    }
    if(mmr==1){
        raw.comp[0].order[0]=2;raw.comp[0].poly[0][1]=0;raw.comp[0].poly[0][2]=1<<23;
        raw.comp[1].method[0]=1;raw.comp[1].order[0]=1;raw.comp[1].mmr[0][0][0]=1<<23;
    }
    if(mmr==2)for(int c=1;c<3;c++){
        raw.comp[c].num_pivots=9;
        for(int p=0;p<9;p++)raw.comp[c].pivots[p]=p==8?1023:p*128;
        for(int p=0;p<8;p++){
            raw.comp[c].method[p]=1;raw.comp[c].order[p]=3;
            raw.comp[c].mmr[p][0][c]=1<<23;
        }
    }
    struct pl_frame source={.num_planes=interleaved?2:3,.repr=mapped.repr,.color=mapped.color,.crop={0,0,32,32}};
    source.repr.bits=(struct pl_bit_encoding){.sample_depth=storage,.color_depth=raw.bl_depth,.bit_shift=shift};
    for(int c=0;c<source.num_planes;c++){
        int size=c?16:32,lanes=c && interleaved?2:1;
        uint16_t values[1024];uint8_t bytes8[1024];
        for(int y=0;y<size;y++)for(int x=0;x<size;x++)for(int lane=0;lane<lanes;lane++){
            int value=c?chroma_code(c+lane,x,y):32*y+x;
            if(storage==8)value>>=2;
            values[(y*size+x)*lanes+lane]=value<<shift;
            bytes8[(y*size+x)*lanes+lane]=value;
        }
        pl_fmt fmt=pl_find_fmt(g.gl->gpu,PL_FMT_UNORM,lanes,storage,storage,PL_FMT_CAP_SAMPLEABLE);assert(fmt);
        source.planes[c]=(struct pl_plane){.components=lanes,.component_mapping={c,2},
            .shift_x=c?-.5f:0,.shift_y=c && top?-.5f:0};
        source.planes[c].texture=pl_tex_create(g.gl->gpu,pl_tex_params(.w=size,.h=size,
            .format=fmt,.sampleable=true,.initial_data=storage==8?(void*)bytes8:(void*)values));
        assert(source.planes[c].texture);
    }
    pl_tex output=reference_texture(g.gl->gpu,32,32,NULL);
    struct pl_frame target=reference_frame(output,32,32);target.color=mapped.color;target.repr=pl_color_repr_rgb;
    struct pl_render_params params=pl_render_default_params;
    params.cb1_dovi_reference=&raw;params.cb1_dovi_transport=true;
    params.peak_detect_params=NULL;params.dither_params=NULL;params.frame_mixer=NULL;
    params.sigmoid_params=NULL;params.disable_linear_scaling=true;params.min_fbo_precision=32;
    assert(pl_render_image(renderer,&source,&target,&params));
    float values[32*32*4];reference_read(g.gl->gpu,output,0,0,32,32,values);
    const int weights[2][6]={{2,-12,65,222,-25,4},{4,-25,222,65,-12,2}};
    for(int y=0;y<32;y++)for(int x=0;x<32;x++)for(int c=0;c<3;c++){
        unsigned got=(unsigned)floorf(values[(y*32+x)*4+c]*4095+.5f);
        int expected=storage==8?((32*y+x)>>2)*16:4*(32*y+x);
        if(mmr==1 && !c)expected=((32*y+x)*(32*y+x)+128)>>8;
        if(c){
            int taps[8];
            for(int i=0;i<8;i++){
                int row=y/2+i-4+(top?1:y%2);
                int raw=chroma_code(c,x/2,row);
                taps[i]=storage==8?(raw>>2)*16:raw*4;
                if(mmr==1 && c==1){
                    int clipped=row<0?0:row>15?15:row;
                    taps[i]=4*(64*clipped+2*(x/2)+16);
                }
            }
            if(top){
                expected=(y&1)?half_chroma(taps+1):taps[3];
            }else{
                int sum=128;
                for(int i=0;i<6;i++)sum+=weights[y%2][i]*taps[i+1];
                expected=sum>>8;
                int rise=0,fall=0;
                for(int i=1;i<8;i++){
                    int delta=taps[i]-taps[i-1];
                    if(delta>0)rise+=delta;
                    else fall-=delta;
                }
                int detail=abs(taps[3]-taps[4]);
                for(int i=0;i<2;i++)
                    detail=fmax(detail,fmin(abs(taps[i]-taps[i+1]),abs(taps[7-i]-taps[6-i])));
                int margin=fmin(detail,fmin(rise,fall));
                int lo=fmin(taps[3],taps[4]),hi=fmax(taps[3],taps[4]);
                expected=fmax(lo-margin,fmin(hi+margin,expected));
            }
            expected=expected<0?0:expected>4095?4095:expected;
        }
        if(got!=expected)fprintf(stderr,"spatial (%d,%d,%d): %u expected %u\n",x,y,c,got,expected);
        assert(got==expected);
    }
    target.planes[0].flipped=true;
    assert(pl_render_image(renderer,&source,&target,&params));
    float flipped[32*32*4];reference_read(g.gl->gpu,output,0,0,32,32,flipped);
    for(int y=0;y<32;y++)for(int x=0;x<32;x++)for(int c=0;c<3;c++)
        assert(roundf(flipped[(y*32+x)*4+c]*4095)==roundf(values[((31-y)*32+x)*4+c]*4095));
    target.planes[0].flipped=false;
    if(!interleaved){
        source.planes[2].shift_y=-.5f;
        assert(!pl_render_image(renderer,&source,&target,&params));
    }
    for(int c=0;c<source.num_planes;c++)pl_tex_destroy(g.gl->gpu,&source.planes[c].texture);
    pl_tex_destroy(g.gl->gpu,&output);pl_renderer_destroy(&renderer);
    av_free(m);reference_gpu_destroy(&g);
#else
    assert(!"Master Reference source API missing");
#endif
}

static void player_led_fixture_color(AVDOVIMetadata *m)
{
    AVDOVIColorMetadata *color=av_dovi_get_color(m);
    const AVRational matrix[9]={{1,1},{0,1},{1,2},{1,1},{-1,4},{-1,4},{1,1},{1,2},{0,1}};
    memcpy(color->ycc_to_rgb_matrix,matrix,sizeof(matrix));
    for(int i=1;i<3;i++)color->ycc_to_rgb_offset[i]=(AVRational){1,2};
}

static float player_led_reference_rgb(unsigned channel,int y,int u,int v)
{
    const float hpe_to_rgb[3][3]={{3.06441879,-2.16597676,.10155818},
        {-.65612108,1.78554118,-.12943749},{.01736321,-.04725154,1.03004253}};
    float q[3]={(y+.5f*v)/4096,(y-.25f*(u+v))/4096,(y+.5f*u)/4096};
    float expected=0;
    for(int i=0;i<3;i++)
        expected+=hpe_to_rgb[channel][i]*pl_hdr_rescale(PL_HDR_PQ,PL_HDR_NITS,q[i])/1000;
    return expected;
}

static struct pl_hook_res player_led_fail_hook(void *priv,const struct pl_hook_params *params)
{
    (void)priv;(void)params;
    return (struct pl_hook_res){.failed=true};
}

static void player_led_pixels(pl_gpu gpu,struct pl_frame source,pl_tex output)
{
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    av_dovi_get_header(m)->bl_video_full_range_flag=1;
    AVDOVIColorMetadata *color=av_dovi_get_color(m);
    color->signal_color_space=2;
    color->signal_full_range_flag=1;
    color->signal_bit_depth=12;
    player_led_fixture_color(m);
    const unsigned ramp[8]={0,16,64,256,512,640,740,980};
    uint16_t codes[64];
    for(int i=0;i<64;i++)codes[i]=ramp[i%8]<<6;
    struct pl_tex_params texture=source.planes[0].texture->params;
    texture.initial_data=codes;
    source.planes[0].texture=pl_tex_create(gpu,&texture);assert(source.planes[0].texture);
    struct dvbridge_renderer *renderer=dvbridge_renderer_create(gpu);assert(renderer);
    struct dvbridge_policy policy={.revision=1,.mode=DVBRIDGE_MODE_HDR10_EXPERT,
        .tv={1000,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
    struct dvbridge_creative_plan applied;
    float original[64*4],pixels[64*4];
    *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={0,3079,1500}};
    m->num_ext_blocks=1;
    const struct pl_hook fail={.stages=PL_HOOK_OUTPUT,.input=PL_HOOK_SIG_COLOR,
        .hook=player_led_fail_hook,.signature=player_led_hook_signature};
    cb1_master_reconstruct(renderer->renderer,&source,m,bytes,1,NAN,output,&fail,NULL,NULL);
    applied.applied_levels=UINT32_MAX;
    assert(dvbridge_render_player_led(renderer,&policy,&source,m,bytes,1,NAN,output,&applied)==CB1_MASTER_FAILED);
    assert(applied.applied_levels==UINT32_MAX);
    dvbridge_renderer_reset(renderer);
    assert(dvbridge_render_player_led(renderer,&policy,&source,m,bytes,1,NAN,output,&applied)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,8,pixels);
    for(int c=0;c<3;c++){
        assert(pixels[c]==0);
        assert(pixels[4+c]>0 && pixels[4+c]<pixels[8+c]);
        float gray=pl_hdr_rescale(PL_HDR_PQ,PL_HDR_NITS,0.5f)/1000;
        float bright=pl_hdr_rescale(PL_HDR_PQ,PL_HDR_NITS,0.625f)/1000;
        assert(fabsf(pixels[16+c]-gray)<2e-4f && fabsf(pixels[20+c]-bright)<2e-4f);
        assert(pixels[20+c]>.203f && pixels[20+c]<pixels[24+c] && pixels[24+c]<pixels[28+c]);
    }
    memcpy(original,pixels,sizeof(original));
    *av_dovi_get_ext(m,1)=(AVDOVIDmData){.level=5,
        .l5={.left_offset=2,.right_offset=1,.top_offset=1,.bottom_offset=2}};
    m->num_ext_blocks=2;
    assert(dvbridge_render_player_led(renderer,&policy,&source,m,bytes,1,NAN,output,NULL)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,8,pixels);
    for(int y=0;y<8;y++)for(int x=0;x<8;x++){
        size_t i=(y*8+x)*4;
        if(x>=2 && x<7 && y>=1 && y<6)
            assert(!memcmp(pixels+i,original+i,4*sizeof(float)));
        else
            assert(pixels[i]==0 && pixels[i+1]==0 && pixels[i+2]==0 && pixels[i+3]==1);
    }

    /* A GUI swatch in the upper letterbox must survive the L5 mask,
     * with the same orientation and alpha as the independent GUI raster. */
    {
        uint8_t gui_pixels[8*8*4]={0};
        gui_pixels[(7*8+4)*4+0]=255;
        gui_pixels[(7*8+4)*4+1]=255;
        gui_pixels[(7*8+4)*4+2]=255;
        gui_pixels[(7*8+4)*4+3]=255;
        gui_pixels[(4*8+3)*4+0]=255;
        gui_pixels[(4*8+3)*4+3]=128;
        const float endpoints[]={0,1};
        const pl_fmt gui_format=pl_find_named_fmt(gpu,"rgba8");
        const pl_fmt lut_format=pl_find_fmt(gpu,PL_FMT_FLOAT,1,16,32,PL_FMT_CAP_SAMPLEABLE|PL_FMT_CAP_LINEAR);
        assert(gui_format && lut_format);
        pl_tex gui_tex=pl_tex_create(gpu,pl_tex_params(.w=8,.h=8,.format=gui_format,
            .sampleable=true,.initial_data=gui_pixels));
        pl_tex lut=pl_tex_create(gpu,pl_tex_params(.w=2,.h=1,.format=lut_format,
            .sampleable=true,.initial_data=endpoints));
        assert(gui_tex && lut);
        const struct dvbridge_native_overlay gui={.texture=gui_tex,.degamma=lut};
        assert(dvbridge_render_player_led_gui(renderer,&policy,&source,m,bytes,1,NAN,output,&gui,NULL)==CB1_MASTER_READY);
        float composed[8*8*4];
        reference_read(gpu,output,0,0,8,8,composed);
        const pl_matrix3x3 transform=pl_get_color_mapping_matrix(
            pl_raw_primaries_get(PL_COLOR_PRIM_BT_709),pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020),
            PL_INTENT_RELATIVE_COLORIMETRIC);
        for(int y=0;y<8;y++)for(int x=0;x<8;x++){
            const int i=(y*8+x)*4;
            if(y==0 && x==4){
                for(int c=0;c<3;c++)assert(fabsf(composed[i+c]-.203f)<1e-5f);
            }else if(y==3 && x==3){
                for(int c=0;c<3;c++){
                    const float a=128.0f/255.0f;
                    const float expected=pixels[i+c]*(1-a)+transform.m[c][0]*.203f*a;
                    assert(fabsf(composed[i+c]-expected)<1e-5f);
                }
            }else{
                assert(!memcmp(composed+i,pixels+i,4*sizeof(float)));
            }
        }
        pl_tex_destroy(gpu,&gui_tex);
        pl_tex_destroy(gpu,&lut);
        assert(dvbridge_render_player_led(renderer,&policy,&source,m,bytes,1,NAN,output,NULL)==CB1_MASTER_READY);
    }
    pl_fmt rgba8=pl_find_named_fmt(gpu,"rgba8");
    assert(rgba8);
    pl_tex carrier=pl_tex_create(gpu,pl_tex_params(.w=8,.h=8,.format=rgba8,.renderable=true));
    assert(carrier);
    GLuint fbo;
    glGenFramebuffers(1,&fbo);
    for(unsigned bits=10;bits<=12;bits+=2){
        assert(dvbridge_pack_player_led_422(renderer,&policy,output,carrier,bits,true));
        uint8_t packed[8*8*4];
        glBindFramebuffer(GL_FRAMEBUFFER,fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,
            pl_opengl_unwrap(gpu,carrier,NULL,NULL,NULL),0);
        glReadPixels(0,0,8,8,GL_RGBA,GL_UNSIGNED_BYTE,packed);
        assert(glGetError()==GL_NO_ERROR);
        glBindFramebuffer(GL_FRAMEBUFFER,0);
        const uint8_t black[]={128,16,0,255};
        for(int y=0;y<8;y++){
            if(y>=2 && y<7)continue;
            for(int x=0;x<8;x++)assert(!memcmp(packed+(y*8+x)*4,black,sizeof(black)));
        }
        assert(memcmp(packed+(2*8+2)*4,black,sizeof(black)));
    }
    glDeleteFramebuffers(1,&fbo);
    pl_tex_destroy(gpu,&carrier);
    pl_tex fitted=NULL;
    const struct dvbridge_geometry same={8,8,0,0,8,8,8,8};
    const struct dvbridge_geometry placed={8,8,2,1,8,8,12,10};
    assert(dvbridge_fit_player_led(renderer,output,&fitted,same)==output && !fitted);
    assert(dvbridge_fit_player_led(renderer,output,&fitted,placed)==fitted && fitted);
    float placed_pixels[12*10*4];
    reference_read(gpu,fitted,0,0,12,10,placed_pixels);
    for(int y=0;y<10;y++)for(int x=0;x<12;x++){
        const float *pixel=placed_pixels+(y*12+x)*4;
        if(x>=2 && x<10 && y>=1 && y<9)
            assert(fabsf(pixel[0]-pixels[((y-1)*8+x-2)*4])<1e-6f);
        else
            assert(pixel[0]==0 && pixel[1]==0 && pixel[2]==0);
    }
    const struct dvbridge_geometry clipped={8,8,2,2,4,3,8,8,.crop={2,2,6,5}};
    assert(dvbridge_fit_player_led(renderer,output,&fitted,clipped)==fitted && fitted);
    float clipped_pixels[8*8*4];
    reference_read(gpu,fitted,0,0,8,8,clipped_pixels);
    for(int y=0;y<8;y++)for(int x=0;x<8;x++){
        const float *pixel=clipped_pixels+(y*8+x)*4;
        if(x>=2 && x<6 && y>=2 && y<5)
            assert(fabsf(pixel[0]-pixels[(y*8+x)*4])<1e-6f);
        else
            assert(pixel[0]==0 && pixel[1]==0 && pixel[2]==0);
    }
    pl_tex_destroy(gpu,&fitted);
    policy.expert_black_nits=.01;
    assert(dvbridge_render_player_led(renderer,&policy,&source,m,bytes,1,NAN,output,NULL)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,8,pixels);
    assert(pixels[4]==0 && pixels[(8+2)*4]>0 && pixels[(6*8+2)*4]==0);
    policy.expert_black_nits=0;
    *av_dovi_get_ext(m,2)=*av_dovi_get_ext(m,1);
    m->num_ext_blocks=3;
    assert(dvbridge_render_player_led(renderer,&policy,&source,m,bytes,1,NAN,output,NULL)==CB1_MASTER_READY);
    m->num_ext_blocks=2;
    av_dovi_get_ext(m,1)->l5.top_offset=6;
    assert(dvbridge_render_player_led(renderer,&policy,&source,m,bytes,1,NAN,output,NULL)==CB1_MASTER_READY);
    m->num_ext_blocks=1;
    policy.expert_black_nits=.01;
    assert(dvbridge_render_player_led(renderer,&policy,&source,m,bytes,1,NAN,output,NULL)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,8,pixels);
    for(int c=0;c<3;c++)assert(fabsf(pixels[c]-.01f/1000)<1e-6f);
    policy.expert_black_nits=0;
    pl_tex neutral=source.planes[1].texture;
    uint16_t chroma[32];
    for(int i=0;i<32;i++)chroma[i]=(i%2?528:496)<<6;
    texture=neutral->params;
    texture.initial_data=chroma;
    pl_tex colored=pl_tex_create(gpu,&texture);assert(colored);
    source.planes[1].texture=colored;
    assert(dvbridge_render_player_led(renderer,&policy,&source,m,bytes,1,NAN,output,&applied)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,8,pixels);
    for(int c=0;c<3;c++)
        assert(fabsf(pixels[16+c]-player_led_reference_rgb(c,2048,-64,64))<3e-4f);
    const uint64_t source_hash=applied.source_hash;
    const uint32_t source_levels=applied.preserved_levels;
    const struct cb1_cmv40_options always={.mode=CB1_CMV40_ALWAYS};
    dvbridge_renderer_set_cmv40(renderer,&always);
    assert(dvbridge_render_player_led(renderer,&policy,&source,m,bytes,1,NAN,output,&applied)==CB1_MASTER_READY);
    assert(applied.cmv40_status==CB1_CMV40_APPEND);
    assert(applied.cm4 && applied.l3_present && !applied.mastering_primaries_present);
    assert(!av_dovi_find_level(m,9));
    assert(!(applied.applied_levels&((1u<<3)|(1u<<8))) && m->num_ext_blocks==1);
    assert(applied.source_hash==source_hash && applied.source_bytes==bytes && applied.preserved_levels==source_levels);

    *av_dovi_get_ext(m,1)=(AVDOVIDmData){.level=2,.l2={.target_max_pq=3079,
        .trim_slope=3072,.trim_offset=2048,.trim_power=2048,.trim_chroma_weight=2048,
        .trim_saturation_gain=2048,.ms_weight=-1}};
    m->num_ext_blocks=2;
    av_dovi_get_ext(m,0)->l1.max_pq=3100;
    void *saved=av_memdup(m,bytes);assert(saved);
    const struct {
        struct cb1_cmv40_options options;
        enum cb1_cmv40_status expected;
    } choices[]={
        {{.mode=CB1_CMV40_DISABLED},CB1_CMV40_OFF},
        {{.mode=CB1_CMV40_NO_L2},CB1_CMV40_NOT_SELECTED},
        {{.mode=CB1_CMV40_ALWAYS},CB1_CMV40_APPEND},
        {{.mode=CB1_CMV40_AUTO,.trigger=2000},CB1_CMV40_NOT_SELECTED},
        {{.mode=CB1_CMV40_AUTO,.trigger=4000},CB1_CMV40_APPEND},
        {{.mode=CB1_CMV40_AUTO2},CB1_CMV40_APPEND},
        {{.mode=CB1_CMV40_AUTO2,.headroom=20},CB1_CMV40_APPEND},
    };
    for(unsigned i=0;i<sizeof(choices)/sizeof(*choices);i++){
        dvbridge_renderer_set_cmv40(renderer,&choices[i].options);
        assert(dvbridge_render_player_led(renderer,&policy,&source,m,bytes,1,NAN,output,&applied)==CB1_MASTER_READY);
        assert(applied.cmv40_status==choices[i].expected && applied.cm4==(choices[i].expected==CB1_CMV40_APPEND));
        assert((applied.applied_levels&(1u<<2)) && !(applied.applied_levels&(1u<<8)));
        assert(!memcmp(m,saved,bytes));
    }
    dvbridge_renderer_set_cmv40(renderer,&choices[1].options);
    dvbridge_renderer_set_l2_trims_disabled(renderer,true);
    assert(dvbridge_render_player_led(renderer,&policy,&source,m,bytes,1,NAN,output,&applied)==CB1_MASTER_READY);
    assert(applied.cmv40_status==CB1_CMV40_NOT_SELECTED && !(applied.applied_levels&(1u<<2)));
    assert((applied.preserved_levels&(1u<<2)) && !memcmp(m,saved,bytes));
    av_free(saved);
    av_dovi_get_ext(m,1)->l2.target_max_pq=0;
    assert(dvbridge_render_player_led(renderer,&policy,&source,m,bytes,1,NAN,output,&applied)==CB1_MASTER_READY);
    av_dovi_get_ext(m,1)->l2.target_max_pq=3079;
    dvbridge_renderer_set_l2_trims_disabled(renderer,false);

    m->num_ext_blocks=AV_DOVI_MAX_EXT_BLOCKS;
    dvbridge_renderer_set_cmv40(renderer,NULL);
    assert(dvbridge_render_player_led(renderer,&policy,&source,m,bytes,1,NAN,output,&applied)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,8,original);
    dvbridge_renderer_set_cmv40(renderer,&always);
    assert(dvbridge_render_player_led(renderer,&policy,&source,m,bytes,1,NAN,output,&applied)==CB1_MASTER_READY);
    assert(applied.cmv40_status==CB1_CMV40_REJECTED && (applied.applied_levels&(1u<<2)));
    reference_read(gpu,output,0,0,8,8,pixels);
    assert(!memcmp(original,pixels,sizeof(original)));
    dvbridge_renderer_set_l2_trims_disabled(renderer,true);
    assert(dvbridge_render_player_led(renderer,&policy,&source,m,bytes,1,NAN,output,&applied)==CB1_MASTER_READY);
    assert(applied.cmv40_status==CB1_CMV40_REJECTED && !(applied.applied_levels&(1u<<2)));
    assert(m->num_ext_blocks==AV_DOVI_MAX_EXT_BLOCKS);
    dvbridge_renderer_set_l2_trims_disabled(renderer,false);

    av_dovi_get_ext(m,0)->l1.max_pq=3650;
    *av_dovi_get_ext(m,2)=player_led_l3();
    *av_dovi_get_ext(m,3)=player_led_l8(3072,2048);
    m->num_ext_blocks=4;
    assert(dvbridge_render_player_led(renderer,&policy,&source,m,bytes,1,NAN,output,&applied)==CB1_MASTER_READY);
    assert(applied.cmv40_status==CB1_CMV40_EXISTING && !applied.mastering_primaries_present);
    assert(applied.applied_levels&(1u<<3));
    /* MS Weight also executes when the 3650 PQ input is compressed. */
    assert(applied.l8_coverage.applied==0x21 && !applied.l2_coverage.applied);
    dvbridge_renderer_set_cmv40(renderer,NULL);
    reference_read(gpu,output,0,0,8,8,original);
    av_dovi_get_ext(m,1)->level=0;
    assert(dvbridge_render_player_led(renderer,&policy,&source,m,bytes,1,NAN,output,NULL)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,8,pixels);
    assert(!memcmp(original,pixels,sizeof(original)));
    AVDOVIDmData *l8=av_dovi_get_ext(m,3);
    memset(l8->l8.saturation_vector_field,255,6);
    memset(l8->l8.hue_vector_field,0,6);
    memset(l8->dvbridge_original_bytes+13,255,6);
    memset(l8->dvbridge_original_bytes+19,0,6);
    assert(dvbridge_render_player_led(renderer,&policy,&source,m,bytes,1,NAN,output,NULL)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,8,pixels);
    assert(!memcmp(original,pixels,sizeof(original)));
    av_dovi_get_ext(m,2)->level=0;
    assert(dvbridge_render_player_led(renderer,&policy,&source,m,bytes,1,NAN,output,NULL)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,8,pixels);
    assert(fabsf(original[16]-pixels[16])>1e-4f);
    memcpy(original,pixels,sizeof(original));
    *l8=player_led_l8(2048,2048);
    assert(dvbridge_render_player_led(renderer,&policy,&source,m,bytes,1,NAN,output,NULL)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,8,pixels);
    assert(fabsf(original[16]-pixels[16])>1e-4f);
    source.planes[1].texture=neutral;
    assert(dvbridge_render_player_led(renderer,&policy,&source,m,bytes,1,NAN,output,NULL)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,8,pixels);
    assert(pixels[0]==0);
    const float neutral_mid = pixels[16];
    *l8=player_led_l8(0,4095);
    assert(dvbridge_render_player_led(renderer,&policy,&source,m,bytes,1,NAN,output,NULL)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,8,pixels);
    assert(pixels[0]==0 && pixels[16]>neutral_mid);
    dvbridge_renderer_destroy(renderer);
    pl_tex_destroy(gpu,&source.planes[0].texture);
    pl_tex_destroy(gpu,&colored);
    av_free(m);
}

static void fel_spatial(void)
{
    struct reference_gpu g=reference_gpu_create();pl_renderer renderer=pl_renderer_create(g.log,g.gl->gpu);
    size_t bytes;AVDOVIMetadata *m=task3_fixture(&bytes);
    AVDOVIRpuDataHeader *h=av_dovi_get_header(m);h->vdr_bit_depth=12;h->coef_log2_denom=23;h->disable_residual_flag=0;
    for(int c=0;c<3;c++){
        av_dovi_get_mapping(m)->curves[c].poly_coef[0][1]=1<<23;
        av_dovi_get_mapping(m)->nlq[c]=(AVDOVINLQParams){.nlq_offset=512,.vdr_in_max=131072,
            .linear_deadzone_slope=8192,.linear_deadzone_threshold=4096};
    }
    struct dvbridge_color mapped;assert(dvbridge_map_color(&mapped,m,bytes,true));
    struct pl_cb1_dovi_reference raw;assert(cb1_master_reference_map(&raw,m,bytes,true)==CB1_MASTER_READY);
    struct pl_frame frames[2]={{.num_planes=2,.crop={0,0,8,8},.repr=mapped.repr,.color=mapped.color},
        {.num_planes=2,.crop={0,0,4,4}}};
    const int uv[2][2]={{480,520},{540,500}};
    for(int f=0;f<2;f++){
        frames[f].repr.bits=(struct pl_bit_encoding){.sample_depth=16,.color_depth=10,.bit_shift=6};
        for(int p=0;p<2;p++){
            int size=(f?4:8)/(p?2:1),lanes=p?2:1;uint16_t codes[64];
            for(int y=0;y<size;y++)for(int x=0;x<size;x++)for(int lane=0;lane<lanes;lane++)
                codes[(y*size+x)*lanes+lane]=(f?(p?uv[y][x]:(x*113+y*97)%1024):512)<<6;
            pl_fmt fmt=pl_find_fmt(g.gl->gpu,PL_FMT_UNORM,lanes,16,16,PL_FMT_CAP_SAMPLEABLE);assert(fmt);
            frames[f].planes[p]=(struct pl_plane){.components=lanes,.component_mapping={p,2},.shift_x=p?-.5f:0,
                .texture=pl_tex_create(g.gl->gpu,pl_tex_params(.w=size,.h=size,.format=fmt,.sampleable=true,.initial_data=codes))};
            assert(frames[f].planes[p].texture);
        }
    }
    frames[0].enhancement_layer=&frames[1];
    pl_tex output=reference_texture(g.gl->gpu,8,8,NULL);struct pl_frame target=reference_frame(output,8,8);
    target.repr=pl_color_repr_rgb;target.color=mapped.color;
    struct pl_render_params params=pl_render_default_params;
    params.cb1_dovi_reference=&raw;params.cb1_dovi_transport=true;params.min_fbo_precision=32;
    params.disable_linear_scaling=true;params.peak_detect_params=NULL;params.dither_params=NULL;params.sigmoid_params=NULL;
    assert(cb1_master_reconstruct(renderer,&frames[0],m,bytes,1.0,0.5,output,NULL,NULL,NULL)==CB1_MASTER_INVALID);
    frames[0].enhancement_layer=NULL;
    assert(cb1_master_reconstruct(renderer,&frames[0],m,bytes,1.0,1.0,output,NULL,NULL,NULL)==CB1_MASTER_INVALID);
    frames[0].enhancement_layer=&frames[1];
    assert(cb1_master_reconstruct(renderer,&frames[0],m,bytes,1.0,1.0,output,NULL,NULL,NULL)==CB1_MASTER_UNSUPPORTED);
    h->el_spatial_resampling_filter_flag=1;
    /* Software and hardware imports initially carry the base-layer YCbCr repr. */
    struct pl_frame decoded=frames[0];
    decoded.repr.sys=PL_COLOR_SYSTEM_BT_2020_NC;
    decoded.repr.dovi=NULL;
    assert(cb1_master_reconstruct(renderer,&decoded,m,bytes,1.0,1.0,output,NULL,NULL,NULL)==CB1_MASTER_READY);
    /* Literal arrays from the independent Python oracle, contract 1. */
    const int ycodes[8][8]={
        {1984,1984,1984,1984,1984,1984,1984,1984},
        {1984,1984,1984,1984,1984,1984,1984,1984},
        {1984,1984,1984,1984,1984,1984,1984,1984},
        {1984,1984,1984,1984,1984,1984,1984,1984},
        {1984,1984,1984,1984,1984,1984,2036,2064},
        {1984,1984,1984,1984,1984,2048,2112,2112},
        {1984,1984,1984,1984,2000,2112,2112,2112},
        {1984,1984,1984,1984,2096,2112,2112,2112}};
    const int ccodes[8][4]={{1984,2000,2080,2096},{1984,2003,2077,2092},
        {1984,2013,2067,2078},{2008,2029,2051,2055},{2074,2051,2029,2025},
        {2112,2067,2013,2002},{2112,2077,2003,1988},{2112,2080,2000,1984}};
    float values[8*8*4];reference_read(g.gl->gpu,output,0,0,8,8,values);
    for(int y=0;y<8;y++)for(int x=0;x<8;x++)for(int c=0;c<3;c++){
        int expected=c?ccodes[y][x/2]:ycodes[y][x];
        int got=roundf(values[(y*8+x)*4+c]*4095);
        if(got!=expected)fprintf(stderr,"FEL %d,%d,%d: %d expected %d\n",x,y,c,got,expected);
        assert(got==expected);
    }
    /* The same spatial FEL pixels must reach grading, with no second NLQ. */
    player_led_fixture_color(m);
    *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={0,3078,1500}};
    m->num_ext_blocks=1;
    struct dvbridge_policy policy={.revision=1,.mode=DVBRIDGE_MODE_HDR10_EXPERT,
        .tv={1000,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
    struct dvbridge_renderer *offline=dvbridge_renderer_create(g.gl->gpu);assert(offline);
    assert(dvbridge_render_player_led(offline,&policy,&decoded,m,bytes,1,.5,output,NULL)==CB1_MASTER_INVALID);
    assert(dvbridge_render_player_led(offline,&policy,&decoded,m,bytes,1,1,output,NULL)==CB1_MASTER_READY);
    reference_read(g.gl->gpu,output,0,0,8,8,values);
    const int probes[2][2]={{0,0},{7,7}};
    for(int i=0;i<2;i++){
        int x=probes[i][0],y=probes[i][1];
        int chroma=ccodes[y][x/2]-2048;
        for(int c=0;c<3;c++)
            assert(fabsf(values[(y*8+x)*4+c]-player_led_reference_rgb(c,ycodes[y][x],chroma,chroma))<3e-4f);
    }
    /* A small PQ edit stays within 25% in linear light. */
    *av_dovi_get_ext(m,1)=player_led_l8(2080,2048);
    m->num_ext_blocks=2;
    float untrimmed=values[0];
    struct dvbridge_creative_plan applied;
    assert(dvbridge_render_player_led(offline,&policy,&decoded,m,bytes,1,1,output,&applied)==CB1_MASTER_READY);
    reference_read(g.gl->gpu,output,0,0,8,8,values);
    assert(values[0] > untrimmed && values[0] < 1.25f * untrimmed);
    assert(applied.l8_coverage.preserved&32);
    assert(!(applied.l8_coverage.applied&32));
    float reference[8*8*4];memcpy(reference,values,sizeof(reference));
    AVDOVIDmData *l8=av_dovi_get_ext(m,1);
    l8->l8.ms_weight=2048;
    l8->dvbridge_original_bytes[8]=8;
    assert(dvbridge_render_player_led(offline,&policy,&decoded,m,bytes,1,1,output,&applied)==CB1_MASTER_READY);
    reference_read(g.gl->gpu,output,0,0,8,8,values);
    assert(!memcmp(reference,values,sizeof(reference)) && !(applied.l8_coverage.applied&32));

    AVDOVIDmData *lower=av_dovi_get_ext(m,1),*upper=av_dovi_get_ext(m,2);
    *lower=(AVDOVIDmData){.level=2,.l2={.target_max_pq=2800,
        .trim_slope=2048,.trim_offset=2048,.trim_power=2048,.trim_chroma_weight=2048,
        .trim_saturation_gain=2048,.ms_weight=-1}};
    *upper=*lower;upper->l2.target_max_pq=3500;
    m->num_ext_blocks=3;
    assert(dvbridge_render_player_led(offline,&policy,&decoded,m,bytes,1,1,output,&applied)==CB1_MASTER_READY);
    assert(applied.l2_detail.state==DVBRIDGE_DETAIL_SENTINEL);
    reference_read(g.gl->gpu,output,0,0,8,8,reference);
    lower->l2.ms_weight=512;upper->l2.ms_weight=4095;
    assert(dvbridge_render_player_led(offline,&policy,&decoded,m,bytes,1,1,output,&applied)==CB1_MASTER_READY);
    assert(applied.l2_detail.state==DVBRIDGE_DETAIL_NUMERIC && !applied.l2_detail.executed);
    assert(applied.l2_detail.code>512 && applied.l2_detail.code<4095 && (applied.l2_coverage.preserved&32));
    reference_read(g.gl->gpu,output,0,0,8,8,values);
    assert(!memcmp(reference,values,sizeof(reference)));
    dvbridge_renderer_destroy(offline);
    /* Matching top-left grids retain Annex B reconstruction and their output phase. */
    frames[0].planes[1].shift_y=frames[1].planes[1].shift_y=-.5f;
    assert(pl_render_image(renderer,&frames[0],&target,&params));
    const int topcodes[8][4]={{1984,2000,2080,2096},{1984,2006,2074,2088},
        {1984,2020,2060,2068},{2041,2040,2040,2040},{2100,2060,2020,2012},
        {2112,2074,2006,1992},{2112,2080,2000,1984},{2112,2080,2000,1984}};
    reference_read(g.gl->gpu,output,0,0,8,8,values);
    for(int y=0;y<8;y++)for(int x=0;x<8;x++)for(int c=0;c<3;c++)
        assert(roundf(values[(y*8+x)*4+c]*4095)==(c?topcodes[y][x/2]:ycodes[y][x]));
    /* Compare the packed EL rows with a wider storage format carrying the same codes. */
    struct pl_cb1_dovi_reference packed_raw=raw;
    packed_raw.contract=2;
    params.cb1_dovi_reference=&packed_raw;
    for(int depth=8;depth<=10;depth+=2){
        packed_raw.el_depth=depth;
        for(int c=0;c<3;c++) packed_raw.nlq[c].offset=1<<(depth-1);
        for(int wide=0;wide<2;wide++){
            struct pl_frame el=frames[1];
            const int storage=depth==8 && !wide?8:16;
            const int shift=depth==10 && !wide?6:0;
            el.repr.bits=(struct pl_bit_encoding){storage,depth,shift};
            for(int p=0;p<2;p++){
                const int size=p?2:4,lanes=p?2:1;
                uint8_t samples8[16];
                uint16_t samples16[16];
                for(int i=0;i<size*size*lanes;i++){
                    unsigned code=(i*251+19)&((1u<<depth)-1);
                    samples8[i]=code;
                    samples16[i]=code<<shift;
                }
                pl_fmt fmt=pl_find_fmt(g.gl->gpu,PL_FMT_UNORM,lanes,storage,storage,
                    PL_FMT_CAP_SAMPLEABLE);assert(fmt);
                const void *samples=storage==8?(const void *)samples8:samples16;
                el.planes[p].texture=pl_tex_create(g.gl->gpu,pl_tex_params(.w=size,.h=size,
                    .format=fmt,.sampleable=true,.initial_data=samples));
                assert(el.planes[p].texture);
            }
            frames[0].enhancement_layer=&el;
            assert(pl_render_image(renderer,&frames[0],&target,&params));
            reference_read(g.gl->gpu,output,0,0,8,8,wide?values:reference);
            for(int p=0;p<2;p++) pl_tex_destroy(g.gl->gpu,&el.planes[p].texture);
        }
        assert(!memcmp(reference,values,sizeof(reference)));
    }
    frames[0].enhancement_layer=&frames[1];
    params.cb1_dovi_reference=&raw;
    for(int phases=1;phases<3;phases++){
        frames[0].planes[1].shift_y=(phases&1)?-.5f:0;
        frames[1].planes[1].shift_y=(phases&2)?-.5f:0;
        assert(!pl_render_image(renderer,&frames[0],&target,&params));
    }
    struct pl_frame same_size=frames[0];same_size.enhancement_layer=NULL;
    for(int p=0;p<2;p++){
        uint16_t neutral[64];for(int i=0;i<64;i++)neutral[i]=512<<6;
        struct pl_tex_params texture=frames[0].planes[p].texture->params;
        texture.initial_data=neutral;
        same_size.planes[p].texture=pl_tex_create(g.gl->gpu,&texture);assert(same_size.planes[p].texture);
    }
    frames[0].enhancement_layer=&same_size;
    frames[0].planes[1].shift_y=same_size.planes[1].shift_y=-.5f;
    assert(cb1_master_reconstruct(renderer,&frames[0],m,bytes,1.0,1.0,output,NULL,NULL,NULL)==CB1_MASTER_UNSUPPORTED);
    h->el_spatial_resampling_filter_flag=0;
    assert(cb1_master_reconstruct(renderer,&frames[0],m,bytes,1.0,1.0,output,NULL,NULL,NULL)==CB1_MASTER_READY);
    assert(pl_render_image(renderer,&frames[0],&target,&params));
    reference_read(g.gl->gpu,output,0,0,8,8,values);
    for(int i=0;i<8*8;i++)for(int c=0;c<3;c++){
        if(roundf(values[i*4+c]*4095)!=2048)fprintf(stderr,"same size %d,%d: %g\n",i,c,values[i*4+c]*4095);
        assert(roundf(values[i*4+c]*4095)==2048);
    }
    for(int phases=1;phases<3;phases++){
        frames[0].planes[1].shift_y=(phases&1)?-.5f:0;
        same_size.planes[1].shift_y=(phases&2)?-.5f:0;
        assert(!pl_render_image(renderer,&frames[0],&target,&params));
    }
    frames[0].enhancement_layer=NULL;
    frames[0].planes[1].shift_y=0;
    h->disable_residual_flag=1;
    h->bl_video_full_range_flag=1;
    AVDOVIColorMetadata *color=av_dovi_get_color(m);
    color->signal_color_space=2;
    color->signal_full_range_flag=1;
    color->signal_bit_depth=12;
    for(int c=1;c<3;c++)color->ycc_to_rgb_offset[c]=(AVRational){1,2};
    AVDOVIReshapingCurve *curve=&av_dovi_get_mapping(m)->curves[0];
    curve->poly_order[0]=2;
    curve->poly_coef[0][1]=0;
    curve->poly_coef[0][2]=1<<23;
    assert(cb1_master_reconstruct(renderer,&frames[0],m,bytes,1.0,NAN,output,NULL,NULL,NULL)==CB1_MASTER_READY);
    reference_read(g.gl->gpu,output,0,0,8,8,values);
    for(int i=0;i<8*8;i++)for(int c=0;c<3;c++)
        assert(roundf(values[i*4+c]*4095)==(c?2048:1024));
    player_led_pixels(g.gl->gpu,frames[0],output);
    for(int p=0;p<2;p++)pl_tex_destroy(g.gl->gpu,&same_size.planes[p].texture);
    for(int f=0;f<2;f++)for(int p=0;p<2;p++)pl_tex_destroy(g.gl->gpu,&frames[f].planes[p].texture);
    pl_tex_destroy(g.gl->gpu,&output);pl_renderer_destroy(&renderer);av_free(m);reference_gpu_destroy(&g);
}

static void spatial(void)
{
    spatial_case(16,6,false,false,false,false);
    spatial_case(16,6,false,true,false,true);
    spatial_case(8,0,false,true,false,true);
    spatial_case(16,0,false,true,false,false);
    spatial_case(8,0,false,true,false,false);
    spatial_case(16,6,true,true,false,true);
    spatial_case(8,0,true,true,false,true);
    spatial_case(16,6,true,true,1,false);
    spatial_case(16,6,true,true,2,false);
    spatial_case(16,6,false,true,true,false);
    spatial_case(16,6,false,true,2,false);
    fel_spatial();
}

static bool studio_peak_test;
static void transport(bool lifecycle,bool rows)
{
    struct reference_gpu g=reference_gpu_create();
    struct dvbridge_renderer *renderer=dvbridge_renderer_create(g.gl->gpu);assert(renderer);
    assert(!renderer->rgb && "Direct transport must not allocate composition backing");
    assert(dvbridge_renderer_supports_mode(renderer,DVBRIDGE_MODE_STANDARD));
    assert(dvbridge_renderer_supports_mode(renderer,DVBRIDGE_MODE_MASTER_REFERENCE));
    if(g.log){pl_renderer_destroy(&renderer->renderer);renderer->renderer=pl_renderer_create(g.log,g.gl->gpu);}
    size_t bytes;AVDOVIMetadata *m=task3_fixture(&bytes);
    AVDOVIRpuDataHeader *h=av_dovi_get_header(m);
    AVDOVIColorMetadata *color=av_dovi_get_color(m);
    h->vdr_bit_depth=color->signal_bit_depth=12;h->coef_log2_denom=23;
    color->signal_full_range_flag=1;
    for(int c=0;c<3;c++){
        av_dovi_get_mapping(m)->curves[c].poly_coef[0][1]=1<<23;
        color->ycc_to_rgb_offset[c]=(AVRational){1,c?2:16};
    }
    m->num_ext_blocks=1;av_dovi_get_ext(m,0)->level=1;
    av_dovi_get_ext(m,0)->l1.max_pq=3079;av_dovi_get_ext(m,0)->l1.avg_pq=1800;
    assert(cb1_master_reference_transport(m,bytes));
    struct pl_frame source={.num_planes=2,.crop={0,0,3840,2160},
        .repr={.bits={.sample_depth=16,.color_depth=10,.bit_shift=6}}};
    for(int p=0;p<2;p++){
        pl_fmt format=pl_find_fmt(g.gl->gpu,PL_FMT_UNORM,p?2:1,16,16,PL_FMT_CAP_SAMPLEABLE|PL_FMT_CAP_RENDERABLE);
        source.planes[p]=(struct pl_plane){.components=p?2:1,.component_mapping={p,2},.shift_x=p?-.5f:0};
        source.planes[p].texture=pl_tex_create(g.gl->gpu,pl_tex_params(.w=p?1920:3840,.h=p?1080:2160,
            .format=format,.sampleable=true,.renderable=true,.blit_dst=true));
        assert(source.planes[p].texture);
        pl_tex_clear(g.gl->gpu,source.planes[p].texture,(float[4]){32768.f/65535,32768.f/65535,0,1});
    }
    struct pl_frame enhancement={.num_planes=2,.crop={0,0,1920,1080},.repr=source.repr};
    if(!lifecycle){
        h->disable_residual_flag=0;
        h->el_spatial_resampling_filter_flag=1;
        for(int c=0;c<3;c++)av_dovi_get_mapping(m)->nlq[c]=(AVDOVINLQParams){.nlq_offset=512,
            .vdr_in_max=131072,.linear_deadzone_slope=8192,.linear_deadzone_threshold=4096};
        for(int p=0;p<2;p++){
            enhancement.planes[p]=source.planes[p];
            enhancement.planes[p].texture=pl_tex_create(g.gl->gpu,pl_tex_params(.w=p?960:1920,.h=p?540:1080,
                .format=source.planes[p].texture->params.format,.sampleable=true,.renderable=true,.blit_dst=true));
            assert(enhancement.planes[p].texture);
            pl_tex_clear(g.gl->gpu,enhancement.planes[p].texture,(float[4]){32768.f/65535,32768.f/65535,0,1});
        }
        source.enhancement_layer=&enhancement;
    }
    pl_fmt rgba=pl_find_fmt(g.gl->gpu,PL_FMT_UNORM,4,8,8,PL_FMT_CAP_RENDERABLE|PL_FMT_CAP_SAMPLEABLE);
    pl_tex output=pl_tex_create(g.gl->gpu,pl_tex_params(.w=3840,.h=2160,.format=rgba,.sampleable=true,.renderable=true));assert(output);
    struct dvbridge_geometry geometry={3840,2160,0,0,3840,2160};
    source.planes[1].shift_y=-.5f;
    if(!lifecycle)assert(dvbridge_render_master_reference(renderer,&source,m,bytes,1,1,geometry,output,false,NULL)==CB1_MASTER_UNSUPPORTED);
    source.planes[1].shift_y=0;
    if(!lifecycle){
        h->el_spatial_resampling_filter_flag=0;
        assert(dvbridge_render_master_reference(renderer,&source,m,bytes,1,1,geometry,output,false,NULL)==CB1_MASTER_UNSUPPORTED);
        h->el_spatial_resampling_filter_flag=1;
    }

    dvbridge_renderer_set_fel_filter(renderer,DVBRIDGE_FEL_BILINEAR);
    dvbridge_renderer_set_processing_optimizations(renderer,true);
    const struct dvbridge_identity studio_id={1,2,3};
    if(studio_peak_test)dvbridge_renderer_begin_studio_peak(renderer,&studio_id);
    assert(dvbridge_render_master_reference(renderer,&source,m,bytes,1,lifecycle?NAN:1,geometry,output,false,NULL)==CB1_MASTER_READY);
    if(studio_peak_test){
        glFinish();
        float peak=-1;
        assert(dvbridge_renderer_read_studio_peak(renderer,&studio_id,&peak));
        printf("raw Master peak: %.6f nits\n",peak);
        assert(peak>0 && peak<=10000);
        dvbridge_renderer_begin_studio_peak(renderer,NULL);
    }
    assert(!renderer->rgb && "Full-raster Master writes transport directly");
    const struct dvbridge_candidate *candidate=dvbridge_render_candidate(renderer);assert(candidate);
    unsigned count;const uint32_t *packets=dvbridge_packets(candidate,&count);assert(packets && count);
    GLuint fbo;glGenFramebuffers(1,&fbo);glBindFramebuffer(GL_FRAMEBUFFER,fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,pl_opengl_unwrap(g.gl->gpu,output,NULL,NULL,NULL),0);
    uint8_t *pixels=malloc((size_t)3840*2160*4);assert(pixels);
    glReadPixels(0,0,3840,2160,GL_RGBA,GL_UNSIGNED_BYTE,pixels);assert(glGetError()==GL_NO_ERROR);
    for(unsigned i=0;i<3840*2160;i++){
        unsigned c=2048,packet=i/3072;
        if(packet<count){unsigned bit=i%1024,word=packet*128+bit/8;c|=(packets[word]>>(7-bit%8))&1;}
        uint8_t expected[4]={c>>4,128,(c&15)<<4,255};
        if(memcmp(pixels+4*i,expected,4))fprintf(stderr,"carrier mismatch %u: %u %u %u\n",i,pixels[4*i],pixels[4*i+1],pixels[4*i+2]);
        assert(!memcmp(pixels+4*i,expected,4));
    }
    if(lifecycle){
        /* Switch the same 4K offscreen carrier to player-led, then restore
         * Master. Use a fresh renderer for player-led mapping as in its API. */
        uint8_t master[16*4];
        memcpy(master,pixels,sizeof(master));
        assert(dvbridge_render_commit(renderer));
        struct dvbridge_renderer *lldv=dvbridge_renderer_create(g.gl->gpu);assert(lldv);
        pl_tex linear=reference_texture(g.gl->gpu,3840,2160,NULL);
        struct dvbridge_policy policy=reference_policy();
        policy.tv.gamut=DVBRIDGE_GAMUT_BT2020;
        assert(dvbridge_render_player_led(lldv,&policy,&source,m,bytes,1,NAN,linear,NULL)==CB1_MASTER_READY);
        assert(dvbridge_pack_player_led_422(lldv,&policy,linear,output,12,false));
        assert(!dvbridge_render_candidate(lldv));
        glBindFramebuffer(GL_FRAMEBUFFER,fbo);
        glReadPixels(0,0,16,1,GL_RGBA,GL_UNSIGNED_BYTE,pixels);assert(glGetError()==GL_NO_ERROR);
        assert(memcmp(master,pixels,sizeof(master)));
        dvbridge_renderer_reset(renderer);
        assert(dvbridge_render_master_reference(renderer,&source,m,bytes,1,NAN,geometry,output,false,NULL)==CB1_MASTER_READY);
        glBindFramebuffer(GL_FRAMEBUFFER,fbo);
        glReadPixels(0,0,16,1,GL_RGBA,GL_UNSIGNED_BYTE,pixels);assert(glGetError()==GL_NO_ERROR);
        assert(!memcmp(master,pixels,sizeof(master)));
        pl_tex_destroy(g.gl->gpu,&linear);dvbridge_renderer_destroy(lldv);
    }
    free(pixels);glBindFramebuffer(GL_FRAMEBUFFER,0);glDeleteFramebuffers(1,&fbo);
    assert(dvbridge_render_commit(renderer));assert(!dvbridge_render_candidate(renderer));
    if(!lifecycle && !rows && !studio_peak_test){
        /* Middle period of a top-left P010 step and a curved crest. The
         * half-phase vector distinguishes the two kernels and rounding. */
        static const int input[]={256,256,256,256,256,768,768,768,768,768,512,725,782,688,406,262};
        static const int half[]={1024,1024,1024,1024,2048,3072,3072,3072,3072,2471,2325,3148,3056,2204,1222,1024};
        uint16_t uv[48][2];
        for(int i=0;i<48;i++){
            uv[i][0]=input[i%16]<<6;
            uv[i][1]=(1024-input[i%16])<<6;
        }
        source.planes[1].shift_y=enhancement.planes[1].shift_y=-.5f;
        glBindTexture(GL_TEXTURE_2D,pl_opengl_unwrap(g.gl->gpu,source.planes[1].texture,NULL,NULL,NULL));
        glTexSubImage2D(GL_TEXTURE_2D,0,240,496,1,48,GL_RG,GL_UNSIGNED_SHORT,uv);
        assert(glGetError()==GL_NO_ERROR);
        assert(dvbridge_render_master_reference(renderer,&source,m,bytes,2,2,geometry,output,false,NULL)==CB1_MASTER_READY);
        glGenFramebuffers(1,&fbo);glBindFramebuffer(GL_FRAMEBUFFER,fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,pl_opengl_unwrap(g.gl->gpu,output,NULL,NULL,NULL),0);
        uint8_t block[32][2][4];
        glReadPixels(480,1024,2,32,GL_RGBA,GL_UNSIGNED_BYTE,block);
        assert(glGetError()==GL_NO_ERROR);
        for(int i=0;i<32;i++)for(int c=0;c<2;c++){
            const uint8_t *px=block[i][c];
            int value=(i&1)?half[i/2]:4*input[i/2];
            assert(((px[0]<<4)|(px[2]>>4))==(c?4096-value:value));
            assert(((px[1]<<4)|(px[2]&15))==2048);
        }
        glBindFramebuffer(GL_FRAMEBUFFER,0);glDeleteFramebuffers(1,&fbo);
        assert(dvbridge_render_commit(renderer));
    }
    if(studio_peak_test){
        // A nonzero residual changes actual reconstructed light, not RPU L1.
        pl_tex_clear(g.gl->gpu,enhancement.planes[0].texture,(float[4]){40960.f/65535,0,0,1});
        const struct dvbridge_identity residual_id={1,3,3};
        dvbridge_renderer_begin_studio_peak(renderer,&residual_id);
        assert(dvbridge_render_master_reference(renderer,&source,m,bytes,2,2,geometry,output,false,NULL)==CB1_MASTER_READY);
        glFinish();
        float residual_peak=-1;
        assert(dvbridge_renderer_read_studio_peak(renderer,&residual_id,&residual_peak));
        printf("raw Master residual peak: %.6f nits\n",residual_peak);
        assert(residual_peak>40);
        dvbridge_renderer_begin_studio_peak(renderer,NULL);
        assert(dvbridge_render_commit(renderer));

        // P5 uses reconstructed IPT, not nominal mastering metadata; compact
        // and full Master share the native stage, including the flip variant.
        source.enhancement_layer=NULL;
        h->disable_residual_flag=1;h->bl_video_full_range_flag=1;
        color->signal_color_space=2;
        color->ycc_to_rgb_offset[0]=(AVRational){0,1};
        assert(dvbridge_dv_profile5_transport(m));
        float p5_peak=-1;
        for(unsigned compact=0;compact<2;compact++){
            const struct dvbridge_identity p5_id={1,4+compact,3};
            dvbridge_renderer_begin_studio_peak(renderer,&p5_id);
            enum cb1_master_status status=compact?
                dvbridge_render_reference_compact(renderer,&source,m,bytes,3+compact,NAN,geometry,output,true,NULL):
                dvbridge_render_master_reference(renderer,&source,m,bytes,3+compact,NAN,geometry,output,false,NULL);
            assert(status==CB1_MASTER_READY);
            glFinish();
            float measured=-1;
            assert(dvbridge_renderer_read_studio_peak(renderer,&p5_id,&measured) && measured>0);
            if(compact)assert(fabsf(measured-p5_peak)<.01f);
            else p5_peak=measured;
            dvbridge_renderer_begin_studio_peak(renderer,NULL);
            assert(dvbridge_render_commit(renderer));
        }
    }
    if(lifecycle){
        pl_fmt overlay_format=pl_find_fmt(g.gl->gpu,PL_FMT_FLOAT,4,32,32,PL_FMT_CAP_SAMPLEABLE|PL_FMT_CAP_RENDERABLE);
        pl_tex gui=pl_tex_create(g.gl->gpu,pl_tex_params(.w=3840,.h=2160,.format=overlay_format,
            .sampleable=true,.renderable=true,.blit_dst=true));assert(gui);
        pl_tex_clear(g.gl->gpu,gui,(float[4]){0,0,0,0});
        float tile[4*2*4];for(int i=0;i<8;i++)memcpy(tile+i*4,(float[4]){0,0,0,.5},4*sizeof(float));
        glBindTexture(GL_TEXTURE_2D,pl_opengl_unwrap(g.gl->gpu,gui,NULL,NULL,NULL));
        glTexSubImage2D(GL_TEXTURE_2D,0,100,2058,4,2,GL_RGBA,GL_FLOAT,tile);assert(glGetError()==GL_NO_ERROR);
        pl_tex decode=reference_texture(g.gl->gpu,1,1,(float[4]){0,0,0,1});
        pl_tex encode=reference_texture(g.gl->gpu,1,1,(float[4]){0,0,0,1});
        struct dvbridge_native_overlay overlay={.texture=gui,.degamma=decode,.pq=encode,.rect={100,100,104,102}};
        dvbridge_renderer_set_overlay_visible(renderer,true);
        for(int pq=0;pq<2;pq++){
            overlay.input_pq=pq;
            assert(dvbridge_render_master_reference(renderer,&source,m,bytes,1,NAN,geometry,output,false,&overlay)==CB1_MASTER_READY);
            glGenFramebuffers(1,&fbo);glBindFramebuffer(GL_FRAMEBUFFER,fbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,pl_opengl_unwrap(g.gl->gpu,output,NULL,NULL,NULL),0);
            uint8_t *frame=malloc((size_t)3840*2160*4);assert(frame);
            glReadPixels(0,0,3840,2160,GL_RGBA,GL_UNSIGNED_BYTE,frame);assert(glGetError()==GL_NO_ERROR);
            for(unsigned i=3840*4;i<3840*2160;i++){
                unsigned x=i%3840,y=i/3840;
                if(x>=100 && x<104 && y>=100 && y<102){
                    /* Black GUI maps to source offsets (1/16,1/2,1/2).
                     * Half-alpha over code 2048 rounds to 1152/2048/2048. */
                    unsigned yy=1152,cc=2048;
                    assert(frame[i*4]==cc>>4 && frame[i*4+1]==yy>>4 &&
                           frame[i*4+2]==((yy&15)|((cc&15)<<4)) && frame[i*4+3]==255);
                    continue;
                }
                assert(frame[i*4]==128 && frame[i*4+1]==128 && frame[i*4+2]==0 && frame[i*4+3]==255);
            }
            free(frame);glBindFramebuffer(GL_FRAMEBUFFER,0);glDeleteFramebuffers(1,&fbo);
            assert(dvbridge_render_commit(renderer));
        }
        pl_tex_destroy(g.gl->gpu,&gui);pl_tex_destroy(g.gl->gpu,&decode);pl_tex_destroy(g.gl->gpu,&encode);
        dvbridge_renderer_set_overlay_visible(renderer,false);
        m->num_ext_blocks=2;av_dovi_get_ext(m,1)->level=5;
        av_dovi_get_ext(m,1)->l5.top_offset=av_dovi_get_ext(m,1)->l5.bottom_offset=280;
        assert(dvbridge_render_master_reference(renderer,&source,m,bytes,1,NAN,geometry,output,false,NULL)==CB1_MASTER_READY);
        glGenFramebuffers(1,&fbo);glBindFramebuffer(GL_FRAMEBUFFER,fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,pl_opengl_unwrap(g.gl->gpu,output,NULL,NULL,NULL),0);
        uint8_t border[4];glReadPixels(2000,10,1,1,GL_RGBA,GL_UNSIGNED_BYTE,border);
        assert(glGetError()==GL_NO_ERROR && border[0]==128 && border[1]==16 && border[2]==0);
        glBindFramebuffer(GL_FRAMEBUFFER,0);glDeleteFramebuffers(1,&fbo);
        assert(dvbridge_render_commit(renderer));
        m->num_ext_blocks=1;
        /* Equal PTS with changed coefficients is a new picture, not a cache hit. */
        av_dovi_get_mapping(m)->curves[0].poly_coef[0][0]=1<<20;
        assert(dvbridge_render_master_reference(renderer,&source,m,bytes,1,NAN,geometry,output,false,NULL)==CB1_MASTER_READY);
        uint8_t changed[4];glGenFramebuffers(1,&fbo);glBindFramebuffer(GL_FRAMEBUFFER,fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,pl_opengl_unwrap(g.gl->gpu,output,NULL,NULL,NULL),0);
        glReadPixels(2000,1000,1,1,GL_RGBA,GL_UNSIGNED_BYTE,changed);
        assert(glGetError()==GL_NO_ERROR && changed[1]==160);
        glBindFramebuffer(GL_FRAMEBUFFER,0);glDeleteFramebuffers(1,&fbo);
        pl_tex_clear(g.gl->gpu,source.planes[0].texture,(float[4]){40960.f/65535,0,0,1});
        assert(dvbridge_render_master_reference(renderer,&source,m,bytes,1,NAN,geometry,output,false,NULL)==CB1_MASTER_READY);
        glGenFramebuffers(1,&fbo);glBindFramebuffer(GL_FRAMEBUFFER,fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,pl_opengl_unwrap(g.gl->gpu,output,NULL,NULL,NULL),0);
        glReadPixels(2000,1000,1,1,GL_RGBA,GL_UNSIGNED_BYTE,changed);
        assert(glGetError()==GL_NO_ERROR && changed[1]==192);
        glBindFramebuffer(GL_FRAMEBUFFER,0);glDeleteFramebuffers(1,&fbo);
        dvbridge_renderer_reset(renderer);
        assert(!dvbridge_render_candidate(renderer) && !dvbridge_render_commit(renderer));
        h->bl_bit_depth=16;
        assert(dvbridge_render_master_reference(renderer,&source,m,bytes,2,NAN,geometry,output,false,NULL)==CB1_MASTER_UNSUPPORTED);
        assert(!dvbridge_render_candidate(renderer) && !dvbridge_render_commit(renderer));
    }
    if(rows){
        dvbridge_renderer_reset(renderer);
        /* Compare row pruning against the same integer renderer without pruning. */
        assert(!lifecycle);
        struct dvbridge_renderer *control=dvbridge_renderer_create(g.gl->gpu);assert(control);
        struct pl_frame *frames[2]={&source,&enhancement};
        for(int f=0;f<2;f++)for(int p=0;p<2;p++){
            pl_tex texture=frames[f]->planes[p].texture;
            int w=texture->params.w,hh=texture->params.h,n=p?2:1;
            uint16_t *data=malloc((size_t)w*hh*n*sizeof(*data));assert(data);
            for(int y=0;y<hh;y++)for(int x=0;x<w;x++)for(int c=0;c<n;c++)
                /* BL enumerates every storage word, including ignored low bits. */
                data[((size_t)y*w+x)*n+c]=f?(384+(x*17+y*43+c*67)%256)<<6:(uint16_t)(x+(size_t)y*w+c*137);
            glBindTexture(GL_TEXTURE_2D,pl_opengl_unwrap(g.gl->gpu,texture,NULL,NULL,NULL));
            glTexSubImage2D(GL_TEXTURE_2D,0,0,0,w,hh,p?GL_RG:GL_RED,GL_UNSIGNED_SHORT,data);
            assert(glGetError()==GL_NO_ERROR);
            free(data);
            frames[f]->planes[p].shift_y=p?-.5f:0;
        }
        for(int c=1;c<3;c++){
            AVDOVIReshapingCurve *curve=&av_dovi_get_mapping(m)->curves[c];
            curve->mapping_idc[0]=AV_DOVI_MAPPING_MMR;curve->mmr_order[0]=3;
            curve->mmr_constant[0]=952886;
            const int64_t coefs[3][7]={{-138065,8549620,-3540104,1186039,-1277267,434303,417667},
                {631068,434312,2092876,-2269805,725073,-938044,825071},
                {-311742,-1512718,1760842,-1341841,845025,1787171,1351114}};
            memcpy(curve->mmr_coef[0],coefs,sizeof(coefs));
        }
        m->num_ext_blocks=2;av_dovi_get_ext(m,1)->level=5;
        pl_fmt gui_format=pl_find_fmt(g.gl->gpu,PL_FMT_FLOAT,4,32,32,PL_FMT_CAP_SAMPLEABLE|PL_FMT_CAP_RENDERABLE);
        pl_tex gui=pl_tex_create(g.gl->gpu,pl_tex_params(.w=3840,.h=2160,.format=gui_format,
            .sampleable=true,.renderable=true,.blit_dst=true));assert(gui);
        pl_tex_clear(g.gl->gpu,gui,(float[4]){0,0,0,0});
        float tile[4*16*4];for(int i=0;i<64;i++)memcpy(tile+4*i,(float[4]){0,0,0,.5},4*sizeof(float));
        glBindTexture(GL_TEXTURE_2D,pl_opengl_unwrap(g.gl->gpu,gui,NULL,NULL,NULL));
        glTexSubImage2D(GL_TEXTURE_2D,0,100,2160-285,4,16,GL_RGBA,GL_FLOAT,tile);
        assert(glGetError()==GL_NO_ERROR);
        pl_tex decode=reference_texture(g.gl->gpu,1,1,(float[4]){0,0,0,1});
        pl_tex encode=reference_texture(g.gl->gpu,1,1,(float[4]){0,0,0,1});
        struct dvbridge_native_overlay overlay={.texture=gui,.degamma=decode,.pq=encode,.rect={100,269,104,285}};
        size_t frame_bytes=(size_t)3840*2160*4;
        uint8_t *expected=malloc(frame_bytes),*actual=malloc(frame_bytes);assert(expected && actual);
        const int offsets[][2]={{277,281},{1,3},{279,276},{0,0},{275,279},{0,0},{7,11},{3,5},{0,0},{279,283},{3,9},{279,283}};
        for(unsigned test=0;test<sizeof(offsets)/sizeof(offsets[0]);test++)for(int flip=0;flip<2;flip++){
            geometry.y=test==9?1:0; /* An odd destination row must not exchange adjacent source phases. */
            source.crop.y1=geometry.source_height=geometry.height=test==9?2158:2160;
            if(test>=5){
                h->disable_residual_flag=test!=7;
                for(int c=0;c<3;c++){
                    AVDOVIReshapingCurve *curve=&av_dovi_get_mapping(m)->curves[c];
                    curve->pivots[0]=test==8?256:0;curve->pivots[1]=test==8?768:1023;
                    curve->mapping_idc[0]=AV_DOVI_MAPPING_POLYNOMIAL;
                    curve->poly_order[0]=1;curve->poly_coef[0][0]=0;
                    curve->poly_coef[0][1]=1<<23;curve->poly_coef[0][2]=0;
                }
                if(test==10)av_dovi_get_mapping(m)->curves[0].poly_coef[0][0]=1<<20;
                source.planes[1].shift_y=(test==6 || test==9)?0:-.5f;
            }
            av_dovi_get_ext(m,1)->l5.top_offset=offsets[test][0];
            av_dovi_get_ext(m,1)->l5.bottom_offset=offsets[test][1];
            uint32_t expected_packets[5*128];unsigned expected_count=0;
            for(int full=0;full<2;full++){
                full_reference_rows=full;
                expect_identity_fusion=paired_reference_contract && test>=5 && test!=7 && test!=10 && !geometry.y;
                observed_reference_passes=0;
                struct dvbridge_renderer *current=full?control:renderer;
                const bool with_gui=test==0 || test==9 || test==11;
                dvbridge_renderer_set_overlay_visible(current,with_gui);
                assert(dvbridge_render_master_reference(current,&source,m,bytes,2+test,2+test,
                    geometry,output,flip,with_gui?&overlay:NULL)==CB1_MASTER_READY);
                if(expect_identity_fusion && !full)
                    assert(observed_reference_passes==(g.gl->gpu->glsl.subgroup_size?1:3));
                const struct dvbridge_candidate *pending=dvbridge_render_candidate(current);assert(pending);
                unsigned n;const uint32_t *p=dvbridge_packets(pending,&n);assert(p && n && n<=5);
                if(!full){expected_count=n;memcpy(expected_packets,p,128*n*sizeof(*p));}
                else assert(n==expected_count && !memcmp(expected_packets,p,128*n*sizeof(*p)));
                glGenFramebuffers(1,&fbo);glBindFramebuffer(GL_FRAMEBUFFER,fbo);
                glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,
                    pl_opengl_unwrap(g.gl->gpu,output,NULL,NULL,NULL),0);
                glReadPixels(0,0,3840,2160,GL_RGBA,GL_UNSIGNED_BYTE,full?actual:expected);
                assert(glGetError()==GL_NO_ERROR);
                glBindFramebuffer(GL_FRAMEBUFFER,0);glDeleteFramebuffers(1,&fbo);
                assert(dvbridge_render_commit(current));
            }
            full_reference_rows=false;
            expect_identity_fusion=false;
            if(memcmp(expected,actual,frame_bytes)){
                fprintf(stderr,"L5 rows mismatch case %u flip %d\n",test,flip);
                unsigned shown=0;
                for(size_t i=0;i<frame_bytes && shown<8;i++)if(expected[i]!=actual[i]){
                    fprintf(stderr,"byte %zu x%zu y%zu channel%zu %u != %u\n",i,(i/4)%3840,i/(4*3840),i%4,expected[i],actual[i]);shown++;
                }
            }
            assert(!memcmp(expected,actual,frame_bytes));
        }
        struct dvbridge_renderer *lldv=dvbridge_renderer_create(g.gl->gpu);assert(lldv);
        pl_tex linear=reference_texture(g.gl->gpu,3840,2160,NULL);
        struct dvbridge_policy policy=reference_policy();
        policy.tv.gamut=DVBRIDGE_GAMUT_BT2020;
        av_dovi_get_ext(m,1)->l5.top_offset=277;
        av_dovi_get_ext(m,1)->l5.bottom_offset=281;
        h->disable_residual_flag=0;
        reference_rows[0]=reference_rows[1]=0;
        assert(dvbridge_render_player_led(lldv,&policy,&source,m,bytes,50,50,linear,NULL)==CB1_MASTER_READY);
        assert(reference_rows[0]==277 && reference_rows[1]==1879);
        pl_tex_destroy(g.gl->gpu,&linear);dvbridge_renderer_destroy(lldv);
        free(expected);free(actual);dvbridge_renderer_destroy(control);
        pl_tex_destroy(g.gl->gpu,&gui);pl_tex_destroy(g.gl->gpu,&decode);pl_tex_destroy(g.gl->gpu,&encode);
        puts("PASS 24 complete FEL/MMR/identity carriers: L5, flip, identity+GUI, both chroma phases, residual and pivot guards");
    }
    pl_gpu_finish(g.gl->gpu);
    assert(renderer->fel_filter==DVBRIDGE_FEL_BILINEAR && renderer->processing_optimizations);
    dvbridge_renderer_destroy(renderer);
    for(int p=0;p<2;p++)pl_tex_destroy(g.gl->gpu,&source.planes[p].texture);
    if(!lifecycle)for(int p=0;p<2;p++)pl_tex_destroy(g.gl->gpu,&enhancement.planes[p].texture);
    pl_tex_destroy(g.gl->gpu,&output);av_free(m);reference_gpu_destroy(&g);
}

static void resolutions(bool placement)
{
    struct reference_gpu g=reference_gpu_create();
    struct dvbridge_renderer *r=dvbridge_renderer_create(g.gl->gpu);assert(r);
    if(scaled_quad_proof && getenv("CB1_TEST_NO_FRAGMENT_QUAD"))r->fragment_quad=false;
    const bool fragment_quad=r->fragment_quad;
    if(scaled_quad_proof && !fragment_quad){
        puts("SKIP Master scaled-quad proof: fragment_quad=0, optimized_cases=0");
        dvbridge_renderer_destroy(r);reference_gpu_destroy(&g);exit(77);
    }
    unsigned proof_cases=0,optimized_cases=0,reduced_passes=0;
    if(g.log){pl_renderer_destroy(&r->renderer);r->renderer=pl_renderer_create(g.log,g.gl->gpu);}
    size_t bytes;AVDOVIMetadata *m=task3_fixture(&bytes);
    av_dovi_get_header(m)->vdr_bit_depth=12;av_dovi_get_header(m)->coef_log2_denom=23;
    av_dovi_get_color(m)->signal_bit_depth=12;
    av_dovi_get_color(m)->signal_full_range_flag=1;
    for(unsigned c=0;c<3;c++)av_dovi_get_color(m)->ycc_to_rgb_offset[c]=(AVRational){1,c?2:16};
    assert(cb1_master_reference_transport(m,bytes));
    for(unsigned c=0;c<3;c++)av_dovi_get_mapping(m)->curves[c].poly_coef[0][1]=1<<23;
    m->num_ext_blocks=1;*av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={.max_pq=3079,.avg_pq=1800}};
    const int sizes[][2]={{1920,1080},{3840,2020},{1920,800},{1280,720},{3840,2160},
        {1920,1080},{3840,2020},{1920,1080}};
    pl_tex output=pl_tex_create(g.gl->gpu,pl_tex_params(.w=3840,.h=2160,
        .format=pl_find_named_fmt(g.gl->gpu,"rgba8"),.renderable=true));assert(output);
    size_t frame_bytes=(size_t)3840*2160*4;
    uint8_t *upright=malloc(frame_bytes),*flipped=malloc(frame_bytes);
    uint8_t *control=scaled_quad_proof?malloc(frame_bytes):NULL;
    assert(upright && flipped && (!scaled_quad_proof || control));
    for(unsigned test=0;test<sizeof(sizes)/sizeof(sizes[0]);test++){
        m->num_ext_blocks=1;
        if(test==7){
            AVDOVIReshapingCurve *curve=&av_dovi_get_mapping(m)->curves[0];
            curve->poly_order[0]=2;curve->poly_coef[0][1]=0;curve->poly_coef[0][2]=1<<23;
        }
        int w=sizes[test][0],h=sizes[test][1],height=(int)((int64_t)h*3840/w);
        struct pl_frame source={.num_planes=2,.crop={0,0,w,h},
            .repr={.bits={.sample_depth=16,.color_depth=10,.bit_shift=6}}};
        for(unsigned p=0;p<2;p++){
            source.planes[p]=(struct pl_plane){.components=p?2:1,.component_mapping={p,2},.shift_x=p?-.5f:0,
                .texture=pl_tex_create(g.gl->gpu,pl_tex_params(.w=p?w/2:w,.h=p?h/2:h,
                    .format=pl_find_fmt(g.gl->gpu,PL_FMT_UNORM,p?2:1,16,16,PL_FMT_CAP_SAMPLEABLE),.sampleable=true,.blit_dst=true,.host_writable=true))};
            assert(source.planes[p].texture);pl_tex_clear(g.gl->gpu,source.planes[p].texture,(float[4]){32768.f/65535,32768.f/65535,0,1});
            if(!p){
                uint16_t *luma=malloc((size_t)w*h*sizeof(*luma));assert(luma);
                for(int y=0;y<h;y++)for(int x=0;x<w;x++)
                    luma[y*w+x]=(y<h/4?256:y>3*h/4?768:512)<<6;
                assert(pl_tex_upload(g.gl->gpu,pl_tex_transfer_params(.tex=source.planes[p].texture,.ptr=luma)));
                free(luma);
            }
            if(p){
                uint16_t *chroma=malloc((size_t)w*h);assert(chroma);
                for(int y=0;y<h/2;y++)for(int x=0;x<w/2;x++){
                    unsigned i=(y*(w/2)+x)*2;
                    chroma[i]=chroma[i+1]=(x%17<8?384:640)<<6;
                }
                assert(pl_tex_upload(g.gl->gpu,pl_tex_transfer_params(.tex=source.planes[p].texture,.ptr=chroma)));
                free(chroma);
            }
        }
        struct dvbridge_geometry geometry={w,h,0,(2160-height)/2,3840,height};
        if(test==4 || test==5)geometry=(struct dvbridge_geometry){w,h,960,540,1920,1080};
        struct dvbridge_native_overlay overlay={0};
        if(test==6){
            m->num_ext_blocks=2;*av_dovi_get_ext(m,1)=(AVDOVIDmData){.level=5,
                .l5={.top_offset=7,.bottom_offset=11}};
            pl_fmt fmt=pl_find_fmt(g.gl->gpu,PL_FMT_FLOAT,4,32,32,PL_FMT_CAP_SAMPLEABLE|PL_FMT_CAP_RENDERABLE);
            overlay.texture=pl_tex_create(g.gl->gpu,pl_tex_params(.w=3840,.h=2160,.format=fmt,
                .sampleable=true,.renderable=true,.blit_dst=true));assert(overlay.texture);
            pl_tex_clear(g.gl->gpu,overlay.texture,(float[4]){0,0,0,0});
            float tile[4*40*4];for(unsigned i=0;i<4*40;i++)memcpy(tile+i*4,(float[4]){.1,.1,.1,.5},4*sizeof(float));
            glBindTexture(GL_TEXTURE_2D,pl_opengl_unwrap(g.gl->gpu,overlay.texture,NULL,NULL,NULL));
            glTexSubImage2D(GL_TEXTURE_2D,0,100,2060,4,40,GL_RGBA,GL_FLOAT,tile);assert(glGetError()==GL_NO_ERROR);
            overlay.degamma=reference_texture(g.gl->gpu,1,1,(float[4]){0,0,0,1});
            overlay.pq=reference_texture(g.gl->gpu,1,1,(float[4]){0,0,0,1});
            memcpy(overlay.rect,(float[4]){100,60,104,100},sizeof(overlay.rect));overlay.input_pq=true;
        }
        for(unsigned flip=0;flip<2;flip++){
        unsigned baseline_passes=0,baseline_packets=0;uint32_t baseline_wire[640];
        void *metadata=scaled_quad_proof?av_memdup(m,bytes):NULL;
        if(scaled_quad_proof){
            assert(metadata);
            r->fragment_quad=false;dvbridge_renderer_reset(r);observed_reference_passes=0;actual_scaled_quad=false;
            assert(dvbridge_render_master_reference(r,&source,m,bytes,test*2,NAN,geometry,output,flip,test==6?&overlay:NULL)==CB1_MASTER_READY);
            assert(!actual_scaled_quad);
            baseline_passes=observed_reference_passes;
            const uint32_t *wire=dvbridge_packets(dvbridge_render_candidate(r),&baseline_packets);
            assert(wire && baseline_packets<=5);memcpy(baseline_wire,wire,baseline_packets*128*sizeof(*wire));
            unsigned fbo;pl_opengl_unwrap(g.gl->gpu,output,NULL,NULL,&fbo);glBindFramebuffer(GL_FRAMEBUFFER,fbo);
            glReadPixels(0,0,3840,2160,GL_RGBA,GL_UNSIGNED_BYTE,control);assert(glGetError()==GL_NO_ERROR);
            assert(dvbridge_render_commit(r));dvbridge_renderer_reset(r);
            assert(!memcmp(metadata,m,bytes));
            r->fragment_quad=fragment_quad;observed_reference_passes=0;actual_scaled_quad=false;
        }
        reference_intermediates=0;
        const struct dvbridge_identity studio_id={1,1+2*test+flip,4};
        if(studio_peak_test)dvbridge_renderer_begin_studio_peak(r,&studio_id);
        enum cb1_master_status status=dvbridge_render_master_reference(r,&source,m,bytes,test*2,NAN,geometry,output,flip,test==6?&overlay:NULL);
        if(status!=CB1_MASTER_READY)fprintf(stderr,"source %dx%d status %d\n",w,h,status);
        assert(status==CB1_MASTER_READY);
        if(studio_peak_test){
            glFinish();
            float measured=-1;
            assert(dvbridge_renderer_read_studio_peak(r,&studio_id,&measured) && measured>0);
            dvbridge_renderer_begin_studio_peak(r,NULL);
        }
        if(placement && w==geometry.width && h==geometry.height)assert(!reference_intermediates);
        unsigned margins[4];assert(dvbridge_active_area(dvbridge_render_candidate(r),margins));
        assert(margins[0]==geometry.x && margins[1]==3840-geometry.x-geometry.width &&
            margins[2]==geometry.y+(test==6?7:0) && margins[3]==2160-geometry.y-geometry.height+(test==6?11:0));
        unsigned fbo;pl_opengl_unwrap(g.gl->gpu,output,NULL,NULL,&fbo);glBindFramebuffer(GL_FRAMEBUFFER,fbo);
        uint8_t center[4];glReadPixels(2000,1080,1,1,GL_RGBA,GL_UNSIGNED_BYTE,center);
        unsigned center_y=test==7?64:128;
        if(center[1]!=center_y || (center[2]&15))fprintf(stderr,"center %dx%d RGBA %u %u %u %u\n",w,h,center[0],center[1],center[2],center[3]);
        assert(glGetError()==GL_NO_ERROR && center[1]==center_y && (center[2]&15)==0);
        uint8_t row[3840*4];glReadPixels(0,1080,3840,1,GL_RGBA,GL_UNSIGNED_BYTE,row);
        for(unsigned x=0;x<3840;x+=2){
            unsigned cb=(row[x*4]<<4)|(row[x*4+2]>>4);
            unsigned cr=(row[(x+1)*4]<<4)|(row[(x+1)*4+2]>>4);
            if(cb!=cr)fprintf(stderr,"scaled pair %dx%d x=%u Cb=%u Cr=%u\n",w,h,x,cb,cr);
            assert(cb==cr);
        }
        if(geometry.y){
            glReadPixels(2000,10,1,1,GL_RGBA,GL_UNSIGNED_BYTE,center);
            assert(glGetError()==GL_NO_ERROR && center[0]==128 && center[1]==16 && center[2]==0);
        }
        glReadPixels(0,0,3840,2160,GL_RGBA,GL_UNSIGNED_BYTE,flip?flipped:upright);
        assert(glGetError()==GL_NO_ERROR);
        if(scaled_quad_proof){
            assert(!memcmp(control,flip?flipped:upright,frame_bytes));
            assert(!memcmp(metadata,m,bytes));av_free(metadata);
            unsigned packets;const uint32_t *wire=dvbridge_packets(dvbridge_render_candidate(r),&packets);
            assert(packets==baseline_packets && !memcmp(wire,baseline_wire,packets*128*sizeof(*wire)));
            bool resized=w!=geometry.width || h!=geometry.height;
            unsigned expected_delta=resized?1:0;
            printf("Master scaled-quad case=%u flip=%u fragment_quad=%u actual_gate=%u baseline_passes=%u optimized_passes=%u expected_delta=%u\n",
                test,flip,(unsigned)fragment_quad,(unsigned)actual_scaled_quad,baseline_passes,observed_reference_passes,expected_delta);
            fflush(stdout);
            assert(actual_scaled_quad==resized);
            assert(observed_reference_passes+expected_delta==baseline_passes);
            proof_cases++;optimized_cases+=actual_scaled_quad;
            reduced_passes+=baseline_passes-observed_reference_passes;
        }
        if(test==6){
            uint8_t *pixels=flip?flipped:upright;
            assert(pixels[((size_t)(flip?2159-65:65)*3840+100)*4+1]!=16);
        }
        if(getenv("CB1_TEST_CARRIERS")){
            char path[4096];snprintf(path,sizeof(path),"%s/%u-%u.rgba",getenv("CB1_TEST_CARRIERS"),test,flip);
            FILE *out=fopen(path,"wb");assert(out);
            assert(fwrite(flip?flipped:upright,1,frame_bytes,out)==frame_bytes && !fclose(out));
        }
        if(flip)for(int y=0;y<2160;y++){
            if(memcmp(upright+(size_t)y*3840*4,flipped+(size_t)(2159-y)*3840*4,3840*4))
                fprintf(stderr,"Master orientation %dx%d row %d\n",w,h,y);
            assert(!memcmp(upright+(size_t)y*3840*4,flipped+(size_t)(2159-y)*3840*4,3840*4));
        }
        assert(dvbridge_render_commit(r));
        }
        for(unsigned p=0;p<2;p++)pl_tex_destroy(g.gl->gpu,&source.planes[p].texture);
        if(test==6){pl_tex_destroy(g.gl->gpu,&overlay.texture);pl_tex_destroy(g.gl->gpu,&overlay.degamma);pl_tex_destroy(g.gl->gpu,&overlay.pq);}
    }
    free(upright);free(flipped);free(control);
    dvbridge_renderer_destroy(r);pl_tex_destroy(g.gl->gpu,&output);av_free(m);reference_gpu_destroy(&g);
    if(scaled_quad_proof){
        assert(optimized_cases>0 && reduced_passes==optimized_cases);
        printf("PASS Master scaled-quad: fragment_quad=1 cases=%u optimized_cases=%u removed_passes=%u; forced-off pixels/packets identical\n",
            proof_cases,optimized_cases,reduced_passes);
    }
    puts("PASS Master 1080p, 720p and cropped sources");
}

struct zoom_fit {
    pl_dispatch dp;
    pl_tex texture;
    unsigned calls;
};

/* Control path: materialize the same fractional crop in a separate FP32 pass. */
static bool fit_zoom(void *priv,const struct pl_frame *image,const struct pl_frame *target,
                     struct pl_frame *out,enum dvbridge_spatial_domain domain)
{
    struct zoom_fit *f=priv;
    assert(domain==DVBRIDGE_SPATIAL_DOVI_CARRIER && !image->planes[0].flipped);
    assert(image->planes[0].texture->params.format->component_depth[0]==32);
    ++f->calls;
    *out=*image;
    out->crop=target->crop;
    out->planes[0].texture=f->texture;
    pl_shader sh=pl_dispatch_begin(f->dp);
    assert(sample_native_zoom(sh,image->planes[0].texture,image->crop,false));
    return pl_dispatch_finish(f->dp,pl_dispatch_params(.shader=&sh,.target=f->texture));
}

/* This oracle neither calls the zoom shader nor assumes a filter precision.
 * Compare high-frequency pairs at the original 12-bit code resolution. */
static void check_zoom_codes(pl_gpu gpu,pl_tex native,const float crop[4],const uint8_t *rgba)
{
    float (*rows)[3840][4]=malloc(2*sizeof(*rows));assert(rows);
    unsigned maximum=0,contrast=0;
    const int lines[]={77,199,540,1079,1080,1619,1931,2090};
    for(size_t line=0;line<sizeof(lines)/sizeof(*lines);line++){
        int y=lines[line];
        double v=crop[1]+(y+.5)*((double)crop[3]-crop[1])/2160-.5;
        int j=floor(v);double fy=v-j;
        reference_read(gpu,native,0,j,3840,2,(float *)rows);
        const uint8_t *p=rgba+y*3840*4;
        for(int x=0;x<3840;x+=2,p+=8){
            double pair[2][3];
            for(int n=0;n<2;n++){
                double u=crop[0]+(x+n+.5)*((double)crop[2]-crop[0])/3840-.5;
                int i=floor(u);double fx=u-i;
                for(int c=0;c<3;c++)
                    pair[n][c]=4095*((1-fy)*((1-fx)*rows[0][i][c]+fx*rows[0][i+1][c])+
                                        fy*((1-fx)*rows[1][i][c]+fx*rows[1][i+1][c]));
            }
            int values[]={(p[1]<<4)|(p[2]&15),(p[5]<<4)|(p[6]&15),
                          (p[0]<<4)|(p[2]>>4),(p[4]<<4)|(p[6]>>4)};
            double codes[]={pair[0][0],pair[1][0],(pair[0][1]+pair[1][1])*.5,
                            (pair[0][2]+pair[1][2])*.5};
            for(unsigned k=0;k<4;k++)
                maximum=fmax(maximum,labs(values[k]-lround(codes[k])));
            contrast=fmax(contrast,abs(values[0]-values[1]));
        }
    }
    fprintf(stderr,"Zoom CPU max error=%u, peak pair contrast=%u\n",maximum,contrast);
    assert(maximum<=1 && contrast>1000);
    free(rows);
}

static void native_zoom(int profile)
{
    struct reference_gpu g=reference_gpu_create();
    pl_gpu gpu=g.gl->gpu;
    struct dvbridge_renderer *r=dvbridge_renderer_create(gpu);assert(r);
    if(!r->fragment_quad || gpu->glsl.version<(gpu->glsl.gles?320:400)){
        puts("SKIP native zoom proof requires fragment quads and precise interpolation");
        dvbridge_renderer_destroy(r);reference_gpu_destroy(&g);exit(77);
    }
    struct zoom_fit f={.dp=pl_dispatch_create(g.log,gpu),.texture=reference_texture(gpu,3840,2160,NULL)};
    dvbridge_renderer_set_spatial_fit(r,fit_zoom,&f);
    size_t bytes;AVDOVIMetadata *m=task3_fixture(&bytes);
    AVDOVIRpuDataHeader *h=av_dovi_get_header(m);
    AVDOVIColorMetadata *c=av_dovi_get_color(m);
    h->vdr_bit_depth=c->signal_bit_depth=12;h->coef_log2_denom=23;c->signal_full_range_flag=1;
    h->disable_residual_flag=0;h->el_spatial_resampling_filter_flag=1;
    for(int i=0;i<9;i++){
        c->ycc_to_rgb_matrix[i]=(AVRational){dvbridge_output_ycc[i],8192};
        c->rgb_to_lms_matrix[i]=(AVRational){dvbridge_output_lms[i],16384};
    }
    for(int i=0;i<3;i++){
        c->ycc_to_rgb_offset[i]=(AVRational){1,i?2:16};
        av_dovi_get_mapping(m)->curves[i].poly_coef[0][1]=1<<23;
        av_dovi_get_mapping(m)->nlq[i]=(AVDOVINLQParams){.nlq_offset=512,.vdr_in_max=131072,
            .linear_deadzone_slope=8192,.linear_deadzone_threshold=4096};
    }
    m->num_ext_blocks=2;
    *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={.max_pq=3079,.avg_pq=1800}};
    *av_dovi_get_ext(m,1)=(AVDOVIDmData){.level=5,.l5={.top_offset=17,.bottom_offset=21}};
    struct pl_frame frames[2]={0};
    for(int layer=0;layer<2;layer++){
        int w=3840>>layer,hgt=2160>>layer;
        frames[layer]=(struct pl_frame){.num_planes=2,.crop={0,0,w,hgt},
            .repr={.bits={.sample_depth=16,.color_depth=10,.bit_shift=6}}};
        for(int p=0;p<2;p++){
            int width=w>>p,height=hgt>>p,lanes=p+1;
            uint16_t *data=malloc((size_t)width*height*lanes*2);assert(data);
            for(int y=0;y<height;y++)for(int x=0;x<width;x++)for(int n=0;n<lanes;n++){
                int code=layer?480+(x*13+y*7+n)%65:p?448+((x+y+n)%2)*128:
                    128+(x*197+y*137)%768;
                data[(y*width+x)*lanes+n]=code<<6;
            }
            pl_fmt fmt=pl_find_fmt(gpu,PL_FMT_UNORM,lanes,16,16,PL_FMT_CAP_SAMPLEABLE);
            frames[layer].planes[p]=(struct pl_plane){.components=lanes,.component_mapping={p,2},
                .shift_x=p?-.5f:0,.texture=pl_tex_create(gpu,pl_tex_params(.w=width,.h=height,
                    .format=fmt,.sampleable=true,.initial_data=data))};
            assert(frames[layer].planes[p].texture);free(data);
        }
    }
    if(profile==7)frames[0].enhancement_layer=&frames[1];
    else{
        h->disable_residual_flag=1;h->el_spatial_resampling_filter_flag=0;
        if(profile==5){
            h->bl_video_full_range_flag=1;
            c->signal_color_space=2;c->ycc_to_rgb_offset[0]=(AVRational){0,1};
            assert(dvbridge_dv_profile5_transport(m));
        }
    }
    pl_tex output=pl_tex_create(gpu,pl_tex_params(.w=3840,.h=2160,
        .format=pl_find_named_fmt(gpu,"rgba8"),.renderable=true));assert(output);
    GLuint fbo;glGenFramebuffers(1,&fbo);
    const size_t size=3840*2160*4;
    uint8_t *control=malloc(size),*actual=malloc(size);assert(control && actual);
    /* Cross an odd active-area boundary with a translucent subtitle. */
    struct dvbridge_native_overlay subtitle={
        .texture=reference_texture(gpu,3840,2160,NULL),.input_pq=true,.rect={100,2,104,42},
        .degamma=reference_texture(gpu,1,1,(float[4]){0,0,0,1}),
        .pq=reference_texture(gpu,1,1,(float[4]){0,0,0,1})};
    glBindTexture(GL_TEXTURE_2D,pl_opengl_unwrap(gpu,subtitle.texture,NULL,NULL,NULL));
    float tile[4*40][4];
    for(int k=0;k<4*40;k++)memcpy(tile[k],(float[4]){.1f,.1f,.1f,.5f},sizeof(tile[k]));
    glTexSubImage2D(GL_TEXTURE_2D,0,100,2160-42,4,40,GL_RGBA,GL_FLOAT,tile);
    assert(glGetError()==GL_NO_ERROR);
    const float crops[][4]={{497.77777f,280,3342.2222f,1880},{18.81f,10.89f,3821.19f,2149.11f},
                            {18.81f,3.75f,3821.19f,2141.97f},{53.2f,8.5f,3766.8f,2104.0f}};
    uint8_t *upright=malloc(size);assert(upright);
    for(unsigned i=0;i<sizeof(crops)/sizeof(*crops);i++)
    for(unsigned route=0;route<3;route++)for(unsigned flip=0;flip<2;flip++){
        const bool compact=route==2,ipt=route==1;
        if(ipt && profile==5)continue;
        struct dvbridge_geometry geo={3840,2160,0,0,3840,2160,3840,2160};
        memcpy(geo.crop,crops[i],sizeof(geo.crop));assert(dvbridge_geometry_native_zoom(geo));
        for(int layer=0;layer<2;layer++)frames[layer].planes[1].shift_y=i?-.5f:0;
        float peaks[2]={0};
        for(int fast=0;fast<2;fast++){
            dvbridge_renderer_reset(r);f.calls=0;
            const struct dvbridge_identity id={1,1+2*flip+fast,4};
            if(i==3)dvbridge_renderer_begin_studio_peak(r,&id);
            geo.linear_zoom=fast;
            const struct cb1_master_el_source el={.filter=PL_CB1_DOVI_EL_BILINEAR};
            dvbridge_renderer_set_reference_el_source(r,&el);
            enum cb1_master_status status=(compact?dvbridge_render_reference_compact:
                ipt?dvbridge_render_master_reference_ipt:dvbridge_render_master_reference)
                (r,frames,m,bytes,1,profile==7?1:NAN,geo,output,flip,i==2?&subtitle:NULL);
            assert(status==CB1_MASTER_READY);
            assert(f.calls==(fast?0u:1u));
            if(i==3){
                glFinish();
                assert(dvbridge_renderer_read_studio_peak(r,&id,&peaks[fast]) && peaks[fast]>0);
                dvbridge_renderer_begin_studio_peak(r,NULL);
            }
            glBindFramebuffer(GL_FRAMEBUFFER,fbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,
                pl_opengl_unwrap(gpu,output,NULL,NULL,NULL),0);
            glReadPixels(0,0,3840,2160,GL_RGBA,GL_UNSIGNED_BYTE,fast?actual:control);
            assert(glGetError()==GL_NO_ERROR);
            glBindFramebuffer(GL_FRAMEBUFFER,0);
            if(!fast && !ipt && !flip && profile!=5)check_zoom_codes(gpu,r->native_picture,geo.crop,control);
        }
        unsigned ydiff=0,cdiff=0,worst=0,bits=0;
        for(size_t j=0;j<size;j+=4){
            unsigned y=(actual[j+1]<<4)|(actual[j+2]&15);
            unsigned ref=(control[j+1]<<4)|(control[j+2]&15);
            unsigned ch=(actual[j]<<4)|(actual[j+2]>>4);
            unsigned rc=(control[j]<<4)|(control[j+2]>>4);
            ydiff+=y!=ref;cdiff+=ch!=rc;bits|=1u<<(y&15);
            worst=fmax(worst,fmax(abs((int)y-(int)ref),abs((int)ch-(int)rc)));
        }
        fprintf(stderr,"Zoom P%d crop=%u route=%u flip=%u Y=%u C=%u max=%u LSB=%04x\n",profile,i,route,flip,ydiff,cdiff,worst,bits);
        assert(bits==65535 && !memcmp(actual,control,size) && peaks[0]==peaks[1]);
        if(!flip)memcpy(upright,actual,size);
        else for(int y=0;y<2160;y++)
            assert(!memcmp(upright+4*3840*y,actual+4*3840*(2159-y),4*3840));
    }
    pl_tex_destroy(gpu,&subtitle.texture);pl_tex_destroy(gpu,&subtitle.degamma);
    pl_tex_destroy(gpu,&subtitle.pq);
    free(upright);free(control);free(actual);glDeleteFramebuffers(1,&fbo);
    for(int i=0;i<2;i++)for(int p=0;p<2;p++)pl_tex_destroy(gpu,&frames[i].planes[p].texture);
    pl_tex_destroy(gpu,&output);pl_tex_destroy(gpu,&f.texture);pl_dispatch_destroy(&f.dp);
    av_free(m);dvbridge_renderer_destroy(r);reference_gpu_destroy(&g);
}

static void subtitle_metadata(void)
{
    size_t bytes;
    AVDOVIMetadata *m=task3_fixture(&bytes);
    assert(m);
    av_dovi_get_color(m)->scene_refresh_flag=0;
    m->num_ext_blocks=2;
    AVDOVIDmData *l1=av_dovi_get_ext(m,0);
    l1->level=1;
    l1->l1=(AVDOVIDmLevel1){.min_pq=0,.max_pq=3079,.avg_pq=1200};
    AVDOVIDmData *l5=av_dovi_get_ext(m,1);
    l5->level=5;
    l5->l5=(AVDOVIDmLevel5){.top_offset=280,.bottom_offset=280};
    struct dvbridge_renderer renderer={.context=dvbridge_create()};
    assert(renderer.context);
    struct dvbridge_geometry geometry={3840,2160,0,0,3840,2160};
    struct dvbridge_candidate *first=dvbridge_prepare_output(renderer.context,m,bytes,1.,geometry,false,false);
    assert(first && dvbridge_commit(renderer.context,first));
    dvbridge_candidate_destroy(first);
    struct dvbridge_candidate *plain=dvbridge_prepare_output(renderer.context,m,bytes,1.04,geometry,false,false);
    assert(plain);

    dvbridge_renderer_set_overlay_visibility(&renderer,true,false);
    assert(renderer.overlay_visible);
    struct dvbridge_candidate *subtitle=dvbridge_prepare_output(renderer.context,m,bytes,1.04,geometry,false,false);
    assert(subtitle);
    unsigned plain_count,subtitle_count;
    const uint32_t *plain_wire=dvbridge_packets(plain,&plain_count);
    const uint32_t *subtitle_wire=dvbridge_packets(subtitle,&subtitle_count);
    assert(plain_count==subtitle_count && !memcmp(plain_wire,subtitle_wire,plain_count*128*sizeof(*plain_wire)));

    dvbridge_renderer_set_overlay_visible(&renderer,true);
    struct dvbridge_candidate *menu=dvbridge_prepare_output(renderer.context,m,bytes,1.04,geometry,false,false);
    assert(menu);
    unsigned menu_count;
    const uint32_t *menu_wire=dvbridge_packets(menu,&menu_count);
    assert(plain_count!=menu_count || memcmp(plain_wire,menu_wire,plain_count*128*sizeof(*plain_wire)));

    dvbridge_candidate_destroy(menu);
    dvbridge_candidate_destroy(subtitle);
    dvbridge_candidate_destroy(plain);
    dvbridge_destroy(renderer.context);
    av_free(m);
}

int main(int argc,char **argv)
{
    assert(argc>=3 && !strcmp(argv[1],"--case"));
    if(!strcmp(argv[2],"current")){current_stages();return 0;}
    if(!strcmp(argv[2],"capabilities")){raw_contract();return 0;}
    if(!strcmp(argv[2],"reconstruction")){arithmetic();return 0;}
    if(!strcmp(argv[2],"spatial")){spatial();return 0;}
    if(!strcmp(argv[2],"studio-peak")){studio_peak_test=true;transport(false,false);return 0;}
    if(!strcmp(argv[2],"studio-peak-scaled")){studio_peak_test=true;resolutions(false);return 0;}
    if(!strcmp(argv[2],"transport")){transport(false,false);return 0;}
    if(!strcmp(argv[2],"lifecycle")){transport(true,false);return 0;}
    if(!strcmp(argv[2],"rows")){transport(false,true);return 0;}
    if(!strcmp(argv[2],"paired")){paired_reference_contract=true;transport(false,true);return 0;}
    if(!strcmp(argv[2],"paired-quad")){expect_identity_quad=true;paired_reference_contract=true;transport(false,true);return 0;}
    if(!strcmp(argv[2],"resolutions")){resolutions(false);return 0;}
    if(!strcmp(argv[2],"scaled-quad")){scaled_quad_proof=true;resolutions(false);return 0;}
    if(!strcmp(argv[2],"subtitle-metadata")){subtitle_metadata();return 0;}
    if(!strcmp(argv[2],"native-zoom")){native_zoom(7);native_zoom(8);native_zoom(5);return 0;}
    if(!strcmp(argv[2],"placement")){resolutions(true);return 0;}
    assert(!"Master Reference GPU route missing");
    return 1;
}
