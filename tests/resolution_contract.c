/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "reference_test.h"
#include <libplacebo/dispatch.h>

static bool tracing, reconstructed_source_domain;
static bool scalar_control;
static unsigned reconstruction_width, reconstruction_height;
static unsigned final_draws;
static unsigned rgb_materializations;
static unsigned scratch_allocations, native_clears;
static unsigned native_width, native_height;
static unsigned scaler_passes;
static void count_scaler_pass(void *priv,const struct pl_render_info *info)
{ (void)priv;(void)info;scaler_passes++; }
static int final_precision;
static float final_antiringing;

static bool trace_render(pl_renderer renderer, const struct pl_frame *image,
    const struct pl_frame *target, const struct pl_render_params *params)
{
    if(tracing){
        if(image->repr.dovi){
            reconstruction_width=lroundf(target->crop.x1-target->crop.x0);
            reconstruction_height=lroundf(target->crop.y1-target->crop.y0);
            reconstructed_source_domain=params->cb1_dovi_transport;
        }
        if(target->planes[0].texture->params.w==3840 &&
           (image->crop.x1-image->crop.x0)!=3840){
            final_draws++;
            rgb_materializations+=target->planes[0].texture->params.format->type==PL_FMT_FLOAT;
            final_precision=params->min_fbo_precision;
            final_antiringing=params->antiringing_strength;
        }
    }
    struct pl_render_params measured=*params;
    if(scalar_control)measured.cb1_quad_scaler=false;
    if(tracing && target->planes[0].texture->params.w==3840 &&
       target->planes[0].texture->params.format->type==PL_FMT_UNORM &&
       image->planes[0].texture->params.w!=3840){
        measured.info_callback=count_scaler_pass;scaler_passes=0;
    }
    bool ok=pl_render_image(renderer,image,target,&measured);
    if(tracing && !ok){
        struct pl_render_errors errors=pl_renderer_get_errors(renderer);
        fprintf(stderr,"Render failed: dst %.0fx%.0f linear=%u errors=%u disabled=%d\n",
            target->crop.x1-target->crop.x0,target->crop.y1-target->crop.y0,
            params->cb1_dovi_linear,errors.errors,errors.num_disabled_hooks);
    }
    return ok;
}
static void GL_APIENTRY trace_buffer_data(GLenum target,GLsizeiptr size,const void *data,GLenum usage)
{
    if(tracing && target==GL_SHADER_STORAGE_BUFFER)scratch_allocations++;
    glBufferData(target,size,data,usage);
}
static void trace_clear(pl_gpu gpu,pl_tex texture,const float color[4])
{
    if(tracing && texture->params.w==(int)native_width && texture->params.h==(int)native_height)
        native_clears++;
    pl_tex_clear(gpu,texture,color);
}
#define glBufferData trace_buffer_data
#define pl_tex_clear trace_clear
#define pl_render_image trace_render
#include "../src/dvbridge_render.c"
#undef pl_render_image
#undef pl_tex_clear
#undef glBufferData
#include <time.h>

static void finish(struct dvbridge_renderer *r)
{
    for(unsigned i=0;i<10000;i++){
        enum dvbridge_dv_policy_status status=dvbridge_render_dv_policy_poll(r);
        if(status==DVBRIDGE_DV_READY)return;
        assert(status==DVBRIDGE_DV_PENDING || status==DVBRIDGE_DV_BUSY);
        nanosleep(&(struct timespec){.tv_nsec=1000000},NULL);
    }
    assert(!"Completion timed out");
}

static GLenum GL_APIENTRY withheld_fence(GLsync fence,GLbitfield flags,GLuint64 timeout)
{ (void)fence;(void)flags;(void)timeout;return GL_TIMEOUT_EXPIRED; }

static void cancel_composition(struct dvbridge_renderer *r)
{
    assert(r->dv.fence && "Final source-size composition must retain a retirement fence");
    PFNGLCLIENTWAITSYNCPROC wait=r->dv.wait_sync;
    r->dv.wait_sync=withheld_fence;
    dvbridge_render_dv_policy_cancel(r);
    assert(dvbridge_render_dv_policy_poll(r)==DVBRIDGE_DV_BUSY);
    r->dv.wait_sync=wait;
    for(unsigned i=0;i<10000;i++){
        enum dvbridge_dv_policy_status status=dvbridge_render_dv_policy_poll(r);
        if(status==DVBRIDGE_DV_IDLE)return;
        assert(status==DVBRIDGE_DV_BUSY);
        nanosleep(&(struct timespec){.tv_nsec=1000000},NULL);
    }
    assert(!"Composition retirement timed out");
}

static void check_ceiling(struct dvbridge_renderer *r)
{
    if(!getenv("CB1_TEST_CEILING"))return;
    const struct dvbridge_dv_policy_output *out=dvbridge_render_dv_policy_output(r);assert(out);
    assert(r->dv.enhanced_plan.status==CB1_DVE_READY);
    size_t count=3840u*2160u;
    float *picture=malloc(count*4*sizeof(*picture));assert(picture);
    pl_tex rgb=dvbridge_render_dv_policy_rgb(r);assert(rgb);
    reference_read(r->gpu,rgb,0,0,3840,2160,picture);
    float maximum=0,minimum=1,ceiling=dv_ideal_pq(r->dv.enhanced_plan.envelope);
    for(size_t p=0;p<count;p++)for(unsigned c=0;c<3;c++){
        float value=picture[4*p+c];assert(isfinite(value));
        maximum=fmaxf(maximum,value);minimum=fminf(minimum,value);
    }
    fprintf(stderr,"Final PQ bounds %.9g..%.9g, ceiling %.9g\n",minimum,maximum,ceiling);
    assert(minimum>=0 && maximum<=ceiling+2e-6);
    free(picture);
}

static pl_tex request_rgb(struct dvbridge_renderer *r)
{
    const struct dvbridge_dv_policy_output *out=dvbridge_render_dv_policy_output(r);assert(out);
    void *metadata=av_memdup(out->output_metadata,out->bytes);assert(metadata);
    unsigned before=final_draws;
    assert(out->intermediate);
    bool native=out->intermediate->params.w!=3840 || out->intermediate->params.h!=2160;
    pl_tex rgb=dvbridge_render_dv_policy_rgb(r);assert(rgb);
    assert(rgb->params.w==3840 && rgb->params.h==2160);
    assert(final_draws==before+native);
    assert(dvbridge_render_dv_policy_rgb(r)==rgb && final_draws==before+native);
    assert(!memcmp(metadata,out->output_metadata,out->bytes));
    av_free(metadata);return rgb;
}

static unsigned char *read_transport(unsigned fbo)
{
    unsigned char *pixels=malloc(3840u*2160u*4);assert(pixels);
    glBindFramebuffer(GL_FRAMEBUFFER,fbo);
    glReadPixels(0,0,3840,2160,GL_RGBA,GL_UNSIGNED_BYTE,pixels);
    assert(glGetError()==GL_NO_ERROR);
    return pixels;
}

static void compare_transport(const unsigned char *first,unsigned fbo,const char *path)
{
    const size_t bytes=3840u*2160u*4;
    unsigned char *second=read_transport(fbo);
    size_t differences=0;unsigned maximum=0;
    for(size_t i=0;i<bytes;i++){
        unsigned delta=abs((int)first[i]-(int)second[i]);
        differences+=delta!=0;maximum=maximum>delta?maximum:delta;
    }
    fprintf(stderr,"%s: %zu differing bytes, max %u\n",path,differences,maximum);
    assert(!differences);
    free(second);
}

static void compare_lazy_transport(struct dvbridge_renderer *r,pl_tex target,unsigned fbo,bool flip)
{
    unsigned char *direct=read_transport(fbo);
    request_rgb(r);
    assert(dvbridge_render_dv_policy_resolve(r,target,fbo,flip));
    compare_transport(direct,fbo,"Lazy RGB transport");
    free(direct);
    pl_tex rgb=dvbridge_render_dv_policy_rgb(r);
    pl_tex_clear(r->gpu,rgb,(float[4]){.125,.25,.5,1});
    assert(dvbridge_render_dv_policy_rgb(r)==rgb);
    float pixel[4];reference_read(r->gpu,rgb,17,19,1,1,pixel);
    assert(pixel[0]==.125f && pixel[1]==.25f && pixel[2]==.5f);
}

static void check_rejected_target(struct dvbridge_renderer *r,const struct dvbridge_policy *policy,
    const struct dvbridge_identity *id,const struct pl_frame *source,const void *metadata,size_t bytes,
    struct dvbridge_geometry geometry)
{
    dvbridge_render_dv_policy_cancel(r);glFinish();
    assert(dvbridge_render_dv_policy_poll(r)==DVBRIDGE_DV_IDLE);
    pl_tex small=pl_tex_create(r->gpu,pl_tex_params(.w=128,.h=72,
        .format=pl_find_named_fmt(r->gpu,"rgba8"),.renderable=true));assert(small);
    unsigned fbo;assert(pl_opengl_unwrap(r->gpu,small,NULL,NULL,&fbo));
    unsigned char before[128*72*4],after[sizeof(before)];
    pl_tex_clear(r->gpu,small,(float[4]){.25,.5,.75,1});
    glBindFramebuffer(GL_FRAMEBUFFER,fbo);glReadPixels(0,0,128,72,GL_RGBA,GL_UNSIGNED_BYTE,before);
    assert(dvbridge_render_dv_policy_prepare_packed(r,policy,id,source,metadata,bytes,
        0,0,geometry,small,false,NULL)==DVBRIDGE_DV_PENDING);
    finish(r);
    glBindFramebuffer(GL_FRAMEBUFFER,fbo);glReadPixels(0,0,128,72,GL_RGBA,GL_UNSIGNED_BYTE,after);
    assert(!memcmp(before,after,sizeof(before)) && "Preparation must not write an unvalidated output target");
    assert(!dvbridge_render_dv_policy_resolve(r,small,fbo,false));
    glFinish();assert(dvbridge_render_dv_policy_poll(r)==DVBRIDGE_DV_IDLE);
    pl_tex_destroy(r->gpu,&small);
}

static void check_final_scale(struct dvbridge_renderer *r,bool expert)
{
    pl_renderer oracle=pl_renderer_create(NULL,r->gpu);assert(oracle);
    pl_tex expected=reference_texture(r->gpu,3840,2160,NULL);
    struct pl_frame image={.num_planes=1,
        .planes={{.texture=r->native_picture,.components=4,.component_mapping={0,1,2,3}}},
        .repr=pl_color_repr_rgb,.color=r->reconstructed_color,
        .crop={0,0,r->native_picture->params.w,r->native_picture->params.h}};
    struct pl_frame output=image;output.planes[0].texture=expected;output.crop=(pl_rect2df){0,0,3840,2160};
    struct pl_render_params params=pl_render_default_params;
    params.min_fbo_precision=32;params.peak_detect_params=NULL;params.dither_params=NULL;
    params.frame_mixer=NULL;params.sigmoid_params=NULL;params.cb1_nearest_identity=true;
    params.cb1_fp32_scaler_lut=expert;
    params.cb1_stable_pq=true;
    assert(pl_render_image(oracle,&image,&output,&params));
    for(unsigned i=0;i<24;i++){
        unsigned x=17+(i*157)%3800,y=13+(i*193)%2100;
        float actual[4],wanted[4];reference_read(r->gpu,r->rgb,x,y,1,1,actual);
        reference_read(r->gpu,expected,x,y,1,1,wanted);
        float maximum=dv_ideal_pq(r->reconstructed_color.hdr.max_luma);
        for(unsigned c=0;c<3;c++){
            wanted[c]=fminf(maximum,fmaxf(0,wanted[c]));
            if(wanted[c]<=7.30956e-7f)wanted[c]=0;
            assert(fabs(actual[c]-wanted[c])<=2e-6);
        }
    }
    pl_tex_destroy(r->gpu,&expected);pl_renderer_destroy(&oracle);
}

static int chroma_code(const uint8_t *pixel)
{
    return 16*pixel[0]+(pixel[2]>>4);
}

int main(int argc,char **argv)
{
    assert(argc==3 && !strcmp(argv[1],"--case"));
    const char *name=argv[2];
    const bool flip=getenv("CB1_TEST_FLIP")!=NULL;
    const bool full1080=getenv("CB1_TEST_FULL1080")!=NULL;
    const bool full2160=getenv("CB1_TEST_FULL2160")!=NULL;
    const bool odd_l5=getenv("CB1_TEST_ODD_L5")!=NULL;
    const bool direct_placement=getenv("CB1_TEST_DIRECT_PLACEMENT")!=NULL;
    const unsigned w=full2160?3840:full1080?1920:64,h=full2160?2160:full1080?1080:getenv("CB1_TEST_CROPPED")?26:36;
    struct reference_gpu gpu=reference_gpu_create();
    struct dvbridge_retirement_owner *owner=dvbridge_retirement_owner_create(gpu.gl->gpu);
    struct dvbridge_renderer *r=dvbridge_renderer_create_with_owner(owner);assert(r);
    assert(!dvbridge_render_dv_policy_rgb(r));
    const bool native_quad=r->fragment_quad;
    const bool force_noquad=getenv("CB1_TEST_NO_QUAD")!=NULL;
    if(getenv("CB1_REQUIRE_QUAD"))assert(native_quad && gpu.gl->gpu->glsl.subgroup_size);
    if(force_noquad)r->fragment_quad=false;
    if(getenv("CB1_TEST_CLONE") && !r->fragment_quad){
        fputs("SKIP Standard fused transport requires fragment subgroup quad support\n",stderr);
        dvbridge_renderer_destroy(r);assert(dvbridge_retirement_owner_destroy(&owner));reference_gpu_destroy(&gpu);
        return 77;
    }
    if(gpu.log){pl_renderer_destroy(&r->renderer);r->renderer=pl_renderer_create(gpu.log,r->gpu);assert(r->renderer);}
    float *pixels=malloc((size_t)w*h*4*sizeof(*pixels));assert(pixels);
    for(unsigned y=0;y<h;y++)for(unsigned x=0;x<w;x++)for(unsigned c=0;c<4;c++)
        pixels[4*(y*w+x)+c]=c==3?1:dv_ideal_pq((x<4?0.01:20+(x*11+y*7)%400)*(1+.12*c));
    if(getenv("CB1_TEST_CEILING"))
        for(unsigned y=0;y<h;y++)for(unsigned x=0;x<w;x++)for(unsigned c=0;c<4;c++)
            pixels[4*(y*w+x)+c]=c==3?1:x<w/2?dv_ideal_pq(1000):0;
    pl_tex input=reference_texture(r->gpu,w,h,pixels);free(pixels);
    struct pl_frame source=reference_frame(input,w,h);
    size_t bytes;AVDOVIMetadata *metadata=task3_fixture(&bytes);
    metadata->num_ext_blocks=2;
    av_dovi_get_color(metadata)->source_max_pq=3079;
    *av_dovi_get_ext(metadata,0)=(AVDOVIDmData){.level=1,.l1={.max_pq=3079,.avg_pq=1463}};
    *av_dovi_get_ext(metadata,1)=(AVDOVIDmData){.level=2,.l2={.target_max_pq=2851,
        .trim_slope=2048,.trim_offset=2048,.trim_power=2048,.trim_chroma_weight=2048,
        .trim_saturation_gain=2048,.ms_weight=-1}};
    unsigned l5[4]={0};
    if(odd_l5){
        l5[0]=full2160?19:3;l5[1]=full2160?41:5;l5[2]=full2160?37:3;l5[3]=full2160?93:5;
        metadata->num_ext_blocks=3;
        *av_dovi_get_ext(metadata,2)=(AVDOVIDmData){.level=5,.l5={.left_offset=l5[0],.right_offset=l5[1],.top_offset=l5[2],.bottom_offset=l5[3]}};
    }
    const struct dvbridge_geometry geometry=getenv("CB1_TEST_PLACED")?
        (struct dvbridge_geometry){w,h,100,getenv("CB1_TEST_ODD_Y")?101:100,w,h}:
        (struct dvbridge_geometry){w,h,0,h==26?300:0,3840,h==26?1560:2160};
    struct dvbridge_identity id={1,1,1};
    struct dvbridge_policy policy=reference_policy();
    policy.tv.gamut=DVBRIDGE_GAMUT_BT2020;
    pl_tex target=pl_tex_create(r->gpu,pl_tex_params(.w=3840,.h=2160,
        .format=pl_find_named_fmt(r->gpu,"rgba8"),.renderable=true));assert(target);
    unsigned fbo;pl_opengl_unwrap(r->gpu,target,NULL,NULL,&fbo);
    native_width=w;native_height=h;
    pl_tex residual=NULL;
    struct pl_frame el={0};
    double el_pts=NAN;
    if(getenv("CB1_TEST_PAIR_FEL")){
        unsigned ew=w/2,eh=h/2;
        float *values=malloc((size_t)ew*eh*4*sizeof(*values));assert(values);
        for(unsigned y=0;y<eh;y++)for(unsigned x=0;x<ew;x++)for(unsigned c=0;c<4;c++)
            values[4*(y*ew+x)+c]=c==3?1.0f:(480+(x*7+y*13+c*9)%65)/1023.0f;
        residual=reference_texture(r->gpu,ew,eh,values);free(values);
        el=reference_frame(residual,ew,eh);
        el.repr.bits=(struct pl_bit_encoding){.sample_depth=10,.color_depth=10};
        source.enhancement_layer=&el;el_pts=0;
        AVDOVIRpuDataHeader *header=av_dovi_get_header(metadata);
        header->disable_residual_flag=0;header->el_bit_depth=10;
        AVDOVIDataMapping *mapping=av_dovi_get_mapping(metadata);
        mapping->nlq_method_idc=AV_DOVI_NLQ_LINEAR_DZ;
        for(unsigned c=0;c<3;c++){
            mapping->nlq[c].nlq_offset=512;
            mapping->nlq[c].linear_deadzone_slope=4096;
            mapping->nlq[c].vdr_in_max=1023*4096;
        }
    }
    struct dvbridge_native_overlay gui={0};
    if(getenv("CB1_TEST_OVERLAY_PQ")){
        if(getenv("CB1_TEST_PAIR_GUI")){
            float *pixels=calloc((size_t)3840*2160*4,sizeof(*pixels));assert(pixels);
            for(unsigned y=direct_placement?2020:900;y<(direct_placement?2070:1100);y++)
                for(unsigned x=direct_placement?94:400;x<(direct_placement?176:800);x+=2){
                size_t i=4*((size_t)y*3840+x);
                pixels[i]=.18f; pixels[i+1]=.07f; pixels[i+2]=.11f; pixels[i+3]=.5f;
                if(getenv("CB1_TEST_GUI_EQUAL") && x%4==0)memcpy(pixels+i+4,pixels+i,4*sizeof(float));
            }
            gui.texture=reference_texture(r->gpu,3840,2160,pixels);free(pixels);
        }else{
            gui.texture=reference_texture(r->gpu,3840,2160,NULL);
            pl_tex_clear(r->gpu,gui.texture,(float[4]){0,0,0,0});
        }
        gui.degamma=reference_texture(r->gpu,1,1,(float[4]){0,0,0,1});
        gui.pq=reference_texture(r->gpu,1,1,(float[4]){.35f,.35f,.35f,1});gui.input_pq=!getenv("CB1_TEST_PAIR_SDR");
        memcpy(gui.rect,(float[4]){0,0,3840,2160},sizeof(gui.rect));
    }
    tracing=true;
    if(!strcmp(name,"hdr10")){
        struct dvbridge_hdr10_session session;
        assert(dvbridge_hdr10_session_init(&session,metadata,bytes));
        assert(dvbridge_render_hdr10_rgb(r,&session,&source,metadata,bytes,0,NAN,geometry));
        assert((!pl_find_fmt(gpu.gl->gpu,PL_FMT_UNORM,4,16,16,
            PL_FMT_CAP_SAMPLEABLE|PL_FMT_CAP_RENDERABLE) ||
            r->native_picture->params.format->texel_size<=8) &&
            "Non-Master HDR10 source-grid storage must stay within eight bytes per pixel");
        fprintf(stderr,"Basic processing target %ux%u, expected %ux%u\n",
            reconstruction_width,reconstruction_height,w,h);
        assert(reconstruction_width==w && reconstruction_height==h);
        if(h==36)check_final_scale(r,false);
        reconstruction_width=reconstruction_height=0;
        assert(dvbridge_render_hdr10_policy_rgb(r,&policy,&id,&source,metadata,bytes,0,0,geometry));
        assert(reconstruction_width==w && reconstruction_height==h);
        if(h==36)check_final_scale(r,true);
        struct dvbridge_geometry invalid=geometry;invalid.width=0;
        assert(!dvbridge_render_hdr10_rgb(r,&session,&source,metadata,bytes,1,NAN,invalid));
        assert(!dvbridge_render_texture(r) && "Rejected geometry must not expose a native intermediate");
    }else if(!strcmp(name,"adaptive")){
        policy.mode=DVBRIDGE_MODE_ENHANCED_DV;policy.adaptive=DVBRIDGE_ADAPTIVE_B_FP16;
        policy.tv.peak_nits=2300;
        assert(dvbridge_render_dv_policy_prepare_packed(r,&policy,&id,&source,metadata,bytes,
            0,0,geometry,target,flip,NULL)==DVBRIDGE_DV_PENDING);
        fprintf(stderr,"Adaptive scratch allocations: %u\n",scratch_allocations);
        assert(scratch_allocations==2 && "Allocate each scratch buffer once at its required size");
        assert(!dvbridge_render_dv_policy_rgb(r));
        if(!full2160)
            assert(r->enhanced_rgb && r->enhanced_rgb->params.w==(int)w && r->enhanced_rgb->params.h==(int)h);
        if(getenv("CB1_TEST_RECOVERY")){
            assert(r->enhanced_linear && r->dv.fence);
            /* Retire completed analysis before deriving a source-bound record. */
            glFinish();r->dv.delete_sync(r->dv.fence);r->dv.fence=NULL;
            uint32_t record[16];memcpy(record,r->dv.mapped,sizeof(record));record[11]=1;
            r->enhanced_skip_aux=false;
            assert(dve_derive(r,record));
            r->dv.ready=r->ready=true;
            assert(r->dv.output.value.expansion_reason==CB1_DVE_SOURCE_BOUND);
            cancel_composition(r);
            goto cleanup;
        }
        finish(r);
        const struct dvbridge_dv_policy_output *out=dvbridge_render_dv_policy_output(r);assert(out);
        unsigned char *reference=NULL;
        if(full2160){
            /* A late overlay request materializes RGB even when native packing omitted it. */
            assert(r->dv.prepacked && r->enhanced_skip_aux && !out->intermediate);
            assert(!dvbridge_render_dv_policy_rgb(r));
            assert(dvbridge_render_dv_policy_update_overlay(r,NULL,true));
            assert(dvbridge_render_dv_policy_update_overlay(r,NULL,false));
            assert(!r->dv.prepacked && out->intermediate);
        }
        assert(out->intermediate && out->intermediate->params.w==(int)w && out->intermediate->params.h==(int)h &&
            "Packed preparation must defer final enlargement until resolve");
        assert(!rgb_materializations);
        assert(!r->dv.packed_target && "Final transport is validated before writing");
        request_rgb(r);
        check_ceiling(r);
        if(full2160){
            assert(dvbridge_render_dv_policy_resolve(r,target,fbo,flip));
            reference=read_transport(fbo);
            /* A missed write on the direct path must not reuse the reference. */
            glClearBufferfv(GL_COLOR,0,(float[4]){0,0,0,0});
        }
        cancel_composition(r);
        assert(dvbridge_render_dv_policy_prepare_packed(r,&policy,&id,&source,metadata,bytes,
            0,0,geometry,target,flip,NULL)==DVBRIDGE_DV_PENDING);
        finish(r);
        if(full2160){
            out=dvbridge_render_dv_policy_output(r);
            assert(out && !out->intermediate && r->dv.prepacked && r->dv.enhanced_plan.status==CB1_DVE_READY);
            assert(!r->dv.packed_target && !dvbridge_render_dv_policy_rgb(r));
        }
        assert(dvbridge_render_dv_policy_resolve(r,target,fbo,flip));
        if(full2160){
            assert(!final_draws && !rgb_materializations);
            compare_transport(reference,fbo,"Native Adaptive transport");
            free(reference);
        }else{
            if(getenv("CB1_TEST_CLONE") && r->fragment_quad && !geometry.x && !geometry.y){
                fprintf(stderr,"Final scaler GPU passes: %u\n",scaler_passes);
                assert(scaler_passes==2 && "Authored RGB needs only the two Lanczos passes, not a native copy");
            }
            compare_lazy_transport(r,target,fbo,flip);
            fprintf(stderr,"Adaptive final precision %d, anti-ringing %g\n",final_precision,final_antiringing);
            assert(final_precision==32 && final_antiringing==0);
        }
        check_rejected_target(r,&policy,&id,&source,metadata,bytes,geometry);
    }else if(!strcmp(name,"ai")){
        policy.mode=DVBRIDGE_MODE_ENHANCED_DV;policy.tv.peak_nits=2300;
        source.repr=pl_color_repr_rgb;
        source.color=(struct pl_color_space){.primaries=PL_COLOR_PRIM_BT_2020,.transfer=PL_COLOR_TRC_PQ,
            .hdr={.min_luma=0,.max_luma=1000}};
        struct cb1_ai_result prediction={.id={1,1,1},.pts=0,
            .raw={.l1_min=0,.l1_max=3079,.l1_avg=1463,.l3_min=2048,.l3_max=2048,.l3_avg=2048}};
        assert(dvbridge_render_hdr10_ai_rgb(r,&policy,&prediction,&source,&geometry));
        fprintf(stderr,"AI native clears: %u\n",native_clears);
        assert(!native_clears && "A fully overwritten native picture needs no clear");
        fprintf(stderr,"AI expansion target %dx%d, expected %ux%u\n",
            r->enhanced_rgb->params.w,r->enhanced_rgb->params.h,w,h);
        assert(r->enhanced_rgb->params.w==(int)w && r->enhanced_rgb->params.h==(int)h);
        finish(r);
        assert(dvbridge_render_dv_policy_output(r)->intermediate->params.w==(int)w && !final_draws);
        if(r->fragment_quad && !getenv("CB1_TEST_CEILING")){
            assert(dvbridge_render_dv_policy_resolve(r,target,fbo,flip));
            compare_lazy_transport(r,target,fbo,flip);
        }else request_rgb(r);
        check_ceiling(r);cancel_composition(r);
    }else if(!strcmp(name,"standard")){
        AVDOVIColorMetadata *c=av_dovi_get_color(metadata);
        av_dovi_get_header(metadata)->vdr_bit_depth=12;c->signal_bit_depth=12;c->signal_full_range_flag=1;
        for(unsigned i=0;i<3;i++)c->ycc_to_rgb_offset[i]=(AVRational){1,i?2:16};
        if(!residual)assert(dvbridge_dv_source_transport(metadata));
        dvbridge_renderer_set_optimized_dv(r,true);
        dvbridge_renderer_set_processing_optimizations(r,true);
        if(residual)assert(!dvbridge_render_packed_overlay(r,&source,metadata,bytes,0,1,geometry,target,flip,NULL));
        glEnable(GL_BLEND);glEnable(GL_DITHER);glColorMask(GL_FALSE,GL_TRUE,GL_FALSE,GL_TRUE);
        bool packed=dvbridge_render_packed_overlay(r,&source,metadata,bytes,0,el_pts,geometry,target,flip,
            gui.texture?&gui:NULL);
        assert(packed==r->fragment_quad);
        GLboolean color_mask[4];glGetBooleanv(GL_COLOR_WRITEMASK,color_mask);
        assert(glIsEnabled(GL_BLEND) && glIsEnabled(GL_DITHER));
        assert(!color_mask[0] && color_mask[1] && !color_mask[2] && color_mask[3]);
        glDisable(GL_BLEND);glDisable(GL_DITHER);glColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE);
        if(!packed){
            /* Kodi prepares an RGB frame when the fused carrier is unavailable. */
            assert(!dvbridge_render_candidate(r));
            dvbridge_renderer_reset(r);
            assert(dvbridge_render_rgb(r,&source,metadata,bytes,0,el_pts,geometry));
            pl_tex rgb=dvbridge_render_texture(r);
            assert(rgb && rgb->params.w==3840 && rgb->params.h==2160);
            float pixel[4];reference_read(r->gpu,rgb,geometry.x+geometry.width/2,geometry.y+geometry.height/2,1,1,pixel);
            assert(isfinite(pixel[0]) && pixel[0]>0);
        }
        if(direct_placement)
            assert(r->native_picture && r->native_picture->params.w==w && r->native_picture->params.h==h);
        fprintf(stderr,"Standard processing target %ux%u, expected %ux%u\n",
            reconstruction_width,reconstruction_height,w,h);
        if(!full2160)assert(reconstruction_width==w && reconstruction_height==h &&
            "Standard must reconstruct on the decoded source grid before fitting output");
        unsigned margins[4];assert(dvbridge_active_area(dvbridge_render_candidate(r),margins));
        assert(margins[0]==geometry.x+l5[0] && margins[1]==3840-geometry.x-geometry.width+l5[1] &&
            margins[2]==geometry.y+l5[2] && margins[3]==2160-geometry.y-geometry.height+l5[3]);
        if(!packed){
            assert(dvbridge_render_commit(r));
            goto cleanup;
        }
        if(!full2160 && !geometry.x && !geometry.y && r->fragment_quad)
            assert(scaler_passes==2 && "Prepared source needs only the two Lanczos axes, not another copy");
        assert((residual || full2160 || reconstructed_source_domain==(!gui.texture || !gui.input_pq)) &&
            "Select the film/overlay colour domain before reconstructing the source");
        assert((residual || gui.texture || (!r->processing.pq_texture[0] && !r->processing.pq_texture[1])) &&
            "Source-domain transport must not allocate unused PQ conversions");
        const size_t size=3840u*2160u*4;
        unsigned char *actual=malloc(size),*control=malloc(size);assert(actual && control);
        glBindFramebuffer(GL_FRAMEBUFFER,fbo);
        glReadPixels(0,0,3840,2160,GL_RGBA,GL_UNSIGNED_BYTE,actual);
        scalar_control=true;
        assert(dvbridge_render_packed_overlay(r,&source,metadata,bytes,0,el_pts,geometry,target,flip,
            gui.texture?&gui:NULL));
        glBindFramebuffer(GL_FRAMEBUFFER,fbo);
        glReadPixels(0,0,3840,2160,GL_RGBA,GL_UNSIGNED_BYTE,control);
        size_t differences=0;
        for(size_t i=0;i<size;i++)differences+=actual[i]!=control[i];
        fprintf(stderr,"Transport comparison: %zu bytes, %zu mismatches, forced pair=%d, quad control=%d\n",
            size,differences,force_noquad,native_quad);
        unsigned packet_count;const uint32_t *packets=dvbridge_packets(dvbridge_render_candidate(r),&packet_count);
        assert(packets && packet_count);
        unsigned max_y=0,max_c=0,bad_payload=0,over1_y=0,over1_c=0;
        for(size_t j=0;j<size/4;j++){
            size_t i=4*j;
            unsigned ya=16*actual[i+1]+(actual[i+2]&15),yb=16*control[i+1]+(control[i+2]&15);
            unsigned ca=16*actual[i]+(actual[i+2]>>4),cb=16*control[i]+(control[i+2]>>4);
            size_t raster=flip?(2159-j/3840)*3840+j%3840:j;
            bool packet=raster/3072<packet_count;
            if(packet){
                unsigned pa=(ca>>1)^ya,pb=(cb>>1)^yb;
                pa^=pa>>8;pa^=pa>>4;pb^=pb>>8;pb^=pb>>4;
                unsigned bit=raster%1024,address=(raster/3072)*128+bit/8;
                unsigned expected=(packets[address]>>(7-bit%8))&1;
                bad_payload+=((ca&1)^((0x6996>>(pa&15))&1))!=expected;
                bad_payload+=((cb&1)^((0x6996>>(pb&15))&1))!=expected;
                ca&=0xffe;cb&=0xffe;
            }
            assert(actual[i+3]==255 && control[i+3]==255);
            unsigned dy=abs((int)ya-(int)yb),dc=abs((int)ca-(int)cb);
            if(dy>max_y)max_y=dy;if(dc>max_c)max_c=dc;
            if(dc>(packet?2:1) && over1_c<40)fprintf(stderr,"PAIR MISMATCH at %zu,%zu Y=%u/%u C=%u/%u\n",j%3840,j/3840,ya,yb,ca,cb);
            over1_y+=dy>1;over1_c+=dc>(packet?2:1);
        }
        fprintf(stderr,"12-bit error: Y max=%u C max=%u Y>1=%u C>1=%u payload mismatch=%u\n",
            max_y,max_c,over1_y,over1_c,bad_payload);
        assert(glGetError()==GL_NO_ERROR && !bad_payload && !over1_y && !over1_c &&
            "Portable pair must preserve DM and stay within one 12-bit picture code");
        if(!force_noquad && native_quad && !direct_placement)assert(!differences);
        if(residual){
            unsigned ew=w/2,eh=h/2;
            float *neutral=malloc((size_t)ew*eh*4*sizeof(*neutral));assert(neutral);
            for(size_t i=0;i<(size_t)ew*eh*4;i++)neutral[i]=i%4==3?1.0f:512.0f/1023;
            pl_tex neutral_el=reference_texture(r->gpu,ew,eh,neutral);free(neutral);
            el.planes[0].texture=neutral_el;
            assert(dvbridge_render_packed_overlay(r,&source,metadata,bytes,0,el_pts,geometry,target,flip,gui.texture?&gui:NULL));
            glBindFramebuffer(GL_FRAMEBUFFER,fbo);
            glReadPixels(0,0,3840,2160,GL_RGBA,GL_UNSIGNED_BYTE,actual);
            size_t changes=0;
            for(size_t j=3072*packet_count*4;j<size;j++)changes+=actual[j]!=control[j];
            fprintf(stderr,"FEL residual changes %zu picture bytes\n",changes);
            assert(changes>100 && "Full FEL must contribute to picture values");
            el.planes[0].texture=residual;
            pl_tex_destroy(r->gpu,&neutral_el);
        }
        if(getenv("CB1_TEST_PAIR_SDR") && !direct_placement){
            /* Independently check the alternating-alpha pair against the
             * average of two uniform-alpha renders on the same flat film. */
            float *flat=malloc((size_t)w*h*4*sizeof(*flat));assert(flat);
            for(size_t i=0;i<(size_t)w*h*4;i++)flat[i]=i%4==3?1.0f:.6f;
            pl_tex flat_film=reference_texture(r->gpu,w,h,flat);free(flat);
            source.planes[0].texture=flat_film;
            float *uniform=malloc((size_t)3840*2160*4*sizeof(*uniform));assert(uniform);
            for(size_t i=0;i<(size_t)3840*2160;i++){
                uniform[4*i]=.18f;uniform[4*i+1]=.07f;uniform[4*i+2]=.11f;uniform[4*i+3]=.5f;
            }
            struct dvbridge_native_overlay both=gui;
            both.texture=reference_texture(r->gpu,3840,2160,uniform);free(uniform);
            enum { X=400, Y=1060, W=400, H=200 };
            uint8_t *block=malloc(W*H*4);assert(block);
            uint8_t uniform_pair[2][8];
            const struct dvbridge_native_overlay *overlays[]={NULL,&both,&gui};
            for(int opt=0;opt<=1;opt++){
                both.optimized=gui.optimized=opt;
                for(int variant=0;variant<3;variant++){
                    assert(dvbridge_render_packed_overlay(r,&source,metadata,bytes,0,el_pts,geometry,target,flip,overlays[variant]));
                    glBindFramebuffer(GL_FRAMEBUFFER,fbo);
                    if(variant<2)
                        glReadPixels(X,Y,2,1,GL_RGBA,GL_UNSIGNED_BYTE,uniform_pair[variant]);
                    else
                        glReadPixels(X,flip?2160-Y-H:Y,W,H,GL_RGBA,GL_UNSIGNED_BYTE,block);
                    assert(glGetError()==GL_NO_ERROR);
                }
                bool alternate=getenv("CB1_TEST_GUI_EQUAL")!=NULL;
                for(int c=0;c<2;c++){
                    int empty=chroma_code(uniform_pair[0]+4*c),full=chroma_code(uniform_pair[1]+4*c);
                    assert(abs(full-empty)>100);
                    for(int i=0;i<W*H;i+=2){
                        int actual_code=chroma_code(block+4*(i+c));
                        bool filled=alternate && i%4==0;
                        assert(abs(2*actual_code-full-(filled?full:empty))<=2);
                    }
                }
            }
            free(block);
            source.planes[0].texture=input;
            pl_tex_destroy(r->gpu,&flat_film);pl_tex_destroy(r->gpu,&both.texture);
        }
        scalar_control=false;free(actual);free(control);
        assert(dvbridge_render_rgb(r,&source,metadata,bytes,0,el_pts,geometry));
        if(!full2160)assert(reconstruction_width==w && reconstruction_height==h &&
            "An RGB consumer must use the same source-grid processing boundary");
        assert(dvbridge_render_texture(r)->params.w==3840 &&
            dvbridge_render_texture(r)->params.h==2160);
    }else assert(!"Unknown resolution-contract case");
cleanup:
    tracing=false;dvbridge_render_dv_policy_cancel(r);glFinish();
    assert(dvbridge_render_dv_policy_poll(r)==DVBRIDGE_DV_IDLE);
    pl_tex_destroy(r->gpu,&gui.texture);pl_tex_destroy(r->gpu,&gui.degamma);pl_tex_destroy(r->gpu,&gui.pq);
    pl_tex_destroy(r->gpu,&target);pl_tex_destroy(r->gpu,&input);pl_tex_destroy(r->gpu,&residual);av_free(metadata);
    dvbridge_renderer_destroy(r);assert(dvbridge_retirement_owner_destroy(&owner));reference_gpu_destroy(&gpu);
    puts("PASS source-resolution processing contract");
}
