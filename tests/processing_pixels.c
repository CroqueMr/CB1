/* SPDX-License-Identifier: MIT */
#include "reference_test.h"
#include <libplacebo/cb1_processing.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/shaders/sampling.h>
#include "cb1_hdr10_expert.h"

static unsigned passes;
static uint64_t signatures[32];
static void count(void *priv, const struct pl_render_info *info)
{
    (void) priv;
    assert(passes < sizeof signatures / sizeof signatures[0]);
    signatures[passes++]=info->pass->signature;
}

static float pq(float nits)
{
    return pl_hdr_rescale(PL_HDR_NITS,PL_HDR_PQ,nits);
}

static void check_mastering(pl_gpu gpu)
{
    struct dvbridge_renderer *renderer=dvbridge_renderer_create(gpu);
    assert(renderer);
    const struct dvbridge_geometry geometry={5,1,0,0,5,1,5,1};
    const struct dvbridge_identity id={1,1,1};
    pl_tex output=reference_texture(gpu,5,1,NULL);
    for (unsigned mode=1;mode<=2;mode++) {
        const float source_peak=mode==1?4000:1000;
        const float nits[]={0,100,203,(source_peak+203)/2,source_peak};
        float pixels[20], actual[20];
        for (unsigned i=0;i<5;i++) {
            pixels[4*i]=pixels[4*i+1]=pixels[4*i+2]=pq(nits[i]);
            pixels[4*i+3]=1;
        }
        pl_tex input=reference_texture(gpu,5,1,pixels);
        struct pl_frame source=reference_frame(input,5,1);
        source.repr=pl_color_repr_rgb;
        source.repr.alpha=PL_ALPHA_NONE;
        source.color=pl_color_space_hdr10;
        source.color.hdr.max_luma=source_peak;
        source.color.hdr.min_luma=.001f;
        source.color.hdr.max_cll=700; // Must not replace the actual mastering reference.
        struct dvbridge_curve_config c={.revision=id.revision,.source_hdr=true,
            .output_hdr10=true,.target_nits=2000,.sdr_white_nits=203,
            .processing={.profile_id=11,.profile_revision=mode,
                .mask=PL_CB1_TWEAK_BIT(PL_CB1_TWEAK_MAPPING)}};
        c.processing.values[PL_CB1_TWEAK_MAPPING]=mode;
        assert(dvbridge_render_curve(renderer,&c,&id,&source,geometry,output,false,false,16));
        reference_read(gpu,output,0,0,5,1,actual);
        for (unsigned i=0;i<5;i++) {
            float expected;
            assert(pl_cb1_processing_map(mode,nits[i],source_peak,2000,203,&expected));
            printf("MASTER mode=%u input=%.2f want=%.2f got=%.2f\n",mode,nits[i],
                expected,pl_hdr_rescale(PL_HDR_PQ,PL_HDR_NITS,actual[4*i]));
            for (unsigned channel=0;channel<3;channel++)
                assert(fabsf(actual[4*i+channel]-pq(expected))<.0015f);
        }
        source.color.hdr.max_luma=0;
        assert(!dvbridge_render_curve(renderer,&c,&id,&source,geometry,output,false,false,16));
        source.color.hdr.max_luma=source_peak;
        c.sdr_white_nits=source_peak;
        assert(!dvbridge_render_curve(renderer,&c,&id,&source,geometry,output,false,false,16));
        pl_tex_destroy(gpu,&input);
    }
    pl_tex_destroy(gpu,&output);
    dvbridge_renderer_destroy(renderer);
}

static void check_imported_lut(pl_gpu gpu, pl_log log)
{
    pl_renderer renderer=pl_renderer_create(log,gpu);
    pl_tex out=reference_texture(gpu,8,1,NULL);
    struct pl_frame dst=reference_frame(out,8,1);
    dst.repr=pl_color_repr_rgb;
    dst.color=(struct pl_color_space){.primaries=PL_COLOR_PRIM_BT_709,
        .transfer=PL_COLOR_TRC_LINEAR,.hdr={.max_luma=203,.min_luma=PL_COLOR_HDR_BLACK}};
    const struct pl_render_params params={.color_map_params=&pl_color_map_default_params};
    float samples[8*4], actual[8*4], lut[PL_CB1_LUT_MAX*3];
    const unsigned sizes[]={2,3,257,PL_CB1_LUT_MAX};
    for (unsigned wide=0; wide<sizeof sizes/sizeof sizes[0]; wide++) {
        const unsigned size=sizes[wide];
        const float low=wide==1?.9901f:wide==3?.1f:0,
                    high=wide==1?.9902f:wide==3?.111f:1;
        for (unsigned i=0;i<size;i++) {
            lut[3*i]=i%2;
            lut[3*i+1]=1-i%2;
            lut[3*i+2]=i%2;
        }
        const float index[]={-1,0,.123456f,.54321f,1.23456f,1.98765f,(size-1)*.76543f,size};
        for (unsigned i=0;i<8;i++) {
            for (unsigned c=0;c<3;c++)
                samples[4*i+c]=i==7 && wide==3 ? high :
                    low + (index[i]+(i>1 && i<7 ? .137f*c:0))*(high-low)/(size-1);
            samples[4*i+3]=1;
        }
        pl_tex in=reference_texture(gpu,8,1,samples);
        struct pl_frame src=dst; src.planes[0].texture=in;
        struct pl_cb1_processing processing={.profile_id=18,.profile_revision=wide+1,
            .lut_count=size,.lut=lut,.lut_min={low,low,low},.lut_max={high,high,high}};
        const struct pl_cb1_luminance_curve curve={.processing=&processing};
        assert(pl_cb1_processing_valid(&processing));
        assert(pl_render_image_cb1_curve(renderer,&src,&dst,&params,&curve));
        reference_read(gpu,out,0,0,8,1,actual);
        for (unsigned i=0;i<8;i++) for (unsigned c=0;c<3;c++) {
            const float x=samples[4*i+c];
            // The fixture clips source/target signals to the representable range.
            const float expected=pl_cb1_processing_lut(&processing,c,fminf(1,fmaxf(0,x)));
            if (fabsf(actual[4*i+c]-expected)>2e-5f)
                fprintf(stderr,"LUT %u index=%f channel=%u want=%f got=%f\n",
                    size,index[i],c,expected,actual[4*i+c]);
            assert(fabsf(actual[4*i+c]-expected)<2e-5f);
        }
        pl_tex_destroy(gpu,&in);
    }
    pl_tex_destroy(gpu,&out);
    pl_renderer_destroy(&renderer);
}

// Exercise the common shader on the owner's representable ceiling and the
// adjacent *actual* sub-cap value, without any principal tone mapper or PQ encode.
static void check_linear_cap(pl_gpu gpu,pl_log log)
{
    pl_dispatch dp=pl_dispatch_create(log,gpu);
    pl_shader_obj state=NULL;
    pl_tex out=reference_texture(gpu,2,1,NULL);
    const double peaks[]={100,187.5,400,800,2500,120.25,2300.125,2484.752};
    static const float grid[]={.2f,.2f,.2f,.8f,.8f,.8f};
    for(unsigned t=0;t<sizeof peaks/sizeof peaks[0];t++){
        const struct dvbridge_policy policy={.tv={peaks[t],DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
        const float cap=cb1_hdr10_expert_linear_cap(&policy), below=nextafterf(cap,0);
        const float input[]={cap,below,0,1,below,cap,cap,1};
        const float low=nextafterf(1,0);
        const struct pl_cb1_processing p={.profile_id=29,.profile_revision=1,.lut_count=2,.lut=grid,
            .lut_min={low,low,low},.lut_max={1,1,1}};
        pl_tex in=reference_texture(gpu,2,1,input);
        pl_shader shader=pl_dispatch_begin(dp);
        assert(pl_shader_sample_nearest(shader,pl_sample_src(.tex=in)));
        assert(pl_shader_cb1_apply_processing_at_cap(shader,&state,&p,
            pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020),peaks[t],cap));
        assert(pl_dispatch_finish(dp,pl_dispatch_params(.shader=&shader,.target=out)));
        float actual[8];
        reference_read(gpu,out,0,0,2,1,actual);
        for(unsigned i=0;i<8;i++)if(i%4!=3){
            const float norm=(float)((double)input[i]/cap);
            const float expected=cap*pl_cb1_processing_lut(&p,i%4,norm);
            assert(norm==1 || input[i]<cap);
            if(fabsf(actual[i]-expected)>cap*2e-5f)
                fprintf(stderr,"CAP %f sample %u norm %.9f want %.9f got %.9f\n",
                    peaks[t],i,norm,expected/cap,actual[i]/cap);
            assert(fabsf(actual[i]-expected)<cap*2e-5f);
        }
        pl_tex_destroy(gpu,&in);
    }
    pl_tex_destroy(gpu,&out);
    pl_shader_obj_destroy(&state);
    pl_dispatch_destroy(&dp);
}

static void check_authored_cap(pl_gpu gpu,pl_log log)
{
    const struct dvbridge_policy policy={.tv={2500,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
    const float cap=cb1_hdr10_expert_linear_cap(&policy);
    const float input[]={cap,cap*.25f,cap*.25f,1,cap*.001f,cap*.0002f,cap*.0002f,1};
    const float grid[]={.2f,0,0,.8f,1,1};
    const struct pl_cb1_processing p={.profile_id=31,.profile_revision=1,.lut_count=2,.lut=grid,
        .lut_min={nextafterf(1,0),0,0},.lut_max={1,1,1}};
    const struct pl_cb1_luminance_curve authored={.revision=1,.count=3,
        .source={0,500,10000},.output={0,2000,2500}};
    const struct pl_tone_map_params tone={.function=&pl_tone_map_st2094_10,
        .constants={PL_TONE_MAP_CONSTANTS},.input_scaling=PL_HDR_PQ,.output_scaling=PL_HDR_PQ,
        .input_max=pq(10000),.output_max=pq(2500)};
    const struct pl_raw_primaries *primaries=pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020);
    pl_dispatch dp=pl_dispatch_create(log,gpu);
    pl_shader_obj state=NULL;
    pl_tex in=reference_texture(gpu,2,1,input),out=reference_texture(gpu,2,1,NULL);
    pl_shader shader=pl_dispatch_begin(dp);
    assert(pl_shader_sample_nearest(shader,pl_sample_src(.tex=in)));
    assert(pl_shader_cb1_display_curve_at_cap(shader,&state,&authored,&tone,primaries,cap));
    assert(pl_shader_cb1_apply_processing_at_cap(shader,&state,&p,primaries,2500,cap));
    assert(pl_dispatch_finish(dp,pl_dispatch_params(.shader=&shader,.target=out)));
    float actual[8];reference_read(gpu,out,0,0,2,1,actual);
    fprintf(stderr,"Authored + CLF cap %.9f sub-cap %.9f\n",actual[0]/cap,actual[4]/cap);
    assert(fabsf(actual[0]/cap-.8f)<2e-5f && fabsf(actual[4]/cap-.2f)<2e-5f);
    pl_tex_destroy(gpu,&in);pl_tex_destroy(gpu,&out);
    pl_shader_obj_destroy(&state);pl_dispatch_destroy(&dp);
}

static void check_calibration_generation(pl_gpu gpu)
{
    struct dvbridge_renderer *renderer=dvbridge_renderer_create(gpu);
    assert(renderer);
    const float input[]={.25f,.25f,.25f,1,.6f,.4f,.3f,1};
    const float a_lut[]={0,0,0,.1f,.2f,.3f,1,1,1};
    const float b_lut[]={0,0,0,.9f,.8f,.7f,1,1,1};
    pl_tex in=reference_texture(gpu,2,1,input), out=reference_texture(gpu,2,1,NULL);
    struct pl_frame source=reference_frame(in,2,1);
    source.repr=pl_color_repr_rgb;source.repr.alpha=PL_ALPHA_NONE;
    source.color=(struct pl_color_space){.primaries=PL_COLOR_PRIM_BT_709,
        .transfer=PL_COLOR_TRC_GAMMA24,.hdr={.max_luma=100}};
    const struct dvbridge_geometry g={2,1,0,0,2,1,2,1};
    struct dvbridge_identity id={1,1,41};
    const uint64_t saved_id=23,saved_revision=7;
    struct dvbridge_curve_config config={.revision=id.revision,
        .profile_id=saved_id,.profile_revision=saved_revision,
        .target_nits=100,.sdr_white_nits=100,.gamut=DVBRIDGE_GAMUT_BT709,
        .processing={.profile_id=saved_id,.profile_revision=id.revision,
            .lut_count=3,.lut=a_lut,.lut_max={1,1,1}}};
    float a[8], b[8], again[8];
    assert(dvbridge_render_curve(renderer,&config,&id,&source,g,out,false,false,16));
    reference_read(gpu,out,0,0,2,1,a);

    // Active calibration can change without writing the saved processing profile.
    ++id.revision; config.revision=id.revision;
    config.processing.profile_revision=id.revision;
    config.processing.lut=b_lut;
    assert(config.profile_id==saved_id && config.profile_revision==saved_revision);
    assert(dvbridge_render_curve(renderer,&config,&id,&source,g,out,false,false,16));
    reference_read(gpu,out,0,0,2,1,b);
    assert(fabsf(b[0]-a[0])>.05f);
    ++id.picture;
    assert(dvbridge_render_curve(renderer,&config,&id,&source,g,out,false,false,16));
    reference_read(gpu,out,0,0,2,1,again);
    assert(!memcmp(b,again,sizeof b));
    ++id.revision;config.revision=id.revision;config.processing.profile_revision=id.revision;
    config.processing.lut=a_lut;
    assert(dvbridge_render_curve(renderer,&config,&id,&source,g,out,false,false,16));
    reference_read(gpu,out,0,0,2,1,again);
    assert(!memcmp(a,again,sizeof a));
    dvbridge_renderer_destroy(renderer);
    pl_tex_destroy(gpu,&in);pl_tex_destroy(gpu,&out);
}

int main(void)
{
    struct reference_gpu context=reference_gpu_create();
    pl_gpu gpu=context.gl->gpu;
    check_imported_lut(gpu,context.log);
    check_linear_cap(gpu,context.log);
    check_authored_cap(gpu,context.log);
    const float data[]={.25f,.25f,.25f,1, .1f,.6f,.2f,1, .18f,.4f,.9f,1, .7f,.7f,.7f,1};
    float baseline[16], actual[16];
    pl_tex in=reference_texture(gpu,4,1,data), out=reference_texture(gpu,4,1,NULL);
    pl_renderer renderer=pl_renderer_create(context.log,gpu);
    struct pl_frame src=reference_frame(in,4,1), dst=reference_frame(out,4,1);
    src.repr=dst.repr=pl_color_repr_rgb;
    src.color=dst.color=(struct pl_color_space){.primaries=PL_COLOR_PRIM_BT_709,
        .transfer=PL_COLOR_TRC_LINEAR,.hdr={.max_luma=203,.min_luma=PL_COLOR_HDR_BLACK}};
    const struct pl_render_params params={.color_map_params=&pl_color_map_default_params,
        .info_callback=count};
    assert(pl_render_image(renderer,&src,&dst,&params));
    const unsigned raw_passes=passes;
    uint64_t raw_signatures[32]; memcpy(raw_signatures,signatures,raw_passes*sizeof signatures[0]);
    reference_read(gpu,out,0,0,4,1,baseline);
    struct pl_cb1_processing p={0};
    struct pl_cb1_luminance_curve curve={.processing=&p};
    passes=0;
    assert(pl_render_image_cb1_curve(renderer,&src,&dst,&params,&curve));
    reference_read(gpu,out,0,0,4,1,actual);
    assert(!memcmp(actual,baseline,sizeof actual) && passes==raw_passes);
    const enum pl_cb1_tweak dependents[]={PL_CB1_TWEAK_PIVOT,PL_CB1_TWEAK_SHADOW_HUE,
        PL_CB1_TWEAK_HIGHLIGHT_HUE,PL_CB1_TWEAK_HUE_PROTECTION};
    const float dependent_values[]={.6f,70,-85,1};
    for (unsigned i=0;i<4;i++) {
        p.mask |= PL_CB1_TWEAK_BIT(dependents[i]);
        p.values[dependents[i]]=dependent_values[i];
        passes=0;
        assert(pl_render_image_cb1_curve(renderer,&src,&dst,&params,&curve));
        reference_read(gpu,out,0,0,4,1,actual);
        assert(!memcmp(actual,baseline,sizeof actual) && passes==raw_passes);
        assert(!memcmp(raw_signatures,signatures,raw_passes*sizeof signatures[0]));
    }
    p=(struct pl_cb1_processing){0};
    const float lut[]={0,0,0,.3f,.5f,.7f,1,1,1};
    p.profile_id=9;p.profile_revision=1;
    p.mask=PL_CB1_TWEAK_BIT(PL_CB1_TWEAK_SATURATION) | PL_CB1_TWEAK_BIT(PL_CB1_TWEAK_HUE) |
           PL_CB1_TWEAK_BIT(PL_CB1_TWEAK_GAMMA);
    p.values[PL_CB1_TWEAK_SATURATION]=1.35f;
    p.values[PL_CB1_TWEAK_HUE]=40;
    p.values[PL_CB1_TWEAK_GAMMA]=1.25f;
    p.lut_count=3;p.lut=lut;
    for(unsigned c=0;c<3;c++)p.lut_max[c]=1;
    assert(pl_cb1_processing_valid(&p));
    passes=0;
    assert(pl_render_image_cb1_curve(renderer,&src,&dst,&params,&curve));
    reference_read(gpu,out,0,0,4,1,actual);
    assert(passes==raw_passes);
    const pl_matrix3x3 xyz=pl_get_rgb2xyz_matrix(pl_raw_primaries_get(PL_COLOR_PRIM_BT_709));
    for(unsigned i=0;i<4;i++) {
        float expected[3];
        memcpy(expected,&baseline[i*4],sizeof expected);
        pl_cb1_processing_color(&p,expected,xyz.m[1]);
        pl_cb1_processing_calibrate(&p,expected);
        for(unsigned c=0;c<3;c++) {
            assert(isfinite(actual[i*4+c]));
            assert(fabsf(expected[c]-actual[i*4+c])<.0015f);
        }
    }
    p=(struct pl_cb1_processing){.profile_id=9,.profile_revision=2,
        .mask=PL_CB1_TWEAK_BIT(PL_CB1_TWEAK_EXPOSURE)};
    p.values[PL_CB1_TWEAK_EXPOSURE]=1;
    assert(pl_render_image_cb1_curve(renderer,&src,&dst,&params,&curve));
    reference_read(gpu,out,0,0,4,1,actual);
    for(unsigned i=0;i<4;i+=3)
        assert(fabsf(actual[i*4]-pl_cb1_processing_luma(&p,baseline[i*4]))<.0015f);
    p=(struct pl_cb1_processing){.profile_id=9,.profile_revision=3,
        .quick={.black_nits=0,.white_nits=100,.peak_nits=203,
            .shadow_end_nits=100,.shadow_strength=.7,.highlight_start_nits=100,
            .highlight_strength=.5,.domain_nits=203}};
    assert(pl_cb1_processing_valid(&p));
    passes=0;
    assert(pl_render_image_cb1_curve(renderer,&src,&dst,&params,&curve));
    reference_read(gpu,out,0,0,4,1,actual);
    assert(memcmp(actual,baseline,sizeof actual) && passes==raw_passes);
    for(unsigned i=0;i<4;i+=3)
        assert(fabsf(actual[i*4]-pl_cb1_processing_luma(&p,baseline[i*4]))<.0015f);
    p=(struct pl_cb1_processing){0};
    assert(pl_render_image_cb1_curve(renderer,&src,&dst,&params,&curve));
    reference_read(gpu,out,0,0,4,1,actual);
    assert(!memcmp(actual,baseline,sizeof actual));
    pl_renderer_destroy(&renderer);
    pl_tex_destroy(gpu,&in);pl_tex_destroy(gpu,&out);
    check_mastering(gpu);
    check_calibration_generation(gpu);
    reference_gpu_destroy(&context);
    puts("COMPLETE same-pass managed processing pixels and bypass");
}