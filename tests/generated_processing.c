/* SPDX-License-Identifier: MIT */
#include "reference_test.h"
#include "cb1_hdr10_curve_surface.h"

enum { WIDTH = 128, HEIGHT = 128, PELS = WIDTH * HEIGHT };

enum layout { P010, NV12, PLANAR420_10, PLANAR444_10, PLANAR420_8 };
static struct pl_frame input_frame(pl_gpu gpu, enum pl_color_transfer transfer, enum layout layout)
{
    const bool eight=layout==NV12 || layout==PLANAR420_8;
    const bool packed=layout==NV12 || layout==P010;
    const bool sub=layout!=PLANAR444_10;
    struct pl_frame source={.num_planes=packed?2:3,.crop={0,0,WIDTH,HEIGHT},
        .repr={.sys=PL_COLOR_SYSTEM_BT_2020_NC,.levels=PL_COLOR_LEVELS_LIMITED,
            .bits={.sample_depth=eight?8:16,.color_depth=eight?8:10,.bit_shift=layout==P010?6:0}},
        .color={.primaries=PL_COLOR_PRIM_BT_2020,.transfer=transfer,
            .hdr={.min_luma=.005f,.max_luma=4000,.max_cll=2400,.max_fall=500}}};
    for (int p=0; p<source.num_planes; ++p) {
        const unsigned w=p&&sub?WIDTH/2:WIDTH,h=p&&sub?HEIGHT/2:HEIGHT,c=p&&packed?2:1;
        uint16_t yuv[PELS]; uint8_t yuv8[PELS];
        for (unsigned i=0;i<w*h;++i) for (unsigned ch=0;ch<c;++ch) {
            unsigned code=p?512+((p+ch)==1?-32:48):64+(i%16)*49;
            yuv[i*c+ch]=code<<source.repr.bits.bit_shift;
            yuv8[i*c+ch]=code/4;
        }
        pl_fmt fmt=pl_find_fmt(gpu,PL_FMT_UNORM,c,eight?8:16,eight?8:16,PL_FMT_CAP_SAMPLEABLE|PL_FMT_CAP_LINEAR);
        assert(fmt);
        source.planes[p]=(struct pl_plane){.components=c,.component_mapping={p,p+1},
            .texture=pl_tex_create(gpu,pl_tex_params(.w=w,.h=h,.format=fmt,.sampleable=true,
                .initial_data=eight?(const void *)yuv8:yuv))};
        assert(source.planes[p].texture);
    }
    return source;
}

static void read_surface(pl_gpu gpu, const struct pl_frame *surface, uint16_t pixels[PELS*4])
{
    assert(cb1_hdr10_ingress_validate(surface)==CB1_AI_READY);
    assert(surface->color.transfer==PL_COLOR_TRC_PQ && surface->color.hdr.max_luma==10000);
    assert(!surface->color.hdr.max_cll && !surface->color.hdr.max_fall);
    assert(pl_tex_download(gpu,pl_tex_transfer_params(.tex=surface->planes[0].texture,.ptr=pixels)));
}

static void check(pl_gpu gpu,pl_renderer renderer,enum pl_color_transfer transfer,enum layout layout)
{
    struct pl_frame input=input_frame(gpu,transfer,layout),surface={0};
    struct dvbridge_curve_config config={.source_hdr=true,.output_hdr10=true,
        .target_nits=10000,.sdr_white_nits=203,.revision=1,
        .num_points=2,.points={{0,0},{10000,10000}}};
    pl_tex hlg_pq=NULL;
    uint16_t raw[PELS*4],processed[PELS*4],combined[PELS*4];
    assert(cb1_ai_curve_identity(&config));
    assert(cb1_ai_curve_render_source(gpu,renderer,&input,PL_CHROMA_LEFT,&config,&surface,&hlg_pq));
    read_surface(gpu,&surface,raw);
    config.processing=(struct pl_cb1_processing){.profile_id=7,.profile_revision=2,
        .mask=PL_CB1_TWEAK_BIT(PL_CB1_TWEAK_EXPOSURE)};
    config.processing.values[PL_CB1_TWEAK_EXPOSURE]=1.5f;
    assert(!cb1_ai_curve_identity(&config));
    assert(cb1_ai_curve_render_source(gpu,renderer,&input,PL_CHROMA_LEFT,&config,&surface,&hlg_pq));
    read_surface(gpu,&surface,combined);
    assert(memcmp(raw,combined,sizeof raw));
    config.num_points=0;
    assert(!cb1_ai_curve_identity(&config));
    assert(cb1_ai_curve_render_source(gpu,renderer,&input,PL_CHROMA_LEFT,&config,&surface,&hlg_pq));
    read_surface(gpu,&surface,processed);
    assert(memcmp(raw,processed,sizeof raw));
    for (unsigned i=0;i<PELS*4;++i) {
        if (i%4==3) continue;
        assert(abs((int)combined[i]-processed[i])<=32);
    }
    config.num_points=0;
    config.processing=(struct pl_cb1_processing){.profile_id=7,.profile_revision=3,
        .quick={.white_nits=203,.peak_nits=10000,.shadow_end_nits=203,.shadow_strength=.8,
            .highlight_start_nits=203,.highlight_strength=.6,.domain_nits=10000}};
    assert(!cb1_ai_curve_identity(&config));
    assert(cb1_ai_curve_render_source(gpu,renderer,&input,PL_CHROMA_LEFT,&config,&surface,&hlg_pq));
    read_surface(gpu,&surface,processed);
    assert(memcmp(raw,processed,sizeof raw));
    config.processing=(struct pl_cb1_processing){0};
    config.processing.mask=PL_CB1_TWEAK_BIT(PL_CB1_TWEAK_PIVOT);
    config.processing.values[PL_CB1_TWEAK_PIVOT]=.6f;
    assert(cb1_ai_curve_identity(&config));
    // A/B/A with the same saved profile but a new effective generation.
    // The generated prediction and film draw rerender via this deterministic
    // owner; the prepared 12-bit carrier must agree byte for byte.
    const float a_lut[]={0,0,0,.1f,.2f,.3f,1,1,1};
    const float b_lut[]={0,0,0,.9f,.8f,.7f,1,1,1};
    config.processing=(struct pl_cb1_processing){.profile_id=17,.profile_revision=3,
        .lut_count=3,.lut=a_lut,.lut_max={1,1,1}};
    assert(cb1_ai_curve_render_source(gpu,renderer,&input,PL_CHROMA_LEFT,&config,&surface,&hlg_pq));
    read_surface(gpu,&surface,combined);
    assert(memcmp(raw,combined,sizeof raw));
    for (unsigned i=0;i<2;++i) {
        ++config.processing.profile_revision;
        config.processing.lut=i?a_lut:b_lut;
        assert(cb1_ai_curve_render_source(gpu,renderer,&input,PL_CHROMA_LEFT,&config,&surface,&hlg_pq));
        read_surface(gpu,&surface,processed);
        assert(i?!memcmp(combined,processed,sizeof processed):memcmp(combined,processed,sizeof processed));
    }

    cb1_ai_curve_release(gpu,&surface);
    pl_tex_destroy(gpu,&hlg_pq);
    for (int p=0;p<input.num_planes;++p) pl_tex_destroy(gpu,&input.planes[p].texture);
}


static void check_mapping(pl_gpu gpu,pl_renderer renderer)
{
    struct pl_frame input=input_frame(gpu,PL_COLOR_TRC_PQ,P010),surface={0};
    pl_tex_destroy(gpu,&input.planes[0].texture);
    pl_tex_destroy(gpu,&input.planes[1].texture);
    uint16_t y[PELS],uv[PELS/2],pixels[PELS*4];
    for (unsigned i=0;i<PELS/2;++i) uv[i]=512<<6;
    const pl_fmt yfmt=pl_find_fmt(gpu,PL_FMT_UNORM,1,16,16,PL_FMT_CAP_SAMPLEABLE);
    const pl_fmt uvfmt=pl_find_fmt(gpu,PL_FMT_UNORM,2,16,16,PL_FMT_CAP_SAMPLEABLE|PL_FMT_CAP_LINEAR);
    assert(yfmt && uvfmt);
    input.planes[1].texture=pl_tex_create(gpu,pl_tex_params(.w=WIDTH/2,.h=HEIGHT/2,
        .format=uvfmt,.sampleable=true,.initial_data=uv));
    assert(input.planes[1].texture);
    struct dvbridge_curve_config config={.source_hdr=true,.output_hdr10=true,
        .target_nits=10000,.processing_target_nits=2000,.sdr_white_nits=203,
        .processing={.profile_id=7,.mask=PL_CB1_TWEAK_BIT(PL_CB1_TWEAK_MAPPING)}};
    for (unsigned mode=1;mode<=2;++mode) {
        input.color.hdr.max_luma=mode==1?4000:1000;
        const float nits[]={100,203,500,input.color.hdr.max_luma};
        for (unsigned i=0;i<PELS;++i)
            y[i]=(uint16_t)lroundf(64+876*pl_hdr_rescale(PL_HDR_NITS,PL_HDR_PQ,nits[i%4]))<<6;
        input.planes[0].texture=pl_tex_create(gpu,pl_tex_params(.w=WIDTH,.h=HEIGHT,
            .format=yfmt,.sampleable=true,.initial_data=y));
        assert(input.planes[0].texture);
        config.revision=config.processing.profile_revision=mode;
        config.processing.values[PL_CB1_TWEAK_MAPPING]=mode;
        assert(cb1_ai_curve_render(gpu,renderer,&input,PL_CHROMA_LEFT,&config,&surface));
        read_surface(gpu,&surface,pixels);
        for(unsigned i=0;i<PELS;++i) {
            const float source=pl_hdr_rescale(PL_HDR_PQ,PL_HDR_NITS,((y[i]>>6)-64)/876.f);
            float expected;
            assert(pl_cb1_processing_map(mode,source,input.color.hdr.max_luma,2000,203,&expected));
            const float actual=((pixels[4*i]>>4)-256)/3504.f;
            const float want=pl_hdr_rescale(PL_HDR_NITS,PL_HDR_PQ,expected);
            if (fabsf(actual-want)>.003f)
                fprintf(stderr,"MAP %u source %.2f nits expected PQ %.6f got %.6f\n",mode,source,want,actual);
            assert(fabsf(actual-want)<.003f);
        }
        input.color.hdr.max_luma=0;
        assert(!cb1_ai_curve_render(gpu,renderer,&input,PL_CHROMA_LEFT,&config,&surface));
        input.color.hdr.max_luma=nits[3];
        input.color.hdr.min_luma=input.color.hdr.max_luma;
        assert(!cb1_ai_curve_render(gpu,renderer,&input,PL_CHROMA_LEFT,&config,&surface));
        input.color.hdr.min_luma=.005f;
        input.color.transfer=PL_COLOR_TRC_HLG;
        pl_tex hlg_pq=NULL;
        assert(!cb1_ai_curve_render_source(gpu,renderer,&input,PL_CHROMA_LEFT,&config,&surface,&hlg_pq));
        assert(!hlg_pq);
        input.color.transfer=PL_COLOR_TRC_PQ;
        config.num_points=2;config.points[1]=(struct dvbridge_curve_point){10000,10000};
        assert(!cb1_ai_curve_render(gpu,renderer,&input,PL_CHROMA_LEFT,&config,&surface));
        config.num_points=0;
        pl_tex_destroy(gpu,&input.planes[0].texture);
    }
    cb1_ai_curve_release(gpu,&surface);
    pl_tex_destroy(gpu,&input.planes[1].texture);
}

#ifdef CB1_HAS_HDR10_AI
#include "cb1_hdr10_ai.h"
static void check_dynamic_replay(pl_gpu gpu)
{
    struct pl_frame source=input_frame(gpu,PL_COLOR_TRC_PQ,P010);
    uint16_t luma[PELS];
    for (unsigned i=0;i<PELS;i++) luma[i]=(64+((i+5)%16)*49)<<6;
    const pl_fmt format=source.planes[0].texture->params.format;
    pl_tex_destroy(gpu,&source.planes[0].texture);
    source.planes[0].texture=pl_tex_create(gpu,pl_tex_params(.w=WIDTH,.h=HEIGHT,
        .format=format,.sampleable=true,.initial_data=luma));
    assert(source.planes[0].texture);
    struct cb1_hdr10_ai_curve *scratch=NULL;
    const struct dvbridge_curve_config profile={.source_hdr=true,.output_hdr10=true,
        .revision=1,.profile_id=1,.profile_revision=1,.target_nits=10000,.sdr_white_nits=203,
        .hdr_mapping={.mode=PL_CB1_BASE_DYNAMIC_EXPANSION,.target_peak=2050,.expansion_start=.1f,
            .dynamic={.strength=1,.fallback_peak=1000,.adaptation_speed=1,.limit_highlights=true}}};
    struct cb1_hdr10_ai_scene initial={0},current={0};
    uint16_t first[PELS*4],replay[PELS*4];
    const struct pl_frame* surface=cb1_hdr10_ai_curve_render_frame(&scratch,gpu,&source,PL_CHROMA_LEFT,
        &profile,&initial,11,true,0);
    assert(surface && initial.peak==0 && initial.mastering_peak==4000);
    read_surface(gpu,surface,first);
    for(unsigned i=0;i<5;i++){
        pl_gpu_finish(gpu);
        surface=cb1_hdr10_ai_curve_render_frame(&scratch,gpu,&source,PL_CHROMA_LEFT,&profile,&current,11,true,0);
        assert(surface);
    }
    assert(current.peak>0 && current.average>0);
    read_surface(gpu,surface,replay);
    assert(memcmp(first,replay,sizeof(first)));
    surface=cb1_hdr10_ai_curve_render_frame(&scratch,gpu,&source,PL_CHROMA_LEFT,&profile,&initial,11,false,0);
    assert(surface);
    read_surface(gpu,surface,replay);
    assert(!memcmp(first,replay,sizeof(first)));

    // Sparse measurements must still advance the curve between samples.
    // Re-presenting an older picture uses its own transition, not the latest.
    struct dvbridge_curve_config adaptive=profile;
    adaptive.revision++;
    adaptive.hdr_mapping.mode=PL_CB1_BASE_DYNAMIC_ADAPTIVE_HDR;
    adaptive.hdr_mapping.dynamic.limit_highlights=false;
    adaptive.hdr_mapping.expansion_start=0;
    for(unsigned i=0;i<3;i++){
        pl_gpu_finish(gpu);
        surface=cb1_hdr10_ai_curve_render_frame(&scratch,gpu,&source,PL_CHROMA_LEFT,
            &adaptive,&current,11,true,i/24.);
        assert(surface);
        if(i==1){
            assert(current.adaptive.moving);
            initial=current;
            read_surface(gpu,surface,first);
        }
    }
    read_surface(gpu,surface,replay);
    assert(memcmp(first,replay,sizeof(first)));
    surface=cb1_hdr10_ai_curve_render_frame(&scratch,gpu,&source,PL_CHROMA_LEFT,
        &adaptive,&initial,11,false,1./24);
    assert(surface);
    read_surface(gpu,surface,replay);
    assert(!memcmp(first,replay,sizeof(first)));

    // A flat neutral P010 patch must not move to a log histogram bin centre.
    for (unsigned i=0;i<PELS;i++)
        luma[i]=(i<PELS/2 ? 64 : 509)<<6;
    uint16_t neutral[PELS/2];
    for (unsigned i=0;i<PELS/2;i++)
        neutral[i]=512<<6;
    const pl_fmt uv=source.planes[1].texture->params.format;
    pl_tex_destroy(gpu,&source.planes[0].texture);
    pl_tex_destroy(gpu,&source.planes[1].texture);
    source.planes[0].texture=pl_tex_create(gpu,pl_tex_params(.w=WIDTH,.h=HEIGHT,
        .format=format,.sampleable=true,.initial_data=luma));
    source.planes[1].texture=pl_tex_create(gpu,pl_tex_params(.w=WIDTH/2,.h=HEIGHT/2,
        .format=uv,.sampleable=true,.initial_data=neutral));
    assert(source.planes[0].texture && source.planes[1].texture);
    for (unsigned i=0;i<5;i++) {
        surface=cb1_hdr10_ai_curve_render_frame(&scratch,gpu,&source,PL_CHROMA_LEFT,
            &profile,&current,13,true,0);
        assert(surface);
        pl_gpu_finish(gpu);
    }
    const float pq=(509-64)/876.0f;
    assert(fabsf(current.peak-pl_hdr_rescale(PL_HDR_PQ,PL_HDR_NITS,pq))<0.2f);
    assert(fabsf(pl_hdr_rescale(PL_HDR_NITS,PL_HDR_PQ,current.average)-pq/2)<0.0001f);
    source.color.transfer=PL_COLOR_TRC_HLG;
    surface=cb1_hdr10_ai_curve_render_frame(&scratch,gpu,&source,PL_CHROMA_LEFT,&profile,&current,12,true,0);
    assert(surface && current.mastering_peak==1000 && current.peak==0);
    pl_gpu_finish(gpu);
    cb1_hdr10_ai_curve_destroy(&scratch);
    for(int p=0;p<source.num_planes;p++)
        pl_tex_destroy(gpu,&source.planes[p].texture);
}
#endif

int main(void)
{
    struct reference_gpu context=reference_gpu_create();
    pl_gpu gpu=context.gl->gpu;
#ifdef CB1_HAS_HDR10_AI
    check_dynamic_replay(gpu);
#endif
    pl_renderer renderer=pl_renderer_create(context.log,gpu);
    assert(renderer);
    check(gpu,renderer,PL_COLOR_TRC_PQ,P010);
    check(gpu,renderer,PL_COLOR_TRC_PQ,PLANAR420_10);
    check(gpu,renderer,PL_COLOR_TRC_PQ,PLANAR444_10);
    check(gpu,renderer,PL_COLOR_TRC_HLG,P010);
    check(gpu,renderer,PL_COLOR_TRC_HLG,PLANAR420_10);
    check(gpu,renderer,PL_COLOR_TRC_HLG,PLANAR444_10);
    check(gpu,renderer,PL_COLOR_TRC_HLG,NV12);
    check(gpu,renderer,PL_COLOR_TRC_HLG,PLANAR420_8);
    check_mapping(gpu,renderer);
    pl_renderer_destroy(&renderer);
    reference_gpu_destroy(&context);
    puts("generated PQ surfaces carry point-free processing and avoid identity bypass");
}