/* SPDX-License-Identifier: MIT */
#include "reference_test.h"
#include "dvbridge_metadata.h"
#include "hdr10_expert_fixture.h"
#include "cm4_reference.h"
#include "cb1_hdr10_expert.h"
#include <float.h>
#include <libplacebo/shaders/sampling.h>

static struct pl_frame ramp_frame(pl_gpu gpu,int w,int h,unsigned cb,unsigned cr,const unsigned ramp[8])
{
    struct pl_frame source={.num_planes=2,.crop={0,0,w,h}};
    source.color=pl_color_space_hdr10;
    source.repr=(struct pl_color_repr){.sys=PL_COLOR_SYSTEM_BT_2020_NC,.levels=PL_COLOR_LEVELS_FULL,
        .bits={.sample_depth=16,.color_depth=10,.bit_shift=6}};
    for(int p=0;p<2;p++){
        const int width=p?w/2:w,height=p?h/2:h,lanes=p?2:1;
        uint16_t *codes=malloc((size_t)width*height*lanes*sizeof(*codes));
        assert(codes);
        for(int i=0;i<width*height*lanes;i++)
            codes[i]=(p?(i%2?cr:cb):ramp[i%8])<<6;
        const pl_fmt fmt=pl_find_fmt(gpu,PL_FMT_UNORM,lanes,16,16,PL_FMT_CAP_SAMPLEABLE);
        assert(fmt);
        source.planes[p]=(struct pl_plane){.components=lanes,.component_mapping={p,2},.shift_x=p?-.5f:0,
            .texture=pl_tex_create(gpu,pl_tex_params(.w=width,.h=height,.format=fmt,.sampleable=true,.initial_data=codes))};
        assert(source.planes[p].texture);
        free(codes);
    }
    return source;
}

static struct pl_frame source_frame(pl_gpu gpu,int w,int h,bool asymmetric)
{
    const unsigned ramp[]={0,16,64,256,512,640,740,980};
    return ramp_frame(gpu,w,h,asymmetric?472:512,asymmetric?568:512,ramp);
}

static void free_source(pl_gpu gpu,struct pl_frame source)
{
    for(int p=0;p<source.num_planes;p++)pl_tex_destroy(gpu,&source.planes[p].texture);
}

static void check_native_inputs(pl_gpu gpu,struct dvbridge_renderer *renderer,
    const struct dvbridge_policy *policy,pl_tex output,pl_tex carrier)
{
    struct pl_frame source=source_frame(gpu,8,8,false);
    for(unsigned family=0;family<4;family++){
        source.color=pl_color_space_hdr10;
        source.repr.sys=PL_COLOR_SYSTEM_BT_2020_NC;
        if(family==0){
            source.color=pl_color_space_srgb;
            source.color.transfer=PL_COLOR_TRC_BT_1886;
            source.repr.sys=PL_COLOR_SYSTEM_BT_709;
        }else if(family==2){
            source.color.hdr.scene_max[0]=source.color.hdr.scene_max[1]=
                source.color.hdr.scene_max[2]=2500;
            source.color.hdr.scene_avg=150;
        }else if(family==3){
            source.color.transfer=PL_COLOR_TRC_HLG;
        }
        float row[32];
        assert(dvbridge_render_player_led_source(renderer,policy,&source,output,NULL));
        reference_read(gpu,output,0,0,8,1,row);
        for(unsigned x=0;x<8;x++)
            for(unsigned c=0;c<3;c++)
                assert(isfinite(row[4*x+c]) && row[4*x+c]>=0 && row[4*x+c]<=1);
        assert(row[28]>row[16] && row[16]>row[0]);
        if(!family)assert(row[28]*policy->tv.peak_nits<210);
        const struct dvbridge_identity scope_id={91,family*2+1,policy->revision};
        struct dvbridge_identity measured={0};
        uint32_t scopes[PL_CB1_SCOPE_WORDS];
        assert(dvbridge_renderer_begin_studio_analyzer(renderer,&scope_id));
        assert(dvbridge_render_player_led_source(renderer,policy,&source,output,NULL));
        assert(dvbridge_renderer_finish_studio_analyzer(renderer,true));
        glFinish();
        assert(dvbridge_renderer_read_studio_analyzer(renderer,&measured,scopes,PL_CB1_SCOPE_WORDS));
        assert(dvbridge_identity_equal(&scope_id,&measured));
        unsigned in=0,out=0;
        for(unsigned i=0;i<PL_CB1_SCOPE_PIXELS;i++){
            in+=scopes[768+i]!=0;
            out+=scopes[768+PL_CB1_SCOPE_PIXELS+i]!=0;
        }
        fprintf(stderr,"LLDV source family %u: input %u, output %u\n",family,in,out);
        assert(in>0 && out==in);
        float analyzed[32];
        reference_read(gpu,output,0,0,8,1,analyzed);
        assert(!memcmp(row,analyzed,sizeof(row)));
        const struct pl_raw_primaries primaries=cb1_display_primaries(policy);
        const pl_matrix3x3 xyz=pl_get_rgb2xyz_matrix(&primaries);
        float measured_peak=0, expected_peak=0;
        for(unsigned i=0;i<PL_CB1_SCOPE_PIXELS;i++){
            uint32_t bits=scopes[768+PL_CB1_SCOPE_PIXELS+i];
            if(bits){
                float nits;
                --bits;
                memcpy(&nits,&bits,sizeof(nits));
                measured_peak=fmaxf(measured_peak,nits);
            }
        }
        for(unsigned x=0;x<8;x++)
            expected_peak=fmaxf(expected_peak,policy->tv.peak_nits*
                (row[4*x]*xyz.m[1][0]+row[4*x+1]*xyz.m[1][1]+row[4*x+2]*xyz.m[1][2]));
        assert(fabsf(measured_peak-expected_peak)<.1f);
        assert(dvbridge_pack_player_led_422(renderer,policy,output,carrier,10,false));
        assert(dvbridge_pack_player_led_422(renderer,policy,output,carrier,12,false));
        struct dvbridge_curve_config profile={.revision=policy->revision,.profile_id=1,
            .profile_revision=1,.source_hdr=family!=0,.output_hdr10=true,.conversion_preset=!family,
            .target_nits=policy->tv.peak_nits,.sdr_white_nits=203,.gamut=policy->tv.gamut,
            .black_nits=policy->expert_black_nits,
            .hdr_mapping={.mode=family ? PL_CB1_BASE_DYNAMIC_EXPANSION : PL_CB1_BASE_SDR_EXPANSION,
                .target_peak=600,.expansion_start=family?.1f:0,
                .dynamic={.strength=family?1:0,.fallback_peak=family?1000:0,
                    .adaptation_speed=family?1:0,.limit_highlights=family!=0}}
        };
        assert(dvbridge_curve_controls_validate(&profile));
        assert(dvbridge_render_player_led_source_curve(renderer,policy,&source,output,NULL,&profile,1,family));
        float mapped[32];
        reference_read(gpu,output,0,0,8,1,mapped);
        assert(memcmp(row,mapped,sizeof(row)));
        struct dvbridge_identity profile_scope=scope_id;
        ++profile_scope.picture;
        assert(dvbridge_renderer_begin_studio_analyzer(renderer,&profile_scope));
        assert(dvbridge_render_player_led_source_curve(renderer,policy,&source,output,NULL,&profile,1,family));
        assert(dvbridge_renderer_finish_studio_analyzer(renderer,true));
        glFinish();
        assert(dvbridge_renderer_read_studio_analyzer(renderer,&measured,scopes,PL_CB1_SCOPE_WORDS));
        assert(dvbridge_identity_equal(&profile_scope,&measured));
        in=out=0;
        for(unsigned i=0;i<PL_CB1_SCOPE_PIXELS;i++){
            in+=scopes[768+i]!=0;
            out+=scopes[768+PL_CB1_SCOPE_PIXELS+i]!=0;
        }
        assert(in>0 && out==in);
        reference_read(gpu,output,0,0,8,1,analyzed);
        if(!family)assert(!memcmp(mapped,analyzed,sizeof(mapped)));
        if(!family){
            const float light=mapped[28]*policy->tv.peak_nits;
            const float input=100*powf(980.0f/1023,2.4f);
            const float expected=pl_cb1_hdr_mapping_sample(profile.hdr_mapping,input);
            if(fabsf(light-expected)>15)
                fprintf(stderr,"SDR expansion: %.1f nits (reference %.1f)\n",light,expected);
            assert(fabsf(light-expected)<=15);
            struct dvbridge_policy display=*policy;
            display.expert_black_nits=.005f;
            profile.black_nits=display.expert_black_nits;
            profile.hdr_mapping=(struct pl_cb1_hdr_mapping){.mode=PL_CB1_BASE_IDENTITY,
                .target_peak=600};
            profile.processing.quick=(struct pl_cb1_quick_tone){.white_nits=100,.peak_nits=profile.target_nits,
                .domain_nits=profile.target_nits,.shadow_end_nits=25,.shadow_strength=0.4f};
            dvbridge_renderer_reset(renderer);
            assert(dvbridge_render_player_led_source_curve(renderer,&display,&source,output,NULL,&profile,1,1));
            profile.black_nits=.01f;
            assert(!dvbridge_render_player_led_source_curve(renderer,&display,&source,output,NULL,&profile,1,1));
            assert(dvbridge_render_player_led_source(renderer,policy,&source,output,NULL));
        }
        assert(dvbridge_pack_player_led_422(renderer,policy,output,carrier,12,false));
        assert(dvbridge_render_player_led_source(renderer,policy,&source,output,NULL));
        reference_read(gpu,output,0,0,8,1,mapped);
        assert(!memcmp(row,mapped,sizeof(row)));

    }
    struct dvbridge_policy missing=*policy;
    missing.lldv_edid_generation=0;
    assert(!dvbridge_render_player_led_source(renderer,&missing,&source,output,NULL));
    free_source(gpu,source);
}

static void check_post_trim_gain(pl_gpu gpu,struct dvbridge_renderer *r,const struct pl_frame *source,
    const struct dvbridge_policy *policy, AVDOVIMetadata *meta,size_t bytes,pl_tex output,
    const struct dvbridge_curve_config *curve)
{
    const struct pl_raw_primaries primaries=cb1_display_primaries(policy);
    const pl_matrix3x3 xyz=pl_get_rgb2xyz_matrix(&primaries);
    const float peak=curve->target_nits;
    float a[32],b[32], with_gui[32];
    struct dvbridge_creative_plan original,adjusted;
    av_dovi_get_ext(meta,0)->l1.max_pq=3650;
    *av_dovi_get_ext(meta,1)=player_led_l3();
    AVDOVIDmData *l8=av_dovi_get_ext(meta,2);
    *l8=player_led_l8(3072,2048);
    l8->l8.ms_weight=2048;
    l8->dvbridge_original_bytes[8]=8;
    meta->num_ext_blocks=3;
    assert(dvbridge_render_player_led(r,policy,source,meta,bytes,1,NAN,output,&original)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,1,a);
    assert(original.l8_coverage.applied==1);
    assert(dvbridge_render_player_led_curve(r,policy,source,meta,bytes,1,NAN,output,&adjusted,curve)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,1,b);
    assert(adjusted.l8_coverage.applied==original.l8_coverage.applied &&
           adjusted.source_hash==original.source_hash && adjusted.policy.lldv_edid_version==2);

    struct cb1_hdr10_expert_plan scene;
    struct dvbridge_cm4_coefficients cm4;
    assert(cb1_player_led_prepare(&scene,&cm4,policy,meta,bytes,false));
    struct pl_tone_map_params reference=scene.tone;
    reference.hdr=(struct pl_hdr_metadata){0};
    reference.function=&pl_tone_map_st2094_10;
    reference.input_min=reference.input_avg=0;
    reference.input_avg_present=false;
    reference.input_max=1;
    const float knot=pl_hdr_rescale(PL_HDR_PQ,PL_HDR_NITS,
        pl_tone_map_sample(pl_hdr_rescale(PL_HDR_NITS,PL_HDR_PQ,200),&reference));
    const float floor=policy->expert_black_nits;
    for(unsigned i=1;i<8;i++){
        float before=0, after=0;
        for(unsigned c=0;c<3;c++){
            before+=a[4*i+c]*xyz.m[1][c]*peak;
            after +=b[4*i+c]*xyz.m[1][c]*peak;
        }
        const float expected=before<knot ? 80*(before-floor)/(knot-floor)
                                        : 80+920*(before-knot)/(1000-knot);
        // The final peak protection can cap a common gain on saturated inputs.
        const float headroom=before/fmaxf(fmaxf(a[4*i],a[4*i+1]),a[4*i+2]);
        const float limited=fminf(headroom,fmaxf(floor,expected));
        if(fabsf(after-limited)>.2f)
            fprintf(stderr,"CM4 sample %u before %.5f after %.5f expected %.5f\n",i,before,after,limited);
        assert(fabsf(after-limited)<.2f);
    }

    uint8_t swatch[8*8*4]={0};
    for(unsigned y=0;y<8;y++)for(unsigned c=0;c<4;c++)swatch[(y*8+4)*4+c]=255;
    const float endpoints[]={0,1};
    const struct dvbridge_native_overlay gui={
        .texture=pl_tex_create(gpu,pl_tex_params(.w=8,.h=8,.format=pl_find_named_fmt(gpu,"rgba8"),
                                                  .sampleable=true,.initial_data=swatch)),
        .degamma=pl_tex_create(gpu,pl_tex_params(.w=2,.h=1,.format=pl_find_fmt(gpu,PL_FMT_FLOAT,1,16,32,PL_FMT_CAP_SAMPLEABLE|PL_FMT_CAP_LINEAR),
                                                  .sampleable=true,.initial_data=endpoints)),
    };
    assert(gui.texture && gui.degamma);
    assert(dvbridge_render_player_led_gui_curve(r,policy,source,meta,bytes,1,NAN,output,
        &gui,&adjusted,curve)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,1,with_gui);
    float stock_gui[32];
    assert(dvbridge_render_player_led_gui(r,policy,source,meta,bytes,1,NAN,output,&gui,NULL)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,1,stock_gui);
    assert(stock_gui[16]>.1f && stock_gui[16]!=a[16]);
    for(unsigned x=0;x<8;x++)for(unsigned c=0;c<3;c++){
        const float expected=x==4 ? stock_gui[4*x+c] : b[4*x+c];
        assert(fabsf(with_gui[4*x+c]-expected)<1e-5f);
    }
    assert(dvbridge_render_player_led_curve(r,policy,source,meta,bytes,1,NAN,output,&adjusted,curve)==CB1_MASTER_READY);
    pl_tex movie_gui=gui.texture, degamma=gui.degamma;
    pl_tex_destroy(gpu,&movie_gui);
    pl_tex_destroy(gpu,&degamma);
}

static void read_pack_row(pl_gpu gpu, pl_tex tex, int y, uint8_t row[32])
{
    GLuint fbo=0;
    pl_opengl_unwrap(gpu,tex,NULL,NULL,&fbo);
    assert(fbo);
    glBindFramebuffer(GL_FRAMEBUFFER,fbo);
    glReadPixels(0,y,8,1,GL_RGBA,GL_UNSIGNED_BYTE,row);
    assert(glGetError()==GL_NO_ERROR);
    glBindFramebuffer(GL_FRAMEBUFFER,0);
}

static void read_pack(pl_gpu gpu, pl_tex tex, uint8_t row[32])
{
    read_pack_row(gpu,tex,0,row);
}

/* The EDID test target is BT.2020. Decode packed bytes independently
 * and check the full 4:2:2 filter on a non-neutral, asymmetric P010 vector. */
static double wire_pq(double light, double peak)
{
    const double x=pow(fmin(1,fmax(0,light))*peak/10000,2610.0/16384);
    return pow((3424.0/4096+(2413.0/128)*x)/(1+(2392.0/128)*x),2523.0/32);
}

static double wire_nits(double pq)
{
    const double x=pow(pq,32.0/2523);
    return 10000*pow(fmax(0,x-3424.0/4096)/(2413.0/128-2392.0/128*x),16384.0/2610);
}

/* The neutral Clip input uses the fixture's RPU matrix. Locate the knots
 * independently on the fixed ST 2094-10 reference, then interpolate nits. */
static double profile_segment_nits(const struct dvbridge_curve_config *curve,unsigned y10)
{
    const double black=curve->black_nits,peak=curve->target_nits;
    const double light=fmax(black,wire_nits((y10-64)*9574.0/(8192*1024)));
    const double low=black?wire_pq(1,black):0;
    const double x=wire_nits(.4),y=wire_nits(.6*.4+.4*(.6*low+.4*wire_pq(1,peak)));
    const double a=(y-black)*(10000-x)/(x*(peak-y));
    double left=black,base=black;
    for(unsigned i=1;i<curve->num_points;i++){
        const double s=curve->points[i].source_nits;
        const double right=black+(peak-black)*a*s/(10000+(a-1)*s);
        const double top=fmax(black,curve->points[i].output_nits);
        if(light<=right)
            return base+(top-base)*(light-left)/(right-left);
        left=right;
        base=top;
    }
    return base;
}

static AVDOVIMetadata *canonical_fixture(size_t *bytes)
{
    AVDOVIMetadata *meta=expert_fixture(bytes,false);
    meta->num_ext_blocks=1;
    av_dovi_get_header(meta)->vdr_rpu_profile=1;
    AVDOVIColorMetadata *c=av_dovi_get_color(meta);
    c->signal_bit_depth=12;
    c->signal_full_range_flag=1;
    for(int i=0;i<9;i++){
        c->ycc_to_rgb_matrix[i]=(AVRational){dvbridge_output_ycc[i],8192};
        c->rgb_to_lms_matrix[i]=(AVRational){dvbridge_output_lms[i],16384};
    }
    for(int i=0;i<3;i++)c->ycc_to_rgb_offset[i]=(AVRational){1,i?2:16};
    assert(dvbridge_dv_source_matches_output(meta));
    return meta;
}

static void check_player_led_domains(pl_gpu gpu,struct dvbridge_renderer *r,
                                     struct dvbridge_policy p,pl_tex output,pl_tex carrier)
{
    size_t bytes;
    AVDOVIMetadata *m=canonical_fixture(&bytes);
    av_dovi_get_color(m)->source_max_pq=3696;
    struct dvbridge_identity id={123,0,p.revision};
    enum { CHROMA, L2_WHITE, REJECT, RECOVER, STEEP_BLACK, STEEP_WHITE, FLAT_BLACK,
           LCD_KNEE, OLED_KNEE, PLATEAU, LIFT, OFFSET, LIMITED, DARK_KNOT };
    for(int test=CHROMA;test<=DARK_KNOT;test++){
        /* A 4:2:0 average of Cb 512 and 820 drives B' above 1 on the
         * bright sample. Both original 4:4:4 colours fit below 1000 nits. */
        const unsigned edge[]={721,150,721,150,150,721,150,721};
        const unsigned ramp[]={64,99,171,256,380,512,786,940};
        const unsigned last=test==LCD_KNEE?258:test==OLED_KNEE?136:test==LIMITED?940:71;
        const unsigned shadow[]={64,65,66,67,68,69,last-1,last};
        const bool segment=test>=LCD_KNEE;
        struct pl_frame src=ramp_frame(gpu,8,8,test==CHROMA?666:512,512,
                                       test==CHROMA?edge:segment?shadow:ramp);
        src.repr.levels=PL_COLOR_LEVELS_LIMITED;
        *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,
            .l1={0,test==CHROMA?3100:test==L2_WHITE?3696:test==DARK_KNOT?2600:3000,1500}};
        m->num_ext_blocks=test==L2_WHITE?2:1;
        p.tv.peak_nits=test==STEEP_WHITE?2723:test==DARK_KNOT?600:1000;
        p.expert_black_nits=test==FLAT_BLACK?.283:test==STEEP_BLACK?.1493:test>=REJECT?.5:.005;
        if(segment)p.expert_black_nits=test==LCD_KNEE?.005:0;
        id.revision=++p.revision;
        struct dvbridge_curve_config curve={.revision=p.revision,.source_hdr=true,
            .output_hdr10=true,.target_nits=p.tv.peak_nits,.sdr_white_nits=203,.black_nits=p.expert_black_nits,
            .num_points=3,.points={{0,0},{200,80},{10000,800}}};
        if(test==L2_WHITE){
            AVDOVIDmData *l2=av_dovi_get_ext(m,1);
            assert(l2->level==2);
            l2->l2.trim_chroma_weight=l2->l2.trim_saturation_gain=3072;
        }else if(test==FLAT_BLACK){
            curve.num_points=2;
            curve.points[1]=(struct dvbridge_curve_point){10000,0};
        }else if(test==STEEP_BLACK || test==STEEP_WHITE){
            curve.points[1]=test==STEEP_BLACK?(struct dvbridge_curve_point){.004,1.5}:
                (struct dvbridge_curve_point){9800,1700};
            curve.points[2].output_nits=p.tv.peak_nits;
        }else if(test==LIFT || test==OFFSET){
            curve.num_points=0;
            curve.processing.quick=(struct pl_cb1_quick_tone){
                .white_nits=203,.peak_nits=1000,.domain_nits=1000,.range_count=1};
            if(test==OFFSET)
                *av_dovi_get_ext(m,m->num_ext_blocks++)=(AVDOVIDmData){.level=5,.l5={.right_offset=2}};
            curve.processing.quick.ranges[0]=test==LIFT?
                (struct pl_cb1_tonal_range){.kind=PL_CB1_TONAL_SHADOW_LIFT,.left=2,.parameter=.1f}:
                (struct pl_cb1_tonal_range){.kind=PL_CB1_TONAL_OFFSET,.gain_stops=.1f};
        }else if(test==LIMITED){
            curve.num_points=0;
            curve.hdr_mapping=(struct pl_cb1_hdr_mapping){
                .mode=PL_CB1_BASE_DYNAMIC_EXPANSION,.target_peak=500,.expansion_start=.1f,
                .dynamic={.strength=1,.fallback_peak=4000,.adaptation_speed=1,.limit_highlights=true}};
            curve.processing.mask=PL_CB1_TWEAK_BIT(PL_CB1_TWEAK_EXPOSURE)|PL_CB1_TWEAK_BIT(PL_CB1_TWEAK_GAMMA);
            curve.processing.values[PL_CB1_TWEAK_EXPOSURE]=.25f;
            curve.processing.values[PL_CB1_TWEAK_GAMMA]=.9f;
        }else if(test==DARK_KNOT){
            curve.points[1]=(struct dvbridge_curve_point){.00009f,.000045f};
            curve.points[2].output_nits=600;
            curve.processing.mask=PL_CB1_TWEAK_BIT(PL_CB1_TWEAK_GAMMA);
            curve.processing.values[PL_CB1_TWEAK_GAMMA]=2;
        }else if(segment){
            /* Sample immediately above a black plateau and across a flat
             * interior segment whose gain varies rapidly near zero. */
            const float knee=test==LCD_KNEE?5:.3f;
            curve.num_points=4;
            curve.points[1]=test==PLATEAU?(struct dvbridge_curve_point){.00002f,1}:
                (struct dvbridge_curve_point){knee,0};
            curve.points[2]=test==PLATEAU?(struct dvbridge_curve_point){1,1}:
                (struct dvbridge_curve_point){2*knee,2*knee};
            curve.points[3]=(struct dvbridge_curve_point){10000,1000};
        }else if(test>=REJECT){
            /* Reject sub-cell spacing, then reuse the very same hooks
             * with two resolvable knots above the 0.5 nit floor. */
            curve.num_points=4;
            curve.points[1]=(struct dvbridge_curve_point){4000,850};
            curve.points[2]=(struct dvbridge_curve_point){test==REJECT?4001:4052,855};
            curve.points[3]=(struct dvbridge_curve_point){10000,1000};
        }
        if(test>=LIFT){
            curve.gamut=p.tv.gamut;
            curve.profile_id=curve.processing.profile_id=1;
            curve.profile_revision=curve.processing.profile_revision=p.revision;
            assert(dvbridge_curve_controls_validate(&curve));
        }
        const struct dvbridge_curve_config *profile=test==CHROMA?NULL:&curve;
        for(int dv=0;dv<=1;dv++)
        for(int bits=10;bits<=12;bits+=2){
            p.mode=dv?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT;
            struct dvbridge_identity studio={123,1+id.picture,p.revision};
            if(test==OFFSET)dvbridge_renderer_begin_studio_peak(r,&studio);
            if(dv){
                enum cb1_master_status status=dvbridge_render_player_led_curve(
                    r,&p,&src,m,bytes,1,NAN,output,NULL,profile);
                if(test==REJECT){assert(status==CB1_MASTER_FAILED);continue;}
                assert(status==CB1_MASTER_READY);
                assert(dvbridge_pack_player_led_422(r,&p,output,carrier,bits,false));
            }else{
                p.expert_output_bits=bits;
                p.expert_output_limited=true;
                id.picture++;
                bool ok=dvbridge_render_hdr10_policy_rgb_curve(r,&p,&id,&src,m,bytes,1,1,
                    (struct dvbridge_geometry){8,8,0,0,8,8,8,8},profile);
                if(test==REJECT){assert(!ok);continue;}
                assert(ok && dvbridge_render_hdr10_policy_pack422_depth(r,carrier,bits));
                assert(dvbridge_render_policy_commit(r,&id,carrier));
            }
            uint8_t row[32];
            read_pack(gpu,carrier,row);
            if(test==OFFSET){
                float measured;
                glFinish();
                assert(dvbridge_renderer_read_studio_output_peak(r,&studio,&measured));
                assert(fabsf(measured-.1f)<.001f);
                dvbridge_renderer_begin_studio_peak(r,NULL);
            }
            const int step=1<<(12-bits);
            const double white=3504*wire_pq(1,test==L2_WHITE?800:p.tv.peak_nits)/step;
            const double black=3504*wire_pq(1,p.expert_black_nits)/step;
            for(int i=0;i<8;i++){
                const uint8_t *v=row+4*i;
                const int y=(v[1]<<4)|(v[2]&15),c=(v[0]<<4)|(v[2]>>4);
                assert(!(y%step || c%step) && v[3]==255);
                if(test==CHROMA){
                    if(edge[i]==721)assert(y==(bits==10?639*4:2558));
                }else{
                    assert(c==2048);
                    if(test==LIFT || test==OFFSET){
                        if(i<2)assert(y==256+step*lround(3504*wire_pq(1,.1)/step));
                        if(test==OFFSET && i>=6)assert(y==256);
                    }else if(test==LIMITED){
                        /* Limit after exposure, before gamma on the 1,000 nit domain. */
                        if(i==7)assert(y==256+step*lround(3504*wire_pq(pow(.5,1/.9),1000)/step));
                    }else if(test==DARK_KNOT){
                        if(i==1)assert(y==(bits==10?131*4:523));
                    }else if(segment){
                        const double light=profile_segment_nits(&curve,shadow[i]);
                        assert(y==256+step*lround(3504*wire_pq(1,light)/step));
                    }else if(test==FLAT_BLACK || (test==STEEP_BLACK && i<2))
                        assert(y==256+step*lround(black));
                    else if(i==7)
                        assert(y==256+step*(!dv && test!=L2_WHITE?floor(white):round(white)));
                }
            }
        }
        free_source(gpu,src);
    }
    av_free(m);
}

static void check_pack_codes(const float rgb[32],const uint8_t row[32],
    unsigned bits,const struct dvbridge_policy *policy,bool exact);

enum spatial_case { EDGE, BOUNDED, UNBOUNDED, BILINEAR, PADDED, P3_LOBE };
static const float p3_lobe[4]={-.0103f,.1103f,0,1};
struct spatial_probe {
    pl_gpu gpu;
    pl_tex texture;
    unsigned calls;
    enum spatial_case test;
    const float *converted;
};

static bool scale_display(void *priv,const struct pl_frame *src,const struct pl_frame *dst,
                          struct pl_frame *out,enum dvbridge_spatial_domain domain)
{
    struct spatial_probe *probe=priv;
    assert(domain==(probe->converted?DVBRIDGE_SPATIAL_COLOR:DVBRIDGE_SPATIAL_DISPLAY_LINEAR));
    assert(src->color.transfer==PL_COLOR_TRC_LINEAR);
    assert(src->planes[0].texture->params.format->component_depth[0]==32);
    if(probe->test==BILINEAR || probe->test==PADDED){
        *out=*src;
        probe->calls++;
        return true;
    }
    GLuint from,to;
    pl_opengl_unwrap(probe->gpu,src->planes[0].texture,NULL,NULL,&from);
    pl_opengl_unwrap(probe->gpu,probe->texture,NULL,NULL,&to);
    assert(from && to);
    glBindFramebuffer(GL_READ_FRAMEBUFFER,from);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER,to);
    glBlitFramebuffer(0,0,8,8,0,0,16,16,GL_COLOR_BUFFER_BIT,GL_LINEAR);
    if(probe->converted){
        glClearBufferfv(GL_COLOR,0,probe->converted);
    }else if(probe->test==BOUNDED || probe->test==UNBOUNDED){
        /* A negative lobe can reconstruct a peak above the profile limit. */
        glClearBufferfv(GL_COLOR,0,(const float[]){.6f,.6f,.6f,1});
    }else if(probe->test==P3_LOBE){
        assert(src->color.primaries==PL_COLOR_PRIM_DISPLAY_P3);
        glClearBufferfv(GL_COLOR,0,p3_lobe);
    }
    glBindFramebuffer(GL_FRAMEBUFFER,0);
    assert(glGetError()==GL_NO_ERROR);
    *out=*src;
    out->crop=dst->crop;
    out->planes[0].texture=probe->texture;
    probe->calls++;
    return true;
}

static void check_spatial_light(pl_gpu gpu,struct dvbridge_renderer *r,
                                struct dvbridge_policy p,pl_tex output)
{
    size_t bytes;
    AVDOVIMetadata *m=canonical_fixture(&bytes);
    av_dovi_get_color(m)->source_min_pq=0;
    av_dovi_get_color(m)->source_max_pq=3696;
    *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={0,3000,1500}};
    *av_dovi_get_ext(m,1)=(AVDOVIDmData){.level=5,.l5={.top_offset=2}};
    m->num_ext_blocks=2;
    const unsigned edge[]={64,64,64,64,509,509,509,509};
    struct pl_frame src=ramp_frame(gpu,8,8,512,512,edge);
    src.repr.levels=PL_COLOR_LEVELS_LIMITED;
    struct spatial_probe probe={.gpu=gpu,.texture=reference_texture(gpu,16,16,NULL)};
    pl_tex fitted=NULL,carrier=pl_tex_create(gpu,pl_tex_params(.w=16,.h=16,.renderable=true,
        .format=pl_find_fmt(gpu,PL_FMT_UNORM,4,8,8,PL_FMT_CAP_RENDERABLE)));
    assert(carrier);
    dvbridge_renderer_set_spatial_fit(r,scale_display,&probe);
    p.expert_black_nits=0;
    /* A boundary through pixel centre y=2.5 belongs to the active picture,
     * even if the scanout target has an inverted origin. */
    probe.test=BILINEAR;
    p.mode=DVBRIDGE_MODE_HDR10_EXPERT;
    p.expert_output_limited=true;
    const struct dvbridge_geometry half={8,8,0,0,16,16,16,16,{0,1.375f,8,5.375f}};
    pl_tex scanout=reference_texture(gpu,16,16,NULL);
    for(unsigned bits=10;bits<=12;bits+=2){
        p.expert_output_bits=bits;
        p.revision++;
        float boundary[2][4];
        for(unsigned flip=0;flip<2;flip++){
            struct dvbridge_identity id={123,probe.calls+1,p.revision};
            assert(dvbridge_render_hdr10_policy_direct(r,&p,&id,&src,m,bytes,1,1,
                half,scanout,flip,true,bits));
            reference_read(gpu,scanout,14,flip?13:2,1,1,boundary[flip]);
            assert(dvbridge_render_policy_commit(r,&id,scanout));
        }
        assert(boundary[0][0]>.4f && !memcmp(boundary[0],boundary[1],3*sizeof(float)));
    }
    pl_tex_destroy(gpu,&scanout);
    for(enum spatial_case test=EDGE;test<=P3_LOBE;test++){
        struct dvbridge_geometry g={8,8,0,0,16,16,16,16};
        if(test==PADDED){
            g.y=1;g.height=14;
            g.crop[0]=.25f;g.crop[2]=7.75f;g.crop[3]=8;
        }
        probe.test=test;
        m->num_ext_blocks=test==UNBOUNDED || test==P3_LOBE?1:2;
        if(test==P3_LOBE){
            p.tv.gamut=DVBRIDGE_GAMUT_P3_D65;
            memcpy(p.lldv_primaries,(double[]){.68,.32,.265,.69,.15,.06},sizeof(p.lldv_primaries));
        }
        p.revision++;
        struct dvbridge_curve_config curve={.revision=p.revision,.source_hdr=true,.output_hdr10=true,
            .target_nits=1000,.sdr_white_nits=203,.gamut=p.tv.gamut,.profile_id=1,.profile_revision=p.revision,
            .processing={.profile_id=1,.profile_revision=p.revision},
            .hdr_mapping={.mode=PL_CB1_BASE_DYNAMIC_EXPANSION,.target_peak=500,.expansion_start=.1f,
                .dynamic={.strength=1,.fallback_peak=4000,.adaptation_speed=1,.limit_highlights=test==BOUNDED}}};
        const struct dvbridge_curve_config *profile=test==BOUNDED || test==UNBOUNDED?&curve:NULL;
        for(unsigned dv=0;dv<2;dv++)
        for(unsigned bits=10;bits<=12;bits+=2){
            p.mode=dv?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT;
            p.expert_output_bits=dv?0:bits;
            p.expert_output_limited=!dv;
            const unsigned previous=probe.calls;
            if(dv){
                assert(dvbridge_render_player_led_frame(r,&p,&src,m,bytes,1,1,output,NULL,
                    NULL,NULL,NULL,profile,&g)==CB1_MASTER_READY);
                pl_tex result=dvbridge_fit_player_led_frame(r,output,&fitted,g,m,bytes,&p,profile);
                assert(result && dvbridge_pack_player_led_422(r,&p,result,carrier,bits,true));
            }else{
                struct dvbridge_identity id={123,previous+1,p.revision};
                assert(dvbridge_render_hdr10_policy_rgb_curve(r,&p,&id,&src,m,bytes,1,1,g,profile));
                assert(dvbridge_render_hdr10_policy_pack422_depth(r,carrier,bits));
                assert(dvbridge_render_policy_commit(r,&id,carrier));
            }
            assert(probe.calls==previous+1);
            uint8_t row[32];
            read_pack_row(gpu,carrier,7,row);
            if(test==P3_LOBE){
                /* A red-to-green transition can have a negative red lobe
                 * in P3 while all three BT.2020 channels remain positive. */
                float rgb[32];
                for(int x=0;x<8;x++)memcpy(rgb+4*x,p3_lobe,sizeof(p3_lobe));
                check_pack_codes(rgb,row,bits,&p,true);
                continue;
            }
            int step=1<<(12-bits);
            int y=(row[29]<<4)|(row[30]&15);
            /* The fractional crop puts x=7.5 exactly 17/64 into the edge. */
            if(test==PADDED)assert(y==(bits==10?398*4:1594));
            else if(!profile)assert(y==(bits==10?394*4:1575));
            else assert(y==256+step*lround(3504*wire_pq(1,test==BOUNDED?500:600)/step));
            read_pack_row(gpu,carrier,12,row);
            assert(((row[29]<<4)|(row[30]&15))==(test==UNBOUNDED?y:256));
        }
    }
    /* A converted picture has no RPU. This P3 red exceeds 500 in display RGB
     * but fits in the BT.2020 space of the dynamic profile. */
    const float plateau[]={.600585938f,.186645508f,.208374009f,1};
    const float lobe[]={.6f,.6f,.6f,1};
    p.mode=DVBRIDGE_MODE_PLAYER_LED;
    p.tv.gamut=DVBRIDGE_GAMUT_BT2020;
    memcpy(p.lldv_primaries,(double[]){.68,.32,.265,.69,.15,.06},sizeof(p.lldv_primaries));
    const struct dvbridge_geometry g={8,8,0,0,16,16,16,16};
    src.color=pl_color_space_hdr10;
    src.repr.sys=PL_COLOR_SYSTEM_BT_2020_NC;
    enum { FREE_LOBE, CAPPED_LOBE, P3_RED, CLIPPED_GREEN };
    for(unsigned hlg=0;hlg<2;hlg++)
    for(unsigned test=FREE_LOBE;test<=CLIPPED_GREEN;test++){
        src.color.transfer=hlg?PL_COLOR_TRC_HLG:PL_COLOR_TRC_PQ;
        const float green[]={0,1,0,0,1,0};
        float projected[4];
        p.revision++;
        struct dvbridge_curve_config curve={.revision=p.revision,.source_hdr=true,.output_hdr10=true,
            .target_nits=1000,.sdr_white_nits=203,.gamut=p.tv.gamut,.profile_id=1,.profile_revision=p.revision,
            .processing={.profile_id=1,.profile_revision=p.revision},
            .hdr_mapping={.mode=PL_CB1_BASE_DYNAMIC_EXPANSION,.target_peak=500,.expansion_start=.1f,
                .dynamic={.strength=1,.fallback_peak=4000,.adaptation_speed=1,.limit_highlights=test!=FREE_LOBE}}};
        if(test==CLIPPED_GREEN){
            curve.processing.lut=green;
            curve.processing.lut_count=2;
            for(int i=0;i<3;i++)curve.processing.lut_max[i]=1;
        }
        assert(dvbridge_render_player_led_source_curve(r,&p,&src,output,NULL,&curve,1,1));
        if(test==CLIPPED_GREEN){
            /* Clipping the negative P3 channels can push BT.2020 green back
             * above the limit, even with no resampling at all. */
            reference_read(gpu,output,4,4,1,1,projected);
            const struct pl_raw_primaries prim=cb1_display_primaries(&p);
            const pl_matrix3x3 matrix=pl_get_color_mapping_matrix(&prim,
                pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020),PL_INTENT_RELATIVE_COLORIMETRIC);
            assert(projected[0]==0 && projected[2]==0 && fabsf(projected[1]*matrix.m[1][1]-.5f)<1e-6f);
        }
        probe.converted=test==CLIPPED_GREEN?projected:test==P3_RED?plateau:lobe;
        const unsigned calls=probe.calls;
        pl_tex result=dvbridge_fit_player_led_frame(r,output,&fitted,g,NULL,0,&p,&curve);
        assert(result && probe.calls==calls+1);
        for(unsigned bits=10;bits<=12;bits+=2){
            uint8_t row[32];
            assert(dvbridge_pack_player_led_422(r,&p,result,carrier,bits,true));
            read_pack_row(gpu,carrier,7,row);
            if(test==P3_RED || test==CLIPPED_GREEN){
                float rgb[32];
                for(int i=0;i<8;i++)memcpy(rgb+4*i,probe.converted,sizeof(plateau));
                check_pack_codes(rgb,row,bits,&p,true);
            }else{
                const int step=1<<(12-bits);
                const double peak=test==CAPPED_LOBE?500:600;
                assert(((row[1]<<4)|(row[2]&15))==256+step*lround(3504*wire_pq(1,peak)/step));
            }
        }
    }
    dvbridge_renderer_set_spatial_fit(r,NULL,NULL);
    pl_tex_destroy(gpu,&carrier);
    pl_tex_destroy(gpu,&fitted);
    pl_tex_destroy(gpu,&probe.texture);
    free_source(gpu,src);
    av_free(m);
}

static void check_gui_samples(pl_gpu gpu,struct dvbridge_renderer *r,
                              struct dvbridge_policy p,pl_tex output,pl_tex carrier)
{
    size_t bytes;
    AVDOVIMetadata *m=canonical_fixture(&bytes);
    struct pl_frame src=source_frame(gpu,8,8,false);
    src.repr.levels=PL_COLOR_LEVELS_LIMITED;
    p.tv.peak_nits=600;
    p.revision++;
    float lut[256];
    for(unsigned i=0;i<256;i++){
        double x=i/255.;
        lut[i]=x<=.04045?x/12.92:pow((x+.055)/1.055,2.4);
    }
    const uint8_t samples[8][4]={{0,0,0,255},{1,1,1,255},{16,16,16,255},{128,128,128,255},
        {255,255,255,255},{16,1,128,128},{1,16,128,255},{0,0,0,0}};
    uint8_t swatch[8][8][4];
    for(int y=0;y<8;y++)memcpy(swatch[y],samples,sizeof(samples));
    struct dvbridge_native_overlay gui={
        .texture=pl_tex_create(gpu,pl_tex_params(.w=8,.h=8,.format=pl_find_named_fmt(gpu,"rgba8"),
            .sampleable=true,.initial_data=swatch)),
        .degamma=pl_tex_create(gpu,pl_tex_params(.w=256,.h=1,.sampleable=true,.initial_data=lut,
            .format=pl_find_fmt(gpu,PL_FMT_FLOAT,1,16,32,PL_FMT_CAP_SAMPLEABLE|PL_FMT_CAP_LINEAR)))};
    assert(gui.texture && gui.degamma);
    float film[32],mixed[32];
    assert(dvbridge_render_player_led(r,&p,&src,m,bytes,1,1,output,NULL)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,1,film);
    assert(dvbridge_render_player_led_gui(r,&p,&src,m,bytes,1,1,output,&gui,NULL)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,1,mixed);
    const pl_matrix3x3 matrix=pl_get_color_mapping_matrix(pl_raw_primaries_get(PL_COLOR_PRIM_BT_709),
        pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020),PL_INTENT_RELATIVE_COLORIMETRIC);
    for(int i=0;i<8;i++)for(int j=0;j<3;j++){
        double light=0,alpha=samples[i][3]/255.;
        for(int k=0;k<3;k++)light+=matrix.m[j][k]*lut[samples[i][k]];
        assert(fabs(mixed[4*i+j]-((1-alpha)*film[4*i+j]+alpha*light*203/600))<2e-6);
    }
    for(unsigned bits=10;bits<=12;bits+=2){
        uint8_t row[32];
        assert(dvbridge_pack_player_led_422(r,&p,output,carrier,bits,false));
        read_pack(gpu,carrier,row);
        const int step=1<<(12-bits);
        for(unsigned x=0;x<5;x++)
            assert(((row[4*x+1]<<4)|(row[4*x+2]&15))==
                256+step*lround(3504*wire_pq(lut[samples[x][0]],203)/step));
    }
    pl_tex_destroy(gpu,&gui.texture);
    /* Kodi accumulates glyphs on transparent black. Coverage is applied once. */
    const uint8_t alpha[]={0,1,16,128,192,254,255,0};
    for(unsigned y=0;y<8;y++)for(unsigned x=0;x<8;x++)
        memset(swatch[y][x],alpha[x],4);
    gui.texture=pl_tex_create(gpu,pl_tex_params(.w=8,.h=8,.format=pl_find_named_fmt(gpu,"rgba8"),
        .sampleable=true,.initial_data=swatch));
    gui.sdr_premultiplied=true;
    assert(gui.texture && dvbridge_render_player_led_gui(r,&p,&src,m,bytes,1,1,output,&gui,NULL)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,1,mixed);
    for(int i=0;i<8;i++)for(int j=0;j<3;j++){
        double a=alpha[i]/255.;
        assert(fabs(mixed[4*i+j]-((1-a)*film[4*i+j]+a*203/600))<2e-6);
    }
    pl_tex_destroy(gpu,&gui.texture);
    pl_tex_destroy(gpu,&gui.degamma);
    free_source(gpu,src);
    av_free(m);
}

static void check_packed_grid(pl_gpu gpu,struct dvbridge_renderer *r,
                              struct dvbridge_policy p,pl_tex carrier)
{
    size_t bytes;
    AVDOVIMetadata *m=canonical_fixture(&bytes);
    av_dovi_get_color(m)->source_max_pq=3696;
    *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={0,2600,1500}};
    m->num_ext_blocks=1;
    struct pl_frame src=source_frame(gpu,8,8,false);
    src.repr.levels=PL_COLOR_LEVELS_LIMITED;
    p.mode=DVBRIDGE_MODE_HDR10_EXPERT;
    p.expert_black_nits=0;
    p.expert_output_limited=true;
    const struct { double peak; float green; } cases[]={
        {350,0},{600,0},{2484.7523795329257,0},{4000,0},{4000,.65f},{4000,.75f}};
    for(size_t test=0;test<sizeof(cases)/sizeof(cases[0]);test++){
        p.tv.peak_nits=cases[test].peak;
        p.revision++;
        const float v=cases[test].green;
        const bool green=v>0;
        const float lut[]={0,v,0,0,v,0};
        const struct dvbridge_curve_config curve={.revision=p.revision,.source_hdr=true,.output_hdr10=true,
            .target_nits=p.tv.peak_nits,.sdr_white_nits=203,.gamut=p.tv.gamut,.profile_id=1,.profile_revision=p.revision,
            .processing={.profile_id=1,.profile_revision=p.revision,.lut=lut,.lut_count=2,.lut_max={1,1,1}}};
        for(unsigned bits=10;bits<=12;bits+=2){
            p.expert_output_bits=bits;
            const struct dvbridge_identity id={123,bits,p.revision};
            const struct dvbridge_geometry g={8,8,0,0,8,8,8,8};
            assert(dvbridge_render_hdr10_policy_rgb_curve(r,&p,&id,&src,m,bytes,1,1,g,green?&curve:NULL));
            assert(dvbridge_render_hdr10_policy_pack422_depth(r,carrier,bits));
            assert(dvbridge_render_policy_commit(r,&id,carrier));
            uint8_t row[32];
            read_pack(gpu,carrier,row);
            if(green){
                /* The two zero channels must stay exactly zero before PQ. */
                float rgb[32]={0};
                for(int i=0;i<8;i++)rgb[4*i+1]=v;
                check_pack_codes(rgb,row,bits,&p,true);
            }else{
                const int step=1<<(12-bits);
                const int ceiling=256+step*floor(3504*wire_pq(1,p.tv.peak_nits)/step);
                assert(((row[29]<<4)|(row[30]&15))==ceiling);
            }
        }
    }
    free_source(gpu,src);
    av_free(m);
}

static void check_neutral_floor(pl_gpu gpu,struct dvbridge_renderer *renderer,
                                struct dvbridge_policy policy,pl_tex output,pl_tex carrier)
{
    size_t bytes;
    AVDOVIMetadata *meta=canonical_fixture(&bytes);
    /* Each pair inverted on at least one path before centering. */
    const struct { double nits; unsigned y; } cases[]={
        {.018,79},{.0549,94},{.0626,107},{.1437,92},{.1493,120},{.2636,120},{.2786,64},
        {.3296,111},{.3446,146},{.3842,135},{.4318,64},{.4439,64},{.4609,111},{.4704,110},
    };
    for(size_t j=0;j<sizeof(cases)/sizeof(*cases);j++){
        const unsigned y0=cases[j].y;
        const unsigned ramp[]={64,64,64,64,y0,y0,y0+1,y0+1};
        struct pl_frame src=ramp_frame(gpu,8,8,512,512,ramp);
        src.repr.levels=PL_COLOR_LEVELS_LIMITED;
        policy.expert_black_nits=cases[j].nits;
        for(int profile=0;profile<4;profile++){
            ++policy.revision;
            *av_dovi_get_ext(meta,0)=(AVDOVIDmData){.level=1,
                .l1={profile==3?600:0,profile==3?3696:3079,1500}};
            meta->num_ext_blocks=profile>=2?2:1;
            if(profile==3)*av_dovi_get_ext(meta,1)=player_led_colour_anchor(49,2048,2048);
            if(profile==2)*av_dovi_get_ext(meta,1)=player_led_colour_anchor(49,3072,2048);
            const struct dvbridge_curve_config curve={.revision=policy.revision,.source_hdr=true,
                .output_hdr10=true,.target_nits=1000,.sdr_white_nits=203,.black_nits=cases[j].nits,
                .num_points=3,.points={{0,0},{200,80},{10000,1000}}};
            assert(dvbridge_render_player_led_curve(renderer,&policy,&src,meta,bytes,1,NAN,output,
                NULL,profile==1 || profile==2?&curve:NULL)==CB1_MASTER_READY);
            float rgb[32];
            reference_read(gpu,output,0,0,8,1,rgb);
            for(unsigned i=0;i<8;i++){
                assert(rgb[4*i]==rgb[0] && rgb[4*i+1]==rgb[0] && rgb[4*i+2]==rgb[0]);
            }
            for(unsigned bits=10;bits<=12;bits+=2){
                uint8_t row[32];
                assert(dvbridge_pack_player_led_422(renderer,&policy,output,carrier,bits,false));
                read_pack(gpu,carrier,row);
                const int step=1<<(12-bits);
                const int y=lround((256+3504*wire_pq(cases[j].nits,1))/step)*step;
                for(unsigned i=0;i<8;i++){
                    const uint8_t *p=row+4*i;
                    assert(((p[1]<<4)+(p[2]&15))==y);
                    assert(((p[0]<<4)+(p[2]>>4))==2048 && p[3]==255);
                }
            }
        }
        free_source(gpu,src);
    }
    *av_dovi_get_ext(meta,0)=(AVDOVIDmData){.level=1,.l1={0,3079,1500}};
    meta->num_ext_blocks=1;
    const unsigned ramp[]={64,65,78,79,80,81,82,83};
    struct pl_frame src=ramp_frame(gpu,8,8,512,512,ramp);
    src.repr.levels=PL_COLOR_LEVELS_LIMITED;
    /* A profile created at zero must also respect a raised display black. */
    ++policy.revision;
    policy.expert_black_nits=.01005597078;
    struct dvbridge_curve_config profile={.revision=policy.revision,.source_hdr=true,
        .output_hdr10=true,.target_nits=1000,.sdr_white_nits=203,.num_points=3,
        .points={{0,0},{200,80},{10000,1000}}};
    assert(dvbridge_render_player_led_curve(renderer,&policy,&src,meta,bytes,1,NAN,output,
        NULL,&profile)==CB1_MASTER_READY);
    uint8_t packed[32];
    assert(dvbridge_pack_player_led_422(renderer,&policy,output,carrier,12,false));
    read_pack(gpu,carrier,packed);
    assert(((packed[25]<<4)+(packed[26]&15))==331);
    assert(((packed[29]<<4)+(packed[30]&15))==332);
    free_source(gpu,src);

    // One chroma step either side of neutral must still carry its hue.
    src=ramp_frame(gpu,8,8,511,513,ramp);
    src.repr.levels=PL_COLOR_LEVELS_LIMITED;
    ++policy.revision;
    policy.expert_black_nits=.018;
    assert(dvbridge_render_player_led(renderer,&policy,&src,meta,bytes,1,NAN,output,NULL)==CB1_MASTER_READY);
    for(unsigned bits=10;bits<=12;bits+=2){
        uint8_t row[32];
        assert(dvbridge_pack_player_led_422(renderer,&policy,output,carrier,bits,false));
        read_pack(gpu,carrier,row);
        assert(((row[24]<<4)+(row[26]>>4))<2048);
        assert(((row[28]<<4)+(row[30]>>4))>2048);
    }
    av_free(meta);
    free_source(gpu,src);
}

static void check_pack_codes(const float rgb[32],const uint8_t row[32],
    unsigned bits,const struct dvbridge_policy *policy,bool exact)
{
    const struct pl_raw_primaries prim=cb1_display_primaries(policy);
    const struct pl_raw_primaries *bt2020=pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020);
    /* A round trip through XYZ would put light into zero channels. */
    const pl_matrix3x3 matrix=pl_raw_primaries_equal(&prim,bt2020) ? pl_matrix3x3_identity :
        pl_get_color_mapping_matrix(&prim,bt2020,PL_INTENT_RELATIVE_COLORIMETRIC);
    double signal[8][3];
    for(unsigned x=0;x<8;x++){
        double pq[3]={0};
        for(unsigned c=0;c<3;c++){
            double linear=0;
            for(unsigned k=0;k<3;k++)linear+=matrix.m[c][k]*rgb[4*x+k];
            pq[c]=wire_pq(linear,policy->tv.peak_nits);
        }
        double r=pq[0],g=pq[1],b=pq[2];
        double y=.2627*r+.6780*g+.0593*b;
        signal[x][0]=y;
        signal[x][1]=(b-y)/1.8814;
        signal[x][2]=(r-y)/1.4746;
    }
    unsigned separated=0;
    const int step=1u<<(12-bits);
    const int tolerance=exact?0:step;
    for(unsigned x=0;x<8;x++){
        const unsigned even=x&~1u, left=even?even-1:0, channel=x%2+1;
        const double c=(signal[left][channel]+2*signal[even][channel]+signal[even+1][channel])/4;
        const int want_y=lround((256+3504*signal[x][0])/step)*step;
        const int want_c=lround((2048+3584*c)/step)*step;
        const uint8_t *p=row+4*x;
        const int got_y=(p[1]<<4)|(p[2]&15), got_c=(p[0]<<4)|(p[2]>>4);
        if(abs(got_y-want_y)>tolerance || abs(got_c-want_c)>tolerance)
            fprintf(stderr,"%u-bit pixel %u Y/C %d/%d expected %d/%d\n",bits,x,got_y,got_c,want_y,want_c);
        assert(abs(got_y-want_y)<=tolerance && abs(got_c-want_c)<=tolerance && p[3]==255);
        assert(!((got_y|got_c)&(step-1)));
        if(x%2)separated+=abs(got_c-((row[4*(x-1)]<<4)|(row[4*(x-1)+2]>>4)))>40;
    }
    assert(separated); // Swapping U/V now necessarily disagrees with the oracle.
}

static void check_pack_oracle(const float rgb[32],const uint8_t row[32],
    unsigned bits,const struct dvbridge_policy *policy)
{
    check_pack_codes(rgb,row,bits,policy,false);
}

/* BT.2020 reference values in nits, generated independently in binary64 from
 * IPT (I = 20/50/80% of PQ(1000), P = .02/.10, T = 0). Columns are neutral,
 * CW -1/16 and CW +1/16. The same radius must keep its direction across I. */
/* Independent double precision positions of red in LMS-PQ/Ct/Cp.
 * Order, transport and output depth must not move either colour control. */
static void check_l8_projection(pl_gpu gpu,struct dvbridge_renderer *r,
    const AVDOVIMetadata *meta,size_t bytes,pl_tex output,pl_tex carrier)
{
    static const struct {
        unsigned peak,master;
        double xy[6],cw,sg;
    } targets[]={
        {2000,0,{.68,.32,.265,.69,.15,.06},256,256},
        {2000,2,{.708,.292,.170,.797,.131,.046},-256,256},
        {2400,0,{.6872,.3109,.2474,.7044,.1492,.0512},-5.42,5.42},
        {2400,2,{.6872,.3109,.2474,.7044,.1492,.0512},97,256},
        {1320,0,{.708,.292,.170,.797,.131,.046},-160.09,160.09},
        {2400,0,{.68,.32,.265,.69,.15,.06},171.94,171.94},
        {2400,0,{.708,.292,.170,.797,.131,.046},-256,256},
    };
    AVDOVIMetadata *m=av_memdup(meta,bytes);
    assert(m);
    av_dovi_get_color(m)->source_max_pq=3696;
    av_dovi_get_ext(m,0)->l1.max_pq=3696;
    struct pl_frame src=source_frame(gpu,8,8,true);
    for(unsigned j=0;j<sizeof(targets)/sizeof(targets[0]);j++){
        uint8_t expected[2][32];
        unsigned master=targets[j].master;
        m->num_ext_blocks=4;
        *av_dovi_get_ext(m,3)=(AVDOVIDmData){.level=9,.l9={.source_primary_index=master},
            .dvbridge_raw_magic=0x41424456,.dvbridge_original_length=1,.dvbridge_original_bytes={master}};
        for(unsigned dv=0;dv<2;dv++)for(unsigned rev=0;rev<2;rev++){
            struct dvbridge_policy p={.revision=1,.lldv_edid_generation=1,.lldv_edid_version=2,
                .mode=dv?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
                .tv={targets[j].peak,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
            memcpy(p.lldv_primaries,targets[j].xy,sizeof(targets[j].xy));
            *av_dovi_get_ext(m,1+rev)=player_led_colour_anchor(37,2304,2304);
            *av_dovi_get_ext(m,2-rev)=player_led_colour_anchor(38,1792,2304);
            struct dvbridge_creative_plan applied;
            assert(dvbridge_render_player_led(r,&p,&src,m,bytes,1,NAN,output,&applied)==CB1_MASTER_READY);
            assert(applied.cm4_colour_resolved && applied.l8_coverage.applied==24);
            assert(fabs(applied.cm4_colour[0]-targets[j].cw)<.5);
            assert(fabs(applied.cm4_colour[1]-targets[j].sg)<.5);
            float rgb[32];
            reference_read(gpu,output,0,0,8,1,rgb);
            for(unsigned k=0;k<2;k++){
                uint8_t row[32];
                unsigned bits=10+2*k;
                assert(dvbridge_pack_player_led_422(r,&p,output,carrier,bits,false));
                read_pack(gpu,carrier,row);
                check_pack_oracle(rgb,row,bits,&p);
                if(!dv && !rev)memcpy(expected[k],row,sizeof(row));
                else assert(!memcmp(expected[k],row,sizeof(row)));
            }
        }
    }
    free_source(gpu,src);
    av_free(m);
}

/* Read an uncompressed reference and a mapped reference independently.
 * The radius must follow the first while the correction acts on the second. */
static void check_l8_source_radius(pl_gpu gpu,struct dvbridge_renderer *r,
    const AVDOVIMetadata *meta,size_t bytes,pl_tex output)
{
    AVDOVIMetadata *m=av_memdup(meta,bytes);
    assert(m);
    av_dovi_get_color(m)->source_max_pq=3696;
    av_dovi_get_ext(m,0)->l1.max_pq=3696;
    m->num_ext_blocks=2;
    struct pl_frame src=ramp_frame(gpu,8,8,472,568,(unsigned[]){540,560,580,600,620,640,660,680});
    for(int dv=0;dv<2;dv++){
        struct dvbridge_policy p={.revision=1,.lldv_edid_generation=1,.lldv_edid_version=2,
            .lldv_primaries={.708,.292,.170,.797,.131,.046},
            .mode=dv?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
            .tv={1000,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
        float rgb[4][32];
        for(unsigned pass=0;pass<4;pass++){
            p.tv.peak_nits=pass?1000:10000;
            *av_dovi_get_ext(m,1)=player_led_colour_anchor(49,pass<2?2048:pass==2?3072:1024,2048);
            struct dvbridge_creative_plan applied;
            assert(dvbridge_render_player_led(r,&p,&src,m,bytes,1,NAN,output,&applied)==CB1_MASTER_READY);
            reference_read(gpu,output,0,0,8,1,rgb[pass]);
            if(pass<2)continue;
            struct dvbridge_cm4_coefficients c;
            assert(dvbridge_creative_cm4_coefficients(&c,&applied));
            double err=0,post=0;
            for(int i=0;i<8;i++){
                double source[3],base[3],expected[3],wrong[3];
                for(int k=0;k<3;k++){
                    source[k]=rgb[0][4*i+k]*10000.;
                    base[k]=rgb[1][4*i+k]*1000.;
                }
                assert(dvbridge_creative_cm4_apply_source(&c,source,base,expected));
                assert(dvbridge_creative_cm4_apply(&c,base,wrong));
                for(int k=0;k<3;k++){
                    double actual=wire_pq(rgb[pass][4*i+k],1000);
                    err=fmax(err,4095*fabs(actual-wire_pq(expected[k]/1000,1000)));
                    post=fmax(post,4095*fabs(actual-wire_pq(wrong[k]/1000,1000)));
                }
            }
            assert(err<1 && post>5);
            if(!dv){
                const struct dvbridge_identity id={7,1,p.revision};
                const struct dvbridge_geometry g={8,8,0,0,8,8,8,8};
                float direct[32];
                assert(dvbridge_render_hdr10_policy_rgb(r,&p,&id,&src,m,bytes,1,0,g));
                reference_read(gpu,dvbridge_render_texture(r),0,0,8,1,direct);
                for(int i=0;i<32;i++)if(i%4!=3)
                    assert(fabs(wire_pq(rgb[pass][i],1000)-direct[i])<1.0/4095);
                dvbridge_render_policy_cancel(r);
            }
        }
    }
    free_source(gpu,src);
    av_free(m);
}

static void check_l8_chroma_weight(pl_gpu gpu)
{
    /* Binary64 BT.2020 to LMS-PQ, Ct/Cp source radius and IPT output delta. */
    static const double vectors[][3][3]={
        {{1.254280107,0.8871755935,1.026195153}, {1.2367098337,0.87482238399,1.0118669927}, {1.2720425294,0.89966061086,1.0406779485}},
        {{2.242440408,0.4221447253,1.097610066}, {2.0877865541,0.39388156021,1.0225312868}, {2.4059717829,0.45180782893,1.1768486272}},
        {{28.31347518,23.09848302,25.076674}, {27.741468037,22.637636546,24.573674782}, {28.895976949,23.567614104,25.588795504}},
        {{42.31185489,16.39184708,26.09193907}, {38.117678715,14.853395986,23.561169842}, {46.917184152,18.066885337,28.861644842}},
        {{276.6517858,232.9708939,249.5457125}, {269.15751101,226.75208989,242.84308755}, {284.34635337,239.35263214,256.42543695}},
        {{393.8519196,176.6311911,258.0510534}, {342.10874465,154.83596314,225.04779824}, {453.12311614,201.30615516,295.66984181}},
        /* Full response, shoulder, and an already saturated primary. */
        {{500,80,75}, {348.4248774,59.2220208,54.6773025}, {714.3334915,106.9010507,102.0692288}},
        {{600,100,98}, {416.6375768,73.7335450,71.1414295}, {858.3726615,133.9564554,133.7166376}},
        {{1000,20,20}, {529.4709831,18.9298430,13.0061947}, {1000,20,20}},
    };
    enum { count=sizeof(vectors)/sizeof(vectors[0]) };
    float pixels[count][4],out[count][4];
    for(int i=0;i<count;i++){
        for(int k=0;k<3;k++)pixels[i][k]=vectors[i][0][k]/203.;
        pixels[i][3]=1;
    }
    pl_tex src=reference_texture(gpu,count,1,pixels[0]),dst=reference_texture(gpu,count,1,NULL);
    pl_dispatch dp=pl_dispatch_create(NULL,gpu);
    assert(dp);
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    m->num_ext_blocks=3;
    for(int route=0;route<2;route++){
        const struct dvbridge_policy policy={.revision=1,
            .mode=route?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
            .tv={1000,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
        for(int n=0;n<3;n++){
            struct cb1_hdr10_expert_plan plan;
            struct dvbridge_cm4_coefficients coeff;
            *av_dovi_get_ext(m,2)=player_led_colour_anchor(49,(unsigned[]){2048,1792,2304}[n],2048);
            assert(cb1_player_led_prepare(&plan,&coeff,&policy,m,bytes,false));
            pl_shader sh=pl_dispatch_begin(dp);
            assert(pl_shader_sample_nearest(sh,pl_sample_src(.tex=src)));
            assert(dvbridge_creative_cm4_shader(sh,&coeff));
            assert(pl_dispatch_finish(dp,pl_dispatch_params(.shader=&sh,.target=dst)));
            reference_read(gpu,dst,0,0,count,1,out[0]);
            for(int i=0;i<count;i++){
                double cpu[3];
                assert(dvbridge_creative_cm4_apply(&coeff,vectors[i][0],cpu));
                for(int k=0;k<3;k++){
                    double want=vectors[i][n][k];
                    assert(fabs(cpu[k]/want-1)<.0001);
                    assert(fabs(203.*out[i][k]/want-1)<.0001);
                }
            }
        }
    }
    av_free(m);
    pl_dispatch_destroy(&dp);
    pl_tex_destroy(gpu,&src);
    pl_tex_destroy(gpu,&dst);
}

/* Under the target both scenes use the same Clip curve. Only SG may respond. */
static void check_l8_scene_limit(pl_gpu gpu,struct dvbridge_renderer *r,
    const AVDOVIMetadata *meta,pl_tex output,pl_tex carrier)
{
    size_t bytes;
    AVDOVIMetadata *m=player_led_saturation_fixture(&bytes);
    *av_dovi_get_header(m)=*av_dovi_get_header(meta);
    *av_dovi_get_color(m)=*av_dovi_get_color(meta);
    av_dovi_get_color(m)->source_min_pq=0;
    av_dovi_get_color(m)->source_max_pq=3696;
    struct pl_frame src=ramp_frame(gpu,8,8,440,610,(unsigned[]){360,380,400,420,440,460,480,500});
    for(int dv=0;dv<2;dv++)for(int sg=0;sg<=256;sg+=256){
        const struct dvbridge_policy policy=player_led_saturation_target(dv);
        uint8_t first[2][32];
        for(unsigned pass=0;pass<5;pass++){
            *av_dovi_get_ext(m,2)=player_led_colour_anchor(1,2048,2048+sg);
            *av_dovi_get_ext(m,3)=player_led_colour_anchor(49,2048,2048+sg);
            av_dovi_get_ext(m,0)->l1.max_pq=pass==1?2800:pass==3?3696:2200;
            if(pass==3)player_led_saturation_shape(m,15);
            struct dvbridge_creative_plan applied;
            assert(dvbridge_render_player_led(r,&policy,&src,m,bytes,1,NAN,output,&applied)==CB1_MASTER_READY);
            struct dvbridge_cm4_coefficients c;
            assert(dvbridge_creative_cm4_coefficients(&c,&applied));
            assert(c.saturation_gain==1+sg/4096.);
            if(sg){
                double limit=pass==1?1.0013105163:pass==3?.9977532172:1.1246111661;
                assert(fabs(c.saturation_limit-limit)<1e-6);
            }else assert(applied.cm4_scene_radius==0);
            float rgb[32];
            reference_read(gpu,output,0,0,8,1,rgb);
            for(unsigned k=0;k<2;k++){
                const unsigned bits=k?12:10;
                uint8_t row[32];
                assert(dvbridge_pack_player_led_422(r,&policy,output,carrier,bits,false));
                read_pack(gpu,carrier,row);
                check_pack_codes(rgb,row,bits,&policy,true);
                if(!pass)memcpy(first[k],row,sizeof(row));
                else if((sg && pass==1) || pass==3)assert(memcmp(row,first[k],sizeof(row))!=0);
                else assert(memcmp(row,first[k],sizeof(row))==0);
            }
            if(!dv){
                const struct dvbridge_identity id={7,1,policy.revision};
                const struct dvbridge_geometry g={8,8,0,0,8,8,8,8};
                float direct[32];
                assert(dvbridge_render_hdr10_policy_rgb(r,&policy,&id,&src,m,bytes,1,0,g));
                reference_read(gpu,dvbridge_render_texture(r),0,0,8,1,direct);
                const struct pl_raw_primaries edid=cb1_display_primaries(&policy);
                const pl_matrix3x3 matrix=pl_get_color_mapping_matrix(&edid,
                    pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020),PL_INTENT_RELATIVE_COLORIMETRIC);
                for(int x=0;x<8;x++)for(int j=0;j<3;j++){
                    double linear=0;
                    for(int i=0;i<3;i++)linear+=matrix.m[j][i]*rgb[4*x+i];
                    assert(fabs(wire_pq(linear,600)-direct[4*x+j])<1.0/4095);
                }
                dvbridge_render_policy_cancel(r);
            }
        }
    }
    free_source(gpu,src);
    av_free(m);
}

/* A reproducible interior colour with no clipping or peak protection.
 * The expected codes use the signed SG response and a cubic approach
 * to the neutral envelope at the mastering primary. */
static void check_l8_saturation(pl_gpu gpu,struct dvbridge_renderer *r,pl_tex output,pl_tex carrier)
{
    static const struct { int cw,sg,code[2][3]; } samples[]={
        {0, 256,{{582,479,470},{2327,1918,1879}}},
        {0,-256,{{582,483,476},{2328,1932,1903}}},
        {-256,256,{{570,480,471},{2280,1920,1882}}},
        {256,256,{{593,479,469},{2374,1916,1875}}},
    };
    const double patch[]={120,300,120};
    float pixels[64][4];
    for(unsigned i=0;i<64;i++){
        for(unsigned j=0;j<3;j++)pixels[i][j]=patch[j]/203.;
        pixels[i][3]=1;
    }
    pl_tex src=reference_texture(gpu,8,8,pixels[0]);
    pl_dispatch dp=pl_dispatch_create(NULL,gpu);
    assert(dp);
    const struct pl_custom_shader scale={.input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
        .body="color.rgb*=203./1000.;\n"};
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    av_dovi_get_color(m)->source_max_pq=av_dovi_get_ext(m,0)->l1.max_pq=3079;
    *av_dovi_get_ext(m,2)=(AVDOVIDmData){.level=9,.l9={.source_primary_index=2},
        .dvbridge_raw_magic=0x41424456,.dvbridge_original_length=1,.dvbridge_original_bytes={2}};
    m->num_ext_blocks=3;
    for(unsigned dv=0;dv<2;dv++)for(unsigned j=0;j<sizeof(samples)/sizeof(*samples);j++){
        struct dvbridge_policy policy={.revision=1,
            .mode=dv?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
            .tv={1000,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
        struct cb1_hdr10_expert_plan plan;
        struct dvbridge_cm4_coefficients c;
        *av_dovi_get_ext(m,1)=player_led_colour_anchor(49,2048+samples[j].cw,2048+samples[j].sg);
        assert(cb1_player_led_prepare(&plan,&c,&policy,m,bytes,false));
        double rgb[3];
        pl_shader sh=pl_dispatch_begin(dp);
        assert(pl_shader_sample_nearest(sh,pl_sample_src(.tex=src)));
        assert(dvbridge_creative_cm4_shader(sh,&c));
        assert(pl_shader_custom(sh,&scale));
        assert(pl_dispatch_finish(dp,pl_dispatch_params(.shader=&sh,.target=output)));
        assert(dvbridge_creative_cm4_apply(&c,patch,rgb));
        for(int i=0;i<3;i++)rgb[i]=wire_pq(rgb[i]/1000,1000);
        double y=.2627*rgb[0]+.678*rgb[1]+.0593*rgb[2];
        for(int k=0;k<2;k++){
            int step=k?1:4;
            assert(lround((256+3504*y)/step)==samples[j].code[k][0]);
            assert(lround((2048+3584*(rgb[2]-y)/1.8814)/step)==samples[j].code[k][1]);
            assert(lround((2048+3584*(rgb[0]-y)/1.4746)/step)==samples[j].code[k][2]);
            uint8_t row[32];
            assert(dvbridge_pack_player_led_422(r,&policy,output,carrier,k?12:10,false));
            read_pack(gpu,carrier,row);
            for(int x=0;x<8;x++){
                const uint8_t *b=row+4*x;
                assert(((b[1]<<4)|(b[2]&15))==step*samples[j].code[k][0]);
                assert(((b[0]<<4)|(b[2]>>4))==step*samples[j].code[k][1+x%2]);
            }
        }
        /* A source at the mastering primary has no extra saturation
         * headroom here. Use an interior display pixel to avoid clipping. */
        if(!samples[j].cw && samples[j].sg>0){
            assert(dvbridge_creative_cm4_apply_source(&c,(double[]){1000,0,0},patch,rgb));
            for(int i=0;i<3;i++)assert(fabs(rgb[i]-patch[i])<1e-8);
        }
    }
    pl_tex_destroy(gpu,&src);
    pl_dispatch_destroy(&dp);
    av_free(m);
}

/* A saturated primary must return to the original pixel as SG reaches
 * unity. The smallest negative trim still opens real secondary channels. */
static void check_l8_unity(pl_gpu gpu)
{
    enum { count=10 };
    float patch[count][4],out[count][4];
    pl_tex dst=reference_texture(gpu,count,1,NULL);
    pl_dispatch dp=pl_dispatch_create(NULL,gpu);
    size_t bytes;
    AVDOVIMetadata *m=player_led_saturation_fixture(&bytes);
    const struct { unsigned peak,scene,anchor,sg1,sg2; double start; bool edid; } cases[]={
        {1000,3079,1,2304,2304,999.1,false},
        {1000,3079,1,2049,2049,999.1,false},
        {1000,3079,1,2047,2047,999.1,true},
        /* Interpolation leaves a negative delta below one float ULP. */
        {770,2851,28,2200,1906,580,false},
    };
    for(unsigned n=0;n<sizeof(cases)/sizeof(*cases);n++){
        const unsigned peak=cases[n].peak;
        for(int i=0;i<count;i++){
            patch[i][0]=(cases[n].start+.1*i)/203.;
            patch[i][1]=patch[i][2]=0;
            patch[i][3]=1;
        }
        pl_tex src=reference_texture(gpu,count,1,patch[0]);
        av_dovi_get_ext(m,0)->l1.max_pq=cases[n].scene;
        *av_dovi_get_ext(m,2)=player_led_colour_anchor(cases[n].anchor,2048,cases[n].sg1);
        *av_dovi_get_ext(m,3)=player_led_colour_anchor(49,2048,cases[n].sg2);
        for(int dv=0;dv<2;dv++){
            struct dvbridge_policy policy=player_led_saturation_target(dv);
            policy.tv.peak_nits=peak;
            if(!cases[n].edid)policy.lldv_edid_version=0;
            struct cb1_hdr10_expert_plan plan;
            struct dvbridge_cm4_coefficients c;
            assert(cb1_player_led_prepare(&plan,&c,&policy,m,bytes,false));
            assert(c.player_led && c.saturation_gain!=1);
            if(cases[n].sg1!=cases[n].sg2)
                assert(c.saturation_gain<1 && (float)c.saturation_gain==1);
            pl_shader sh=pl_dispatch_begin(dp);
            assert(pl_shader_sample_nearest(sh,pl_sample_src(.tex=src)));
            assert(dvbridge_creative_cm4_shader(sh,&c));
            assert(pl_dispatch_finish(dp,pl_dispatch_params(.shader=&sh,.target=dst)));
            reference_read(gpu,dst,0,0,count,1,out[0]);
            for(int i=0;i<count;i++){
                const double in[]={203.*patch[i][0],0,0};
                double ref[3];
                assert(dvbridge_creative_cm4_apply(&c,in,ref));
                for(int k=0;k<3;k++){
                    const double a=wire_pq(ref[k]/peak,peak),b=wire_pq(203.*out[i][k]/peak,peak);
                    assert(fabs(a-b)*4095<.1);
                    if(k && c.saturation_gain>1)assert(lround(a*4095)==0 && lround(b*4095)==0);
                    if(k==1 && c.saturation_gain<1 && i==0)assert(lround(a*3504)==1 && lround(b*3504)==1);
                }
            }
        }
        pl_tex_destroy(gpu,&src);
    }
    av_free(m);
    pl_dispatch_destroy(&dp);
    pl_tex_destroy(gpu,&dst);
}

/* The ray intersection can leave a rounding residue in linear light.
 * Require a nonnegative result within machine precision and exact PQ black. */
static void check_l8_lower_face(double red,double peak)
{
    assert(red>=0 && red<=DBL_EPSILON*peak);
    assert(lround(4095*wire_pq(red/peak,peak))==0);
}

/* A brighter positive trim must not discard the red channel of a cyan
 * patch. Test before the output clamp, including non-unit saturation. */
static void check_l8_weak_channel(void)
{
    const struct dvbridge_policy policy={.revision=1,.mode=DVBRIDGE_MODE_PLAYER_LED,
        .tv={1000,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    m->num_ext_blocks=3;
    for(int pass=0;pass<2;pass++){
        struct cb1_hdr10_expert_plan plan;
        struct dvbridge_cm4_coefficients c;
        *av_dovi_get_ext(m,2)=player_led_colour_anchor(49,4095,pass?3072:2048);
        assert(cb1_player_led_prepare_options(&plan,&c,&policy,m,bytes,false,false,pass!=0));
        const double input[]={pass?51.95:17,260,235};
        double result[3];
        assert(dvbridge_creative_cm4_apply(&c,input,result));
        assert(result[0]>.2 && result[0]<.4 && result[1]>700 && result[1]<800);
        if(pass){
            /* The native scene has more headroom than the replacement base.
             * Check the two sides of the resulting lower face. */
            assert(cb1_player_led_prepare(&plan,&c,&policy,m,bytes,false));
            double patch[]={input[0],input[1],input[2]};
            for(int i=0;i<16;i++){
                assert(dvbridge_creative_cm4_apply(&c,patch,result));
                check_l8_lower_face(result[0],c.peak_nits);
                assert(fabs(result[1]-719.9282)<.01 && fabs(result[2]-635.9004)<.01);
                patch[0]=nextafter(patch[0],INFINITY);
            }
            assert(dvbridge_creative_cm4_apply(&c,(double[]){52.07,260,235},result));
            assert(fabs(result[0]-.283628)<.0001 && fabs(result[1]-719.8005)<.01);
        }
    }
    av_free(m);
}

/* At the lower face, preserve the lift of the other components.
 * Reference values are from the double precision display projection. */
static void check_l8_volume(void)
{
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    m->num_ext_blocks=4;
    av_dovi_get_ext(m,0)->l1.max_pq=3849;
    for(int dv=0;dv<2;dv++){
        const struct dvbridge_policy policy={.revision=1,
            .mode=dv?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
            .tv={1320,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
        struct cb1_hdr10_expert_plan plan;
        struct dvbridge_cm4_coefficients c;
        *av_dovi_get_ext(m,2)=player_led_colour_anchor(28,4095,4095);
        *av_dovi_get_ext(m,3)=player_led_colour_anchor(49,4095,4095);
        assert(cb1_player_led_prepare_options(&plan,&c,&policy,m,bytes,false,false,true));
        double rgb[3];
        assert(dvbridge_creative_cm4_apply(&c,(double[]){52.8,264,52.8},rgb));
        assert(rgb[0]>=0 && rgb[0]<.001 && fabs(rgb[1]-856.71)<.1 && fabs(rgb[2]-82.12)<.1);
        assert(cb1_player_led_prepare(&plan,&c,&policy,m,bytes,false));
        assert(dvbridge_creative_cm4_apply(&c,(double[]){52.8,264,52.8},rgb));
        check_l8_lower_face(rgb[0],c.peak_nits);
        assert(fabs(rgb[1]-856.5094)<.01 && fabs(rgb[2]-82.1247)<.01);
        c.saturation_gain=1;
        c.chroma_base=exp2(64./4096);
        assert(dvbridge_creative_cm4_apply(&c,(double[]){1,1100,840},rgb));
        assert(rgb[0]>=0 && rgb[0]<.001 && fabs(rgb[1]-1178.84)<.1 && fabs(rgb[2]-899.93)<.1);
        /* A zero input channel must not disable the whole trim as
         * its requested value crosses zero between adjacent SG words. */
        c.chroma_base=exp2(256./4096);
        for(int sg=180;sg<=181;sg++){
            c.saturation_gain=1+sg/4096.;
            assert(dvbridge_creative_cm4_apply(&c,(double[]){0,23,910},rgb));
            assert(fabs(rgb[0]-(sg==180?.001672:0))<.00001 && rgb[1]>4 && rgb[1]<5);
            assert(rgb[2]>1239 && rgb[2]<1240);
        }
        /* At fixed IPT angle this blue has disjoint admissible radii. */
        c.peak_nits=4000;
        c.chroma_base=1;
        c.saturation_gain=1+2047./4096;
        double blue_y=0;
        for(int n=2800;n<=2900;n++){
            assert(dvbridge_creative_cm4_apply(&c,(double[]){n*.003,n*.05,n},rgb));
            double y=0;
            for(int k=0;k<3;k++)y+=c.luma[k]*fmin(rgb[k],4000);
            assert(y>=blue_y && (!blue_y || y-blue_y<1));
            blue_y=y;
        }
        c.peak_nits=1320;
        /* Positive saturation must not turn a bright yellow white. */
        for(int gain=256;gain<=1024;gain*=4){
            c.saturation_gain=1+gain/4096.;
            assert(dvbridge_creative_cm4_apply(&c,(double[]){1320,1320,66},rgb));
            assert(rgb[0]==1320 && rgb[1]==1320 && rgb[2]<=66+1e-9);
        }
        /* Negative CW must not bring saturation back as green crosses zero. */
        c.chroma_base=exp2(-.5);
        c.saturation_gain=1.25;
        double dark_y=0;
        for(int i=0;i<32;i++){
            double n=1320*(.2+.002*i);
            assert(dvbridge_creative_cm4_apply(&c,(double[]){n*.04092,n*.00001,n},rgb));
            double y=0;
            for(int k=0;k<3;k++)y+=c.luma[k]*rgb[k];
            assert(y>dark_y);
            dark_y=y;
        }
        /* Once the blue channel reaches the ceiling, the simultaneous
         * lower-face intersection must not reverse luminance. */
        for(int pass=0;pass<3;pass++){
            c.saturation_gain=pass==2?1:1+2047./4096;
            c.chroma_base=pass==2?exp2(1024./4096):1;
            double last=0;
            for(int i=0;i<=400;i++){
                double n=1320*(.2+.002*i);
                double input[]={n*(pass==0?0:pass==1?.001:.0005),n*(pass==1?.082:.08),n};
                assert(dvbridge_creative_cm4_apply(&c,input,rgb));
                double y=0;
                for(int k=0;k<3;k++){
                    assert(rgb[k]>=0 && rgb[k]<=1320+1e-9);
                    y+=c.luma[k]*rgb[k];
                }
                assert(y>=last);
                last=y;
            }
        }
        c.saturation_gain=1;
        c.chroma_base=exp2(2047./4096);
        double previous=0;
        for(int i=0;i<=400;i++){
            const double n=1320*(.2+.002*i);
            assert(dvbridge_creative_cm4_apply(&c,(double[]){n,n,n*.0005},rgb));
            double y=0;
            for(int k=0;k<3;k++){
                assert(rgb[k]>=0 && rgb[k]<=1320);
                y+=c.luma[k]*rgb[k];
            }
            assert(y>=previous);
            previous=y;
        }
    }
    av_free(m);
}

/* A channel on the gamut boundary must not switch off the other two.
 * Check the same display clamp as cb1_hdr10_expert_trim on six RGB/CMY ramps. */
static void check_l8_chroma_ramps(pl_gpu gpu)
{
    enum { steps=72, width=6*steps };
    const struct dvbridge_policy policy={.revision=1,.mode=DVBRIDGE_MODE_HDR10_EXPERT,
        .tv={2600,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
    const double peak=policy.tv.peak_nits;
    float pixels[width][4],out[width][4];
    for(int i=0;i<width;i++){
        const double nits=peak*pow(.0001/peak,1.-(i%steps)/(steps-1.));
        for(int k=0;k<3;k++)pixels[i][k]=((1+i/steps)&(1<<k))?nits/203:0;
        pixels[i][3]=1;
    }
    pl_tex src=reference_texture(gpu,width,1,pixels[0]),dst=reference_texture(gpu,width,1,NULL);
    pl_dispatch dp=pl_dispatch_create(NULL,gpu);
    assert(dp);
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    m->num_ext_blocks=3;
    av_dovi_get_ext(m,0)->l1.max_pq=3849;
    for(int n=0;n<3;n++){
        const unsigned cw=n?4095:0,sg=n==2?4095:2048;
        *av_dovi_get_ext(m,2)=player_led_colour_anchor(49,cw,sg);
        struct cb1_hdr10_expert_plan plan;
        struct dvbridge_cm4_coefficients c;
        assert(cb1_player_led_prepare(&plan,&c,&policy,m,bytes,false));
        assert(c.player_led && c.chroma_base!=1 && (c.saturation_gain>1)==(n==2));
        pl_shader sh=pl_dispatch_begin(dp);
        assert(pl_shader_sample_nearest(sh,pl_sample_src(.tex=src)));
        assert(dvbridge_creative_cm4_shader(sh,&c));
        assert(pl_dispatch_finish(dp,pl_dispatch_params(.shader=&sh,.target=dst)));
        reference_read(gpu,dst,0,0,width,1,out[0]);
        double last=0;
        for(int i=0;i<width;i++){
            double x[3],cpu[3],y=0;
            for(int k=0;k<3;k++)x[k]=203.*pixels[i][k];
            assert(dvbridge_creative_cm4_apply(&c,x,cpu));
            for(int k=0;k<3;k++){
                const double v=203.*out[i][k];
                assert(isfinite(v));
                y+=c.luma[k]*fmax(0,fmin(v,peak));
                const double a=pl_hdr_rescale(PL_HDR_NITS,PL_HDR_PQ,fmax(0,fmin(v,peak)));
                const double b=pl_hdr_rescale(PL_HDR_NITS,PL_HDR_PQ,fmax(0,fmin(cpu[k],peak)));
                if(cpu[k]==0)assert(v==0);
                if(x[0]<.1 && x[1]<.1 && x[2]<.1)assert(fabs(a-b)*3504<.05);
                assert(fabs(a-b)*3504<1);
            }
            if(i%steps)assert(y>=last);
            last=y;
        }
    }
    av_free(m);
    pl_dispatch_destroy(&dp);
    pl_tex_destroy(gpu,&src);
    pl_tex_destroy(gpu,&dst);
}

/* Constant patches at the three cancellation boundaries, after display
 * mapping. The first two inputs come from limited-range PQ triplets
 * (1756,3011,2652) and (1692,3005,2272). The reference uses the exact input
 * texel in binary64, independently of the shader and the HDMI encoder. */
static void check_l8_precision(pl_gpu gpu,struct dvbridge_renderer *r,
                               pl_tex output,pl_tex carrier)
{
    static const struct {
        unsigned cw,sg;
        double nits[3];
    } cases[]={
        {4095,2048,{43.94513182,1370.96311045,534.50546455}},
        {3072,2048,{36.11490421,1349.61684084,192.86534005}},
        {4095,3072,{811.6504626,48.28370941,1345.125223}},
        {4095,3072,{1552.742872,1873.912542,36.41836576}},
        {2304,2048,{1560,260,254.8}},
        {4095,2048,{49.38,676,611}},
        {4095,3072,{121.02,676,611}},
        {4095,2048,{69.02,676,611}},
        {4095,3072,{140.36,676,611}},
        {0,4095,{811.6504626,3.527140088,1345.125223}},
        {2048,3072,{47.4203383,1261.156395,1532.60435}},
        /* Full and partial intersections with the 2600 nit upper face. */
        {2048,3072,{2600,2600,130}},
        {2048,4095,{0,208,2600}},
        {2048,4095,{0,166.4,2080}},
        {2048,3072,{1320,1320,66}},
        {2048,4095,{0,77.5104,968.88}},
        {2048,4095,{0,105.6,1320}},
        {3072,2048,{.1452,23.232,290.4}},
        {0,3072,{.04092*300.96,.00001*300.96,300.96}},
        {0,3072,{.04092*316.8,.00001*316.8,316.8}},
        {2304,2303,{0,23,910}},
        {2304,2304,{0,23,910}},
        {2304,2228,{0,23,910}},
        {2304,2229,{0,23,910}},
        {4095,3072,{44.75,260,235}},
        {4095,3072,{51.95,260,235}},
        {4095,3072,{52.07,260,235}},
        {2112,2048,{1,1100,840}},
        {4095,4095,{52.8,264,52.8}},
        {4095,4023,{50,264,52.8}},
        {4095,4024,{50,264,52.8}},
        /* Cover pure saturation and large PQ steps at the colour axes. */
        {2048,4095,{0,0,1800}},
        {2048,0,{1800,0,0}},
        {4095,4095,{10,300,300}},
        {0,0,{.1,3,3}},
    };
    const float relative=203.f/2600.f;
    const struct pl_shader_var scale={.var=pl_var_float("test_relative"),.data=&relative,.dynamic=true};
    const struct pl_custom_shader store={.input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
        .variables=&scale,.num_variables=1,.body="color.rgb*=test_relative;\n"};
    pl_dispatch dp=pl_dispatch_create(NULL,gpu);
    assert(dp);
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    m->num_ext_blocks=4;
    av_dovi_get_ext(m,0)->l1.max_pq=3849;
    for(unsigned n=0;n<sizeof(cases)/sizeof(cases[0]);n++){
        float patch[8*8*4];
        for(unsigned j=0;j<64;j++){
            for(unsigned k=0;k<3;k++)patch[4*j+k]=cases[n].nits[k]/203.;
            patch[4*j+3]=1;
        }
        pl_tex src=reference_texture(gpu,8,8,patch);
        *av_dovi_get_ext(m,2)=player_led_colour_anchor(28,cases[n].cw,cases[n].sg);
        *av_dovi_get_ext(m,3)=player_led_colour_anchor(49,cases[n].cw,cases[n].sg);
        for(unsigned dv=0;dv<2;dv++){
            struct dvbridge_policy policy={.revision=1,
                .mode=dv?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
                .tv={2600,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
            struct cb1_hdr10_expert_plan p;
            struct dvbridge_cm4_coefficients c;
            assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
            assert(c.player_led && (c.chroma_base!=1 || c.saturation_gain!=1));
            pl_shader sh=pl_dispatch_begin(dp);
            assert(pl_shader_sample_nearest(sh,pl_sample_src(.tex=src)));
            assert(dvbridge_creative_cm4_shader(sh,&c));
            assert(cb1_hdr10_expert_trim(sh,&p.creative,PL_COLOR_PRIM_BT_2020));
            assert(pl_shader_custom(sh,&store));
            assert(pl_dispatch_finish(dp,pl_dispatch_params(.shader=&sh,.target=output)));
            double in[3],rgb[3];
            for(int k=0;k<3;k++)in[k]=patch[k]*203.;
            assert(dvbridge_creative_cm4_apply(&c,in,rgb));
            for(int k=0;k<3;k++)rgb[k]=wire_pq(rgb[k]/2600.,2600.);
            const double y=.2627*rgb[0]+.678*rgb[1]+.0593*rgb[2];
            const double uv[2]={(rgb[2]-y)/1.8814,(rgb[0]-y)/1.4746};
            for(unsigned bits=10;bits<=12;bits+=2){
                uint8_t row[32];
                assert(dvbridge_pack_player_led_422(r,&policy,output,carrier,bits,false));
                read_pack(gpu,carrier,row);
                const int step=1<<(12-bits);
                for(int x=0;x<8;x++){
                    const uint8_t *b=row+4*x;
                    const int yc=(b[1]<<4)|(b[2]&15),cc=(b[0]<<4)|(b[2]>>4);
                    const int yref=lround((256+3504*y)/step)*step;
                    const int cref=lround((2048+3584*uv[x%2])/step)*step;
                    assert(!((yc|cc)&(step-1)) && b[3]==255);
                    assert(abs(yc-yref)<=step && abs(cc-cref)<=step);
                }
            }
        }
        pl_tex_destroy(gpu,&src);
    }
    av_free(m);
    pl_dispatch_destroy(&dp);
}

/* Check the same colours on both sides of the lower gamut intersection.
 * A weak channel can be real even when its neighbour must vanish. */
static void check_l8_faces(pl_gpu gpu,struct dvbridge_renderer *renderer,pl_tex out,pl_tex carrier)
{
    static const struct {
        unsigned peak,id,cw,sg;
        double rgb[3];
    } cases[]={
        /* Identical L8 on either side of the final 0.1 nit. */
        {1000,1,2048,2304,{999.9,0,0}},
        {1000,1,2048,2304,{1000,0,0}},
        {2600,49,4095,4095,{55.46173063,0,0}},
        {2600,49,4095,4095,{0,145.1237233,0}},
        {2600,49,4095,2048,{.00259506,2595.06,.00259506}},
        {2600,49,4095,2048,{.00259636,2596.36,.00259636}},
        {2600,49,0,4095,{19.9642857,1996.42857,19.9642857}},
        {2000,38,2048,4095,{.000019998,1999.8,.000019998}},
        {2485,48,2304,2304,{24.772965,2477.2965,2477.2965}},
        /* The lower face is reached before the upper face releases red. */
        {2485,48,2304,2304,{.002485,2485,2485}},
        {2600,49,2048,2304,{2599.74/4096,2599.74,2599.74}},
        /* Both saturation envelopes end at the same cap. */
        {2485,48,2048,2304,{2481.521,0,0}},
        {2485,48,2048,4095,{1863.75,.0000186375,.0000186375}},
    };
    size_t bytes,unity_bytes;
    AVDOVIMetadata *faces=expert_fixture(&bytes,false);
    faces->num_ext_blocks=3;
    av_dovi_get_ext(faces,0)->l1.max_pq=3849;
    AVDOVIMetadata *unity=player_led_saturation_fixture(&unity_bytes);
    av_dovi_get_ext(unity,0)->l1.max_pq=3079;
    pl_dispatch dp=pl_dispatch_create(NULL,gpu);
    assert(dp);
    for(unsigned n=0;n<sizeof(cases)/sizeof(cases[0]);n++){
        const double peak=cases[n].peak;
        const bool p3=cases[n].id==48;
        float patch[64][4];
        for(unsigned x=0;x<64;x++){
            for(unsigned k=0;k<3;k++)patch[x][k]=cases[n].rgb[k]/203.;
            patch[x][3]=1;
        }
        pl_tex src=reference_texture(gpu,8,8,patch[0]);
        const bool at_peak=cases[n].id==1;
        AVDOVIMetadata *m=at_peak?unity:faces;
        *av_dovi_get_ext(m,2)=player_led_colour_anchor(cases[n].id,cases[n].cw,cases[n].sg);
        if(at_peak)*av_dovi_get_ext(m,3)=player_led_colour_anchor(49,cases[n].cw,cases[n].sg);
        for(unsigned dv=0;dv<2;dv++){
            struct dvbridge_policy policy={.revision=1,
                .mode=dv?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
                .tv={peak,DVBRIDGE_PANEL_OLED,p3?DVBRIDGE_GAMUT_P3_D65:DVBRIDGE_GAMUT_BT2020}};
            struct cb1_hdr10_expert_plan plan;
            struct dvbridge_cm4_coefficients c;
            assert(cb1_player_led_prepare(&plan,&c,&policy,m,at_peak?unity_bytes:bytes,false));
            assert(c.player_led && (c.chroma_base!=1 || c.saturation_gain!=1));
            const float scale=203./peak;
            const struct pl_shader_var var={.var=pl_var_float("test_scale"),.data=&scale,.dynamic=true};
            pl_shader sh=pl_dispatch_begin(dp);
            assert(pl_shader_sample_nearest(sh,pl_sample_src(.tex=src)));
            assert(dvbridge_creative_cm4_shader(sh,&c));
            assert(pl_shader_custom(sh,&(struct pl_custom_shader){.input=PL_SHADER_SIG_COLOR,
                .output=PL_SHADER_SIG_COLOR,.variables=&var,.num_variables=1,
                .body="color.rgb*=test_scale;\n"}));
            assert(pl_dispatch_finish(dp,pl_dispatch_params(.shader=&sh,.target=out)));
            double in[3],cpu[3];
            for(int k=0;k<3;k++)in[k]=patch[0][k]*203.;
            assert(dvbridge_creative_cm4_apply(&c,in,cpu));
            float mapped[4],expected[32]={0};
            reference_read(gpu,out,0,0,1,1,mapped);
            for(unsigned k=0;k<3;k++){
                if(p3 && cases[n].cw==2048){
                    assert(c.saturation_gain>1 && c.saturation_limit<1);
                    assert(cpu[k]==in[k]);
                }
                if(cpu[k]==0)assert(mapped[k]==0);
                assert(fabs(wire_pq(mapped[k],peak)-wire_pq(cpu[k]/peak,peak))*3504<.5);
            }
            for(unsigned x=0;x<8;x++)
                for(unsigned k=0;k<3;k++)expected[4*x+k]=cpu[k]/peak;
            for(unsigned bits=10;bits<=12;bits+=2){
                uint8_t row[32];
                assert(dvbridge_pack_player_led_422(renderer,&policy,out,carrier,bits,false));
                read_pack(gpu,carrier,row);
                check_pack_codes(expected,row,bits,&policy,true);
            }
        }
        pl_tex_destroy(gpu,&src);
    }
    pl_dispatch_destroy(&dp);
    av_free(unity);
    av_free(faces);
}

static void check_l8_display_basis(pl_gpu gpu,struct dvbridge_renderer *r,
    const struct dvbridge_policy *base,const AVDOVIMetadata *meta,size_t bytes,
    pl_tex output,pl_tex carrier)
{
    struct pl_frame source=source_frame(gpu,8,8,true);
    struct dvbridge_policy policy;
    AVDOVIMetadata *m=av_memdup(meta,bytes);
    assert(m);
    uint8_t packed[3][2][32];
    /* With equivalent projected controls the following invariant applies. */
    /* Changing only the L8 anchor gamut must not change any video code.
     * Check both transports and ensure the trim actually affects the ramp. */
    m->num_ext_blocks=2;
    for(unsigned dv=0;dv<2;dv++){
        policy=(struct dvbridge_policy){.revision=1,
            .mode=dv?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
            .tv={1000,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
        for(unsigned pass=0;pass<3;pass++){
            const unsigned id=pass==1?48:49;
            *av_dovi_get_ext(m,1)=player_led_colour_anchor(id,pass?2304:2048,pass?2304:2048);
            struct dvbridge_creative_plan applied;
            assert(dvbridge_render_player_led(r,&policy,&source,m,bytes,1,NAN,output,&applied)==CB1_MASTER_READY);
            assert(applied.cm4_lower.target.display_index==id);
            for(unsigned depth=0;depth<2;depth++){
                assert(dvbridge_pack_player_led_422(r,&policy,output,carrier,10+2*depth,false));
                read_pack(gpu,carrier,packed[pass][depth]);
            }
        }
        for(unsigned depth=0;depth<2;depth++){
            assert(memcmp(packed[0][depth],packed[2][depth],32));
            /* The P3 master lies below this screen in X. Only the
             * BT.2020 trim is active, despite identical peak codes. */
            assert(!memcmp(packed[0][depth],packed[1][depth],32));
        }
    }
    /* The direct HDR10 path has a nominal BT.2020 carrier and a P3
     * display. Include the last sample, which exceeds unity in linear R. */
    policy=*base;
    policy.mode=DVBRIDGE_MODE_HDR10_EXPERT;
    policy.expert_black_nits=0;
    const double p3[]={.68,.32,.265,.69,.15,.06};
    memcpy(policy.lldv_primaries,p3,sizeof p3);
    const struct dvbridge_identity id={7,1,policy.revision};
    const struct dvbridge_geometry g={8,8,0,0,8,8,8,8};
    const pl_matrix3x3 matrix=pl_get_color_mapping_matrix(pl_raw_primaries_get(PL_COLOR_PRIM_DISPLAY_P3),
        pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020),PL_INTENT_RELATIVE_COLORIMETRIC);
    for(unsigned n=0;n<3;n++){
        *av_dovi_get_ext(m,1)=player_led_colour_anchor(48,n==1?2304:2048,n==2?2304:2048);
        float graded[32],direct[32];
        assert(dvbridge_render_player_led(r,&policy,&source,m,bytes,1,NAN,output,NULL)==CB1_MASTER_READY);
        reference_read(gpu,output,0,0,8,1,graded);
        assert(dvbridge_render_hdr10_policy_rgb(r,&policy,&id,&source,m,bytes,1,0,g));
        reference_read(gpu,dvbridge_render_texture(r),0,0,8,1,direct);
        for(unsigned x=0;x<8;x++)for(unsigned c=0;c<3;c++){
            double linear=0;
            for(unsigned k=0;k<3;k++)linear+=matrix.m[c][k]*graded[4*x+k];
            assert(fabs(wire_pq(linear,policy.tv.peak_nits)-direct[4*x+c])<1.0/4095);
        }
        dvbridge_render_policy_cancel(r);
    }
    av_free(m);
    free_source(gpu,source);
}

/* An explicit neutral BT.2020 master cannot move a home grade, including
 * when nominal 2000 nits is represented by its rounded PQ word. */
static void check_home_colour_codes(pl_gpu gpu,struct dvbridge_renderer *r,
    const struct dvbridge_policy *base,const AVDOVIMetadata *meta,size_t bytes,
    pl_tex output,pl_tex carrier)
{
    struct pl_frame src=source_frame(gpu,8,8,true);
    AVDOVIMetadata *m=av_memdup(meta,bytes);
    assert(m);
    av_dovi_get_color(m)->source_max_pq=3388;
    *av_dovi_get_ext(m,2)=(AVDOVIDmData){.level=9,.l9={.source_primary_index=2},
        .dvbridge_raw_magic=0x41424456,.dvbridge_original_length=1,.dvbridge_original_bytes={2}};
    *av_dovi_get_ext(m,3)=player_led_colour_anchor(38,2048,2048);
    struct dvbridge_identity id={7,0,base->revision};
    for(unsigned dv=0;dv<2;dv++)
    for(unsigned bits=10;bits<=12;bits+=2){
        struct dvbridge_policy p=*base;
        p.tv.peak_nits=600;
        uint8_t packed[3][32];
        for(unsigned pass=0;pass<3;pass++){
            *av_dovi_get_ext(m,1)=player_led_colour_anchor(1,pass?2507:2048,pass?2500:2048);
            m->num_ext_blocks=pass==2?4:3;
            if(dv){
                assert(dvbridge_render_player_led(r,&p,&src,m,bytes,1,NAN,output,NULL)==CB1_MASTER_READY);
                assert(dvbridge_pack_player_led_422(r,&p,output,carrier,bits,false));
            }else{
                p.mode=DVBRIDGE_MODE_HDR10_EXPERT;
                p.expert_output_bits=bits;
                p.expert_output_limited=true;
                ++id.picture;
                assert(dvbridge_render_hdr10_policy_rgb(r,&p,&id,&src,m,bytes,1,1,
                    (struct dvbridge_geometry){8,8,0,0,8,8,8,8}));
                assert(dvbridge_render_hdr10_policy_pack422_depth(r,carrier,bits));
                assert(dvbridge_render_policy_commit(r,&id,carrier));
            }
            read_pack(gpu,carrier,packed[pass]);
        }
        assert(memcmp(packed[0],packed[1],32));
        assert(!memcmp(packed[1],packed[2],32));
    }
    av_free(m);
    free_source(gpu,src);
}

/* Equal PQ distances are not equal distances on the chroma axis. */
static void check_l8_colour_midpoint(pl_gpu gpu,struct dvbridge_renderer *r,
    const struct dvbridge_policy *base,const AVDOVIMetadata *meta,size_t bytes,
    pl_tex output,pl_tex carrier)
{
    struct pl_frame source=source_frame(gpu,8,8,true);
    struct dvbridge_policy policy=*base;
    policy.tv.peak_nits=774.868977983048; /* PQ 2965, halfway between 2851 and 3079. */
    AVDOVIMetadata *m=av_memdup(meta,bytes);
    assert(m);
    m->num_ext_blocks=3;
    uint8_t packed[3][2][32];
    for(unsigned field=0;field<2;field++){
        for(unsigned pass=0;pass<3;pass++){
            const unsigned lo=pass==0?2048:pass==1?3072:1024;
            const unsigned hi=pass==0?2048:3072;
            *av_dovi_get_ext(m,1)=player_led_colour_anchor(28,field?2048:lo,field?lo:2048);
            *av_dovi_get_ext(m,2)=player_led_colour_anchor(49,field?2048:hi,field?hi:2048);
            struct dvbridge_creative_plan applied;
            assert(dvbridge_render_player_led(r,&policy,&source,m,bytes,1,NAN,output,&applied)==CB1_MASTER_READY);
            assert(applied.cm4_weight==.5);
            assert(fabs(applied.cm4_colour[field]-(pass==1?33.81:pass==2?-33.81:0))<.25);
            assert(applied.cm4_colour[1-field]==0);
            float rgb[32];
            reference_read(gpu,output,0,0,8,1,rgb);
            for(unsigned depth=0;depth<2;depth++){
                const unsigned bits=10+2*depth;
                assert(dvbridge_pack_player_led_422(r,&policy,output,carrier,bits,false));
                read_pack(gpu,carrier,packed[pass][depth]);
                check_pack_oracle(rgb,packed[pass][depth],bits,&policy);
            }
        }
        for(unsigned depth=0;depth<2;depth++){
            assert(memcmp(packed[0][depth],packed[1][depth],32));
            assert(memcmp(packed[0][depth],packed[2][depth],32));
            assert(memcmp(packed[1][depth],packed[2][depth],32));
        }
    }
    /* The only HDR trim is authored for BT.2020. Keep it when the target
     * is P3 and account for the display peak in the display basis. */
    policy=(struct dvbridge_policy){.revision=1,.mode=DVBRIDGE_MODE_HDR10_EXPERT,
        .tv={1000,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_P3_D65}};
    m->num_ext_blocks=3;
    *av_dovi_get_ext(m,2)=(AVDOVIDmData){.level=9,.l9={.source_primary_index=2},
        .dvbridge_raw_magic=0x41424456,.dvbridge_original_length=1,.dvbridge_original_bytes={2}};
    for(int pass=0;pass<2;pass++){
        *av_dovi_get_ext(m,1)=player_led_colour_anchor(49,pass?4095:2048,2304);
        struct dvbridge_creative_plan applied;
        assert(dvbridge_render_player_led(r,&policy,&source,m,bytes,1,NAN,output,&applied)==CB1_MASTER_READY);
        assert(applied.cm4_lower.target.display_index==49 && applied.l8_coverage.applied==(pass?24:16));
        assert(dvbridge_pack_player_led_422(r,&policy,output,carrier,12,false));
        read_pack(gpu,carrier,packed[pass][0]);
    }
    assert(memcmp(packed[0][0],packed[1][0],32));
    av_free(m);
    free_source(gpu,source);
}

static void check_asymmetric(pl_gpu gpu,struct dvbridge_renderer *r,const struct dvbridge_policy *policy,
    AVDOVIMetadata *meta,size_t bytes,pl_tex output,pl_tex carrier,const struct dvbridge_curve_config *curve)
{
    struct pl_frame source=source_frame(gpu,8,8,true);
    uint8_t packed[2][2][32];
    for(unsigned mode=0;mode<2;mode++){
        assert(dvbridge_render_player_led_curve(r,policy,&source,meta,bytes,1,NAN,output,NULL,
            mode?curve:NULL)==CB1_MASTER_READY);
        float rgb[32];
        reference_read(gpu,output,0,0,8,1,rgb);
        for(unsigned depth=0;depth<2;depth++){
            unsigned bits=10+2*depth;
            assert(dvbridge_pack_player_led_422(r,policy,output,carrier,bits,false));
            read_pack(gpu,carrier,packed[mode][depth]);
            check_pack_oracle(rgb,packed[mode][depth],bits,policy);
        }
    }
    assert(memcmp(packed[0][0],packed[1][0],32) && memcmp(packed[0][1],packed[1][1],32));
    free_source(gpu,source);
}

/* Advanced runs in the EDID's actual RGB-linear volume after CM4, and
 * is independent of GUI blending and 4:2:2 transport precision. */
static void check_advanced_target(pl_gpu gpu,struct dvbridge_renderer *r,
    const struct dvbridge_policy *base, const struct pl_frame *source, AVDOVIMetadata *meta,
    size_t bytes,pl_tex output,pl_tex carrier)
{
    struct dvbridge_policy policy=*base;
    policy.tv.peak_nits=2300.125;
    const double xy[]={.68,.32,.265,.69,.15,.06};
    memcpy(policy.lldv_primaries,xy,sizeof xy);
    const struct pl_raw_primaries prim=cb1_display_primaries(&policy);
    const pl_matrix3x3 xyz=pl_get_rgb2xyz_matrix(&prim);
    struct dvbridge_curve_config profile={.revision=policy.revision,.source_hdr=true,.output_hdr10=true,
        .target_nits=(float)policy.tv.peak_nits,.sdr_white_nits=203,.gamut=policy.tv.gamut,
        .profile_id=35,.profile_revision=1,
        .processing={.profile_id=35,.profile_revision=1,.quick={.white_nits=203,.peak_nits=1000,.domain_nits=(float)policy.tv.peak_nits,
            .shadow_end_nits=203,.shadow_strength=.7,.highlight_start_nits=400,.highlight_strength=.5}}};
    struct dvbridge_creative_plan plain,changed;
    void *saved=av_memdup(meta,bytes);assert(saved);
    float a[32],b[32],again[32],gui_a[32],gui_b[32];
    const float peak=profile.target_nits;
    for(unsigned zero=0;zero<=1;zero++){
        policy.expert_black_nits=zero?0:.95;
        profile.black_nits=profile.processing.quick.black_nits=(float)policy.expert_black_nits;
        assert(dvbridge_render_player_led(r,&policy,source,meta,bytes,1,1,output,&plain)==CB1_MASTER_READY);
        reference_read(gpu,output,0,0,8,1,a);
        assert(dvbridge_render_player_led_curve(r,&policy,source,meta,bytes,1,1,output,&changed,&profile)==CB1_MASTER_READY);
        reference_read(gpu,output,0,0,8,1,b);
        assert(memcmp(a,b,sizeof a));
        assert(plain.source_hash==changed.source_hash &&
               plain.preserved_levels==changed.preserved_levels &&
               plain.applied_levels==changed.applied_levels);
        for(unsigned i=0;i<8;i++){
            double before=0,after=0;
            for(unsigned c=0;c<3;c++){
                before+=a[4*i+c]*xyz.m[1][c]*peak;
                after +=b[4*i+c]*xyz.m[1][c]*peak;
            }
            assert(fabs(after-quick_nits_reference(&profile.processing.quick,before))<.2);
        }
        assert(fabsf(a[0]-b[0])*peak<.2f);
        assert(zero ? a[0]==0 && b[0]==0 : a[0]>0 && b[0]>0);
        uint8_t row[32];
        for(unsigned bits=10;bits<=12;bits+=2){
            assert(dvbridge_pack_player_led_422(r,&policy,output,carrier,bits,false));
            read_pack(gpu,carrier,row);
            // Neutral source is also qualified by the asymmetric source below.
            for(unsigned i=0;i<8;i++){
                unsigned y=(row[4*i+1]<<4)|(row[4*i+2]&15);
                unsigned c=(row[4*i]<<4)|(row[4*i+2]>>4);
                assert(row[4*i+3]==255 && y>=256 && y<=3760 && c>=256 && c<=3840);
                assert(bits==12 || !((y|c)&3));
            }
        }
        // Stale anchor/target and gamut are refused before rendering anything.
        struct dvbridge_curve_config bad=profile;
        bad.processing.quick.black_nits+=.01f;
        assert(dvbridge_render_player_led_curve(r,&policy,source,meta,bytes,1,1,output,NULL,&bad)==CB1_MASTER_INVALID);
        bad=profile;bad.black_nits+=.01f;
        assert(dvbridge_render_player_led_curve(r,&policy,source,meta,bytes,1,1,output,NULL,&bad)==CB1_MASTER_INVALID);
        bad=profile;bad.gamut=DVBRIDGE_GAMUT_BT709;
        assert(dvbridge_render_player_led_curve(r,&policy,source,meta,bytes,1,1,output,NULL,&bad)==CB1_MASTER_INVALID);
        bad=profile;bad.processing.quick.domain_nits=2300;
        assert(dvbridge_render_player_led_curve(r,&policy,source,meta,bytes,1,1,output,NULL,&bad)==CB1_MASTER_INVALID);
        bad=profile;bad.revision++;
        assert(dvbridge_render_player_led_curve(r,&policy,source,meta,bytes,1,1,output,NULL,&bad)==CB1_MASTER_INVALID);
        bad=profile;bad.processing.quick.peak_nits=3000;
        assert(dvbridge_render_player_led_curve(r,&policy,source,meta,bytes,1,1,output,NULL,&bad)==CB1_MASTER_UNSUPPORTED);
        reference_read(gpu,output,0,0,8,1,again);
        assert(!memcmp(again,b,sizeof b));
        assert(dvbridge_render_player_led(r,&policy,source,meta,bytes,1,1,output,NULL)==CB1_MASTER_READY);
        reference_read(gpu,output,0,0,8,1,again);
        assert(!memcmp(a,again,sizeof a));
    }
    // Both opaque and translucent UI remain outside the film correction.
    uint8_t swatch[8*8*4]={0};
    for(unsigned y=0;y<8;y++)for(unsigned c=0;c<4;c++){
        swatch[(y*8+4)*4+c]=255;
        swatch[(y*8+5)*4+c]=c==3?128:255;
    }
    const float endpoints[]={0,1};
    pl_tex gui_tex=pl_tex_create(gpu,pl_tex_params(.w=8,.h=8,.format=pl_find_named_fmt(gpu,"rgba8"),
        .sampleable=true,.initial_data=swatch));
    pl_tex degamma=pl_tex_create(gpu,pl_tex_params(.w=2,.h=1,.format=pl_find_fmt(gpu,PL_FMT_FLOAT,1,16,32,PL_FMT_CAP_SAMPLEABLE|PL_FMT_CAP_LINEAR),
        .sampleable=true,.initial_data=endpoints));
    assert(gui_tex && degamma);
    const struct dvbridge_native_overlay gui={.texture=gui_tex,.degamma=degamma};
    assert(dvbridge_render_player_led_gui(r,&policy,source,meta,bytes,1,1,output,&gui,NULL)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,1,gui_a);
    assert(dvbridge_render_player_led_gui_curve(r,&policy,source,meta,bytes,1,1,output,&gui,NULL,&profile)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,1,gui_b);
    for(unsigned i=0;i<8;i++)for(unsigned c=0;c<3;c++){
        const float alpha=i==4?1:i==5?128.f/255.f:0;
        const float expected=gui_a[4*i+c]+(b[4*i+c]-a[4*i+c])*(1-alpha);
        assert(fabsf(gui_b[4*i+c]-expected)<2e-5f);
    }
    pl_tex_destroy(gpu,&gui_tex);pl_tex_destroy(gpu,&degamma);

    // An imported 1D grid follows analytic calibration, not the other way
    // around; sample the same fully transformed film before compositing UI.
    static const float lut[]={.03f,.02f,.01f,.9f,.8f,.7f};
    profile.processing.mask=PL_CB1_TWEAK_BIT(PL_CB1_TWEAK_RED_GAIN)|PL_CB1_TWEAK_BIT(PL_CB1_TWEAK_GAMMA);
    profile.processing.values[PL_CB1_TWEAK_RED_GAIN]=1.2f;
    profile.processing.values[PL_CB1_TWEAK_GAMMA]=1.2f;
    profile.processing.lut=lut;profile.processing.lut_count=2;
    for(unsigned c=0;c<3;c++)profile.processing.lut_max[c]=1;
    assert(dvbridge_render_player_led_curve(r,&policy,source,meta,bytes,1,1,output,NULL,&profile)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,1,again);
    for(unsigned i=0;i<8;i++)for(unsigned c=0;c<3;c++){
        double x=fmin(1,fmax(0,b[4*i+c]*(c==0?1.2:1)));
        const double expected=lut[c]+pow(x,1/1.2)*(lut[c+3]-lut[c]);
        assert(fabs(again[4*i+c]-expected)<2e-5);
    }
    assert(!memcmp(saved,meta,bytes));

    // An intentional creative black lift cannot affect the L5 mask.
    *av_dovi_get_ext(meta,meta->num_ext_blocks++)=(AVDOVIDmData){.level=5,.l5={
        .left_offset=2,.right_offset=2,.top_offset=1,.bottom_offset=1}};
    assert(dvbridge_render_player_led_curve(r,&policy,source,meta,bytes,1,1,output,NULL,&profile)==CB1_MASTER_READY);
    float masked[8*8*4];
    reference_read(gpu,output,0,0,8,8,masked);
    for(unsigned y=0;y<8;y++)for(unsigned x=0;x<8;x++)for(unsigned c=0;c<3;c++){
        bool inside=x>=2 && x<6 && y>=1 && y<7;
        assert(inside ? masked[(y*8+x)*4+c]>0 : masked[(y*8+x)*4+c]==0);
    }
    struct dvbridge_geometry uhd={3840,2160,0,0,3840,2160,3840,2160,.ignore_l5=true};
    assert(dvbridge_reference_curve_geometry_supported(DVBRIDGE_MODE_MASTER_REFERENCE,uhd));
    assert(dvbridge_reference_curve_geometry_supported(DVBRIDGE_MODE_STANDARD,uhd));
    // The disabled route must derive protection from the picture only. Flip
    // aspect ratio every frame, with deliberately contradictory L5 offsets.
    struct dvbridge_geometry g={8,8,0,0,8,8,8,8,.ignore_l5=true};
    const unsigned borders[][4]={{0,0,1,2},{2,1,0,0},{1,2,2,1},{0,0,0,0}};
    for (unsigned f=0;f<4;f++) {
        const unsigned *edge=borders[f];
        struct pl_frame image=source_frame(gpu,8,8,false);
        struct pl_tex_params params=image.planes[0].texture->params;
        pl_tex_destroy(gpu,&image.planes[0].texture);
        uint16_t y[8][8];
        for (unsigned row=0;row<8;row++) for (unsigned x=0;x<8;x++) {
            bool inside=row>=edge[2] && row<8-edge[3] && x>=edge[0] && x<8-edge[1];
            y[row][x]=inside && (row!=4 || x!=4) ? 512<<6 : 0;
        }
        params.initial_data=y;
        image.planes[0].texture=pl_tex_create(gpu,&params);
        assert(dvbridge_profile_picture_area(r,&image,meta,bytes,&g));
        assert(!memcmp(g.picture_bars,edge,sizeof(g.picture_bars)));
        float actual[8*8*4];
        assert(dvbridge_render_player_led_frame(r,&policy,&image,meta,bytes,1,1,output,NULL,
            NULL,NULL,NULL,&profile,&g)==CB1_MASTER_READY);
        reference_read(gpu,output,0,0,8,8,actual);
        for(unsigned row=0;row<8;row++)for(unsigned x=0;x<8;x++)for(unsigned c=0;c<3;c++){
            bool inside=row>=edge[2] && row<8-edge[3] && x>=edge[0] && x<8-edge[1];
            float value=actual[(row*8+x)*4+c];
            assert(inside ? value>0 : value==0);
        }
        free_source(gpu,image);
    }
    *av_dovi_get_ext(meta,meta->num_ext_blocks)=*av_dovi_get_ext(meta,meta->num_ext_blocks-1);
    meta->num_ext_blocks++;
    assert(dvbridge_render_player_led_curve(r,&policy,source,meta,bytes,1,1,output,NULL,&profile)==CB1_MASTER_READY);
    float recovered[8*8*4];
    reference_read(gpu,output,0,0,8,8,recovered);
    assert(!memcmp(recovered,masked,sizeof(recovered)));

    meta->num_ext_blocks--;
    av_dovi_get_ext(meta,meta->num_ext_blocks-1)->l5=(AVDOVIDmLevel5){.top_offset=4,.bottom_offset=4};
    assert(dvbridge_render_player_led_curve(r,&policy,source,meta,bytes,1,1,output,NULL,&profile)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,8,recovered);
    memcpy(meta,saved,bytes);av_free(saved);
    assert(dvbridge_render_player_led_curve(r,&policy,source,meta,bytes,1,1,output,NULL,&profile)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,8,masked);
    assert(!memcmp(recovered,masked,sizeof(recovered)));

    // Color-dependent packing oracle on asymmetric input, with a custom EDID.
    check_asymmetric(gpu,r,&policy,meta,bytes,output,carrier,&profile);
}

/* Full residual is paired, not accepted merely because a base picture exists.
 * MEL and true no-EL P5 are independent paths through the same processing. */
static void check_fel(pl_gpu gpu,struct dvbridge_renderer *r,const struct pl_frame *base,
    const struct dvbridge_policy *policy,AVDOVIMetadata *meta,size_t bytes,pl_tex output,
    const struct dvbridge_curve_config *profile,pl_tex carrier)
{
    void *saved=av_memdup(meta,bytes);assert(saved);
    AVDOVIRpuDataHeader *h=av_dovi_get_header(meta);
    h->vdr_rpu_profile=1;h->bl_video_full_range_flag=0;h->disable_residual_flag=0;
    av_dovi_get_color(meta)->signal_color_space=0;
    av_dovi_get_color(meta)->ycc_to_rgb_offset[0]=(AVRational){1,16};
    for(unsigned c=0;c<3;c++)av_dovi_get_mapping(meta)->nlq[c]=(AVDOVINLQParams){
        .vdr_in_max=2048,.nlq_offset=512,.linear_deadzone_slope=16};
    struct pl_frame el=source_frame(gpu,8,8,false),source=*base;
    source.enhancement_layer=&el;
    assert(dvbridge_render_player_led_curve(r,policy,base,meta,bytes,1,1,output,NULL,profile)==CB1_MASTER_INVALID);
    assert(dvbridge_render_player_led_curve(r,policy,&source,meta,bytes,1,2,output,NULL,profile)==CB1_MASTER_INVALID);
    float a[32],b[32],again[32];
    assert(dvbridge_render_player_led(r,policy,&source,meta,bytes,1,1,output,NULL)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,1,a);
    assert(dvbridge_render_player_led_curve(r,policy,&source,meta,bytes,1,1,output,NULL,profile)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,1,b);
    assert(memcmp(a,b,sizeof a));
    assert(dvbridge_render_player_led(r,policy,&source,meta,bytes,1,1,output,NULL)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,1,again);
    assert(!memcmp(a,again,sizeof a));
    // Alternating chroma exposes reconstruction on the wrong grid.
    uint16_t uv[4*4*2];
    for(unsigned i=0;i<32;i++)uv[i]=(i%4<2?480:544)<<6;
    pl_tex old=source.planes[1].texture;
    source.planes[1].texture=pl_tex_create(gpu,pl_tex_params(.w=4,.h=4,.format=old->params.format,
        .sampleable=true,.initial_data=uv));
    assert(source.planes[1].texture);
    assert(dvbridge_render_player_led(r,policy,&source,meta,bytes,1,1,output,NULL)==CB1_MASTER_READY);
    float linear[32];
    reference_read(gpu,output,0,0,8,1,linear);
    const struct dvbridge_policy hdr={.revision=policy->revision,.mode=DVBRIDGE_MODE_HDR10_EXPERT,
        .expert_black_nits=policy->expert_black_nits,
        .tv={1000,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
    const struct dvbridge_identity id={1,1,hdr.revision};
    const struct dvbridge_geometry geometry={8,8,0,0,8,8,8,8};
    assert(dvbridge_render_hdr10_policy_rgb(r,&hdr,&id,&source,meta,bytes,1,1,geometry));
    assert(dvbridge_render_policy_output(r)->fel_reconstructed);
    float pq[32];
    reference_read(gpu,dvbridge_render_texture(r),0,0,8,1,pq);
    for(unsigned i=0;i<32;i++)
        if(i%4!=3)assert(fabs(wire_pq(linear[i],hdr.tv.peak_nits)-pq[i]) < 1.0/4095);
    assert(!dvbridge_render_hdr10_policy_pack422_depth(r,carrier,8));
    assert(!dvbridge_render_hdr10_policy_pack422_depth(r,carrier,11));
    assert(dvbridge_render_hdr10_policy_pack422(r,carrier));
    uint8_t raster[32],compute[32],ten[32];
    read_pack(gpu,carrier,raster);
    assert(dvbridge_render_hdr10_policy_pack422_depth(r,carrier,10));
    read_pack(gpu,carrier,ten);
    assert(memcmp(ten,raster,sizeof ten));
    for(unsigned i=0;i<32;i+=4){
        assert((ten[i+2]&0x33)==0 && ten[i+3]==255);
        const int y=(ten[i+1]<<4)+(ten[i+2]&15);
        const int c=(ten[i]<<4)+(ten[i+2]>>4);
        assert(abs(y-((raster[i+1]<<4)+(raster[i+2]&15)))<=2);
        assert(abs(c-((raster[i]<<4)+(raster[i+2]>>4)))<=2);
    }
    if(gpu->glsl.gles && gpu->glsl.version>=310){
        GLuint name;
        glGenTextures(1,&name);
        glBindTexture(GL_TEXTURE_2D,name);
        glTexStorage2D(GL_TEXTURE_2D,1,GL_RGBA8,8,8);
        glBindTexture(GL_TEXTURE_2D,0);
        pl_tex packed=pl_opengl_wrap(gpu,pl_opengl_wrap_params(
            .texture=name,.target=GL_TEXTURE_2D,.iformat=GL_RGBA8,.width=8,.height=8));
        assert(packed && dvbridge_render_hdr10_policy_pack422(r,packed));
        read_pack(gpu,packed,compute);
        assert(!memcmp(raster,compute,sizeof raster));
        assert(dvbridge_render_hdr10_policy_pack422_depth(r,packed,10));
        read_pack(gpu,packed,compute);
        assert(!memcmp(ten,compute,sizeof ten));
        pl_tex_destroy(gpu,&packed);
        glDeleteTextures(1,&name);
    }
    dvbridge_render_policy_cancel(r);
    for(unsigned depth=10;depth<=12;depth+=2){
        struct dvbridge_policy grid=hdr;
        grid.expert_output_bits=depth;
        grid.expert_output_limited=false;
        assert(dvbridge_render_hdr10_policy_rgb(r,&grid,&id,&source,meta,bytes,1,1,geometry));
        assert(!dvbridge_render_hdr10_policy_pack422_depth(r,carrier,depth));
        assert(!dvbridge_render_policy_commit(r,&id,carrier));
        dvbridge_render_policy_cancel(r);
        grid.expert_output_limited=true;
        uint8_t expected[32];
        assert(dvbridge_render_hdr10_policy_rgb(r,&grid,&id,&source,meta,bytes,1,1,geometry));
        assert(dvbridge_render_hdr10_policy_pack422_depth(r,carrier,depth));
        read_pack(gpu,carrier,expected);
        dvbridge_render_policy_cancel(r);
        assert(dvbridge_render_hdr10_policy_rgb(r,&grid,&id,&source,meta,bytes,1,1,geometry));
        assert(!dvbridge_render_hdr10_policy_pack422_depth(r,carrier,depth==10 ? 12 : 10));
        assert(!dvbridge_render_policy_commit(r,&id,carrier));
        assert(dvbridge_render_hdr10_policy_pack422_depth(r,carrier,depth));
        read_pack(gpu,carrier,compute);
        assert(!memcmp(expected,compute,sizeof expected));
        dvbridge_render_policy_cancel(r);
    }
    pl_tex_destroy(gpu,&source.planes[1].texture);
    source.planes[1].texture=old;
    for(unsigned c=0;c<3;c++)av_dovi_get_mapping(meta)->nlq[c]=(AVDOVINLQParams){.vdr_in_max=4096};
    assert(dvbridge_render_player_led(r,policy,base,meta,bytes,1,1,output,NULL)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,1,again);
    assert(memcmp(a,again,sizeof a)); // Residual contributed to the paired image.
    assert(dvbridge_render_player_led_curve(r,policy,base,meta,bytes,1,1,output,NULL,profile)==CB1_MASTER_READY);
    memcpy(meta,saved,bytes);
    av_free(saved);free_source(gpu,el);
}

static void check_lldv_edid_grid_trims(void)
{
    const double bt2020[]={181/256.0,75/256.0,44/256.0,204/256.0,34/256.0,12/256.0};
    const double p3[]={174/256.0,82/256.0,68/256.0,177/256.0,38/256.0,15/256.0};
    double near[6];
    memcpy(near,bt2020,sizeof near);
    near[0]=180/256.0;
    assert(dvbridge_lldv_trim_gamut(near)==DVBRIDGE_GAMUT_UNSET);
    assert(dvbridge_lldv_trim_gamut(p3)==DVBRIDGE_GAMUT_P3_D65);
    struct dvbridge_policy policy={.revision=1,.mode=DVBRIDGE_MODE_PLAYER_LED,
        .tv={1500,DVBRIDGE_PANEL_UNSET,DVBRIDGE_GAMUT_BT2020},.lldv_edid_generation=1,
        .lldv_edid_version=2,.lldv_trim_gamut=dvbridge_lldv_trim_gamut(bt2020),
        // The normal EDID path fits the quantized primaries to the carrier.
        .lldv_primaries={.7070015986906508,.29293716108033696,.1710591397306369,
                         .7960058260892722,.1328125,.046875}};
    assert(policy.lldv_trim_gamut==DVBRIDGE_GAMUT_BT2020);

    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    for(unsigned order=0;order<2;order++){
        AVDOVIDmData *a=av_dovi_get_ext(m,1+order),*b=av_dovi_get_ext(m,2-order);
        *a=player_led_l8(2304,2048);
        a->l8.target_display_index=a->dvbridge_original_bytes[0]=37;
        *b=player_led_l8(1792,2048);
        b->l8.target_display_index=b->dvbridge_original_bytes[0]=38;
        m->num_ext_blocks=3;
        struct cb1_hdr10_expert_plan render;
        struct dvbridge_cm4_coefficients coeff;
        assert(cb1_player_led_prepare(&render,&coeff,&policy,m,bytes,false));
        assert(render.creative.cm4_upper.present && render.creative.cm4_upper.target.display_index==38);

        // A custom BT.2020 anchor must compete at the same rank as a preset.
        AVDOVIDmData *custom=av_dovi_get_ext(m,3),*target=av_dovi_get_ext(m,4);
        *custom=player_led_l8(2048,2048);
        custom->l8.target_display_index=custom->dvbridge_original_bytes[0]=20;
        *target=(AVDOVIDmData){.level=10,.l10={.target_display_index=20,.target_max_pq=3079,
            .target_primary_index=2},.dvbridge_raw_magic=0x41424456,.dvbridge_original_length=5,
            .dvbridge_original_bytes={20,0xc0,0x70,0,2}};
        m->num_ext_blocks=5;
        assert(cb1_player_led_prepare(&render,&coeff,&policy,m,bytes,false));
        const struct dvbridge_creative_plan *plan=&render.creative;
        assert(plan->cm4_lower.present && plan->cm4_lower.target.display_index==20);
        assert(plan->cm4_upper.present && plan->cm4_upper.target.display_index==38);
        assert(plan->cm4_weight>0 && plan->cm4_weight<1);

        target->l10.target_primary_index=target->dvbridge_original_bytes[4]=0;
        assert(cb1_player_led_prepare(&render,&coeff,&policy,m,bytes,false));
        assert(!plan->cm4_lower.present && plan->cm4_upper.target.display_index==38);
    }
    av_free(m);
}

static AVDOVIDmData l10_xyz(unsigned id,const double xy[6],double wx,double wy)
{
    AVDOVIDmData e={.level=10,.l10={.target_display_index=id,.target_max_pq=3485,
        .target_primary_index=255},.dvbridge_raw_magic=0x41424456,.dvbridge_original_length=21,
        .dvbridge_original_bytes={id,3485>>4,(3485&15)<<4,0,255}};
    AVCIExy *out[]={&e.l10.target_display_primaries.prim.r,&e.l10.target_display_primaries.prim.g,
        &e.l10.target_display_primaries.prim.b,&e.l10.target_display_primaries.wp};
    const double coordinates[]={xy[0],xy[1],xy[2],xy[3],xy[4],xy[5],wx,wy};
    for(unsigned i=0;i<4;i++){
        const unsigned x=lround(coordinates[2*i]*32767),y=lround(coordinates[2*i+1]*32767);
        out[i]->x=(AVRational){x,32767};
        out[i]->y=(AVRational){y,32767};
        e.dvbridge_original_bytes[5+4*i]=x>>8;
        e.dvbridge_original_bytes[6+4*i]=x;
        e.dvbridge_original_bytes[7+4*i]=y>>8;
        e.dvbridge_original_bytes[8+4*i]=y;
    }
    return e;
}

static AVDOVIDmData l8_target(unsigned id,unsigned slope)
{
    AVDOVIDmData e=player_led_l8(slope,2048);
    e.l8.target_display_index=e.dvbridge_original_bytes[0]=id;
    return e;
}

static void check_lldv_reported_l10(void)
{
    // One G5 EDID, with both its authored target and the fitted rendering gamut.
    struct dvbridge_policy policy={.revision=1,.mode=DVBRIDGE_MODE_PLAYER_LED,
        .tv={2484.75237953,DVBRIDGE_PANEL_UNSET,DVBRIDGE_GAMUT_BT2020},.lldv_edid_generation=1,
        .lldv_edid_version=2,
        .lldv_primaries={.686872540034,.3118315377,.24609375,.703125,.147480345728,.0530262825808},
        .lldv_reported_primaries={.6875,.3125,.24609375,.703125,.1484375,.05078125}};
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    const AVDOVIDmData raw=l10_xyz(20,policy.lldv_reported_primaries,.3127,.3290);
    const AVDOVIDmData fit=l10_xyz(22,policy.lldv_primaries,.3127,.3290);
    struct cb1_hdr10_expert_plan render;
    struct dvbridge_cm4_coefficients coeff;
    *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={0,3700,2081}};
    *av_dovi_get_ext(m,1)=l8_target(20,2304);
    *av_dovi_get_ext(m,2)=raw;
    m->num_ext_blocks=3;
    assert(cb1_player_led_prepare(&render,&coeff,&policy,m,bytes,false));
    assert(render.creative.cm4_lower.present && render.creative.cm4_lower.target.display_index==20);

    for(unsigned order=0;order<2;order++){
        *av_dovi_get_ext(m,1)=l8_target(37,2250);
        *av_dovi_get_ext(m,2)=l8_target(38,1846);
        *av_dovi_get_ext(m,3+order)=l8_target(20,2304);
        *av_dovi_get_ext(m,4-order)=l8_target(22,1792);
        *av_dovi_get_ext(m,5+order)=raw;
        *av_dovi_get_ext(m,6-order)=fit;
        m->num_ext_blocks=7;
        assert(cb1_player_led_prepare(&render,&coeff,&policy,m,bytes,false));
        assert(render.creative.cm4_lower.target.display_index==20);
        assert(render.creative.cm4_upper.target.display_index==20);

        double neighbor[6];
        memcpy(neighbor,policy.lldv_reported_primaries,sizeof neighbor);
        neighbor[0]+=1.0/32767;
        *av_dovi_get_ext(m,5+order)=l10_xyz(20,neighbor,.3127,.3290);
        assert(cb1_player_led_prepare(&render,&coeff,&policy,m,bytes,false));
        assert(render.creative.cm4_lower.target.display_index==22);
        *av_dovi_get_ext(m,5+order)=l10_xyz(20,policy.lldv_reported_primaries,.3457,.3585);
        assert(cb1_player_led_prepare(&render,&coeff,&policy,m,bytes,false));
        assert(render.creative.cm4_lower.target.display_index==22);
    }
    m->num_ext_blocks=3; // Keep ordinary P3/BT.2020 fallback for this non-canonical display.
    assert(cb1_player_led_prepare(&render,&coeff,&policy,m,bytes,false));
    assert(render.creative.cm4_lower.target.display_index==37);
    av_free(m);
}

static void check_lldv_bt709_target(void)
{
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    const double bt709[]={.640,.330,.300,.600,.150,.060};
    const double bt2020[]={.708,.292,.170,.797,.131,.046};
    struct dvbridge_policy native={.revision=1,.mode=DVBRIDGE_MODE_PLAYER_LED,
        .tv={1000,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020},.lldv_edid_generation=1,
        .lldv_edid_version=2,.lldv_trim_gamut=DVBRIDGE_GAMUT_BT709};
    memcpy(native.lldv_primaries,bt709,sizeof(bt709));
    memcpy(native.lldv_reported_primaries,bt709,sizeof(bt709));
    struct dvbridge_policy hdr={.revision=1,.mode=DVBRIDGE_MODE_HDR10_EXPERT,
        .tv={1000,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT709}};
    *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={12,3849,2290}};
    *av_dovi_get_ext(m,1)=(AVDOVIDmData){.level=2,.l2={.target_max_pq=3079,.trim_slope=3072,
        .trim_offset=2048,.trim_power=2048,.trim_chroma_weight=2048,
        .trim_saturation_gain=2048,.ms_weight=-1}};
    *av_dovi_get_ext(m,2)=l8_target(48,1800);
    *av_dovi_get_ext(m,3)=l8_target(49,2304);
    *av_dovi_get_ext(m,4)=l8_target(1,2700); // SDR reference is not an HDR target.
    *av_dovi_get_ext(m,5)=l8_target(20,2560);
    *av_dovi_get_ext(m,6)=l10_xyz(20,bt709,.3127,.3290);
    for (unsigned custom=0;custom<2;custom++) {
        m->num_ext_blocks=custom?7:5;
        for (unsigned route=0;route<2;route++) {
            struct cb1_hdr10_expert_plan plan;
            struct dvbridge_cm4_coefficients coeff;
            assert(cb1_player_led_prepare(&plan,&coeff,route?&hdr:&native,m,bytes,false));
            if (custom) {
                assert(plan.creative.backend==DVBRIDGE_CREATIVE_CM4);
                assert(plan.creative.cm4_upper.present && plan.creative.cm4_upper.target.display_index==20);
            } else {
                assert(plan.creative.backend==DVBRIDGE_CREATIVE_CM29_COMPATIBILITY);
                assert(!plan.creative.cm4_lower.present);
            }
        }
        // A wide EDID report must not displace a narrower effective render target.
        memcpy(native.lldv_reported_primaries,bt2020,sizeof(bt2020));
        native.lldv_trim_gamut=DVBRIDGE_GAMUT_BT2020;
    }
    av_free(m);
}

static struct dvbridge_creative_plan render_creative_receipt(struct dvbridge_renderer *renderer,
    const struct dvbridge_policy *policy,const struct pl_frame *source,AVDOVIMetadata *metadata,
    size_t bytes,pl_tex target,const struct dvbridge_curve_config *profile)
{
    struct dvbridge_creative_plan receipt;
    if(policy->mode==DVBRIDGE_MODE_PLAYER_LED) {
        assert(dvbridge_render_player_led_curve(renderer,policy,source,metadata,bytes,1,1,
            target,&receipt,profile)==CB1_MASTER_READY);
    } else {
        const struct dvbridge_identity id={1,1,policy->revision};
        const struct dvbridge_geometry g={8,8,0,0,8,8,8,8};
        assert(dvbridge_render_hdr10_policy_rgb_curve(renderer,policy,&id,source,metadata,bytes,
            1,1,g,profile));
        receipt=dvbridge_render_policy_output(renderer)->creative;
    }
    return receipt;
}

static void matte_plane(pl_gpu gpu,struct pl_frame *frame,int p,const uint16_t *codes)
{
    struct pl_tex_params params=frame->planes[p].texture->params;
    pl_tex_destroy(gpu,&frame->planes[p].texture);
    params.initial_data=codes;
    frame->planes[p].texture=pl_tex_create(gpu,&params);
    assert(frame->planes[p].texture);
}

static void check_reconstructed_mattes(pl_gpu gpu,struct dvbridge_renderer *r,
    const struct dvbridge_policy *base,const AVDOVIMetadata *metadata,size_t bytes,
    int w,int h,int bars)
{
    struct pl_frame src=source_frame(gpu,w,h,false),el=source_frame(gpu,w/2,h/2,false);
    AVDOVIMetadata *m=av_memdup(metadata,bytes);
    uint16_t *codes=malloc((size_t)w*h*sizeof(*codes));
    uint8_t *a=malloc((size_t)w*h*4),*b=malloc((size_t)w*h*4);
    assert(m && codes && a && b);
    m->num_ext_blocks=2;
    av_dovi_get_ext(m,0)->l1.max_pq=3696;
    av_dovi_get_ext(m,1)->l2.ms_weight=3072;
    av_dovi_get_ext(m,1)->l2.target_max_pq=3079;
    AVDOVIRpuDataHeader *header=av_dovi_get_header(m);
    header->vdr_rpu_profile=1;
    header->bl_video_full_range_flag=0;
    av_dovi_get_color(m)->signal_color_space=0;
    av_dovi_get_color(m)->ycc_to_rgb_offset[0]=(AVRational){1,16};
    for(int c=0;c<3;c++)
        av_dovi_get_mapping(m)->nlq[c]=(AVDOVINLQParams){
            .vdr_in_max=2048,.nlq_offset=512,.linear_deadzone_slope=2};
    for(int y=0;y<h;y++)
        for(int x=0;x<w;x++)
            codes[y*w+x]=(y<bars || y>=h-bars ? 64 : 160+((x*167+y*81)%720))<<6;
    matte_plane(gpu,&src,0,codes);
    for(int i=0;i<w*h/4;i++)codes[i]=512<<6;
    matte_plane(gpu,&el,0,codes);
    pl_tex output=reference_texture(gpu,w,h,NULL);
    const pl_fmt fmt=pl_find_fmt(gpu,PL_FMT_UNORM,4,8,8,PL_FMT_CAP_RENDERABLE);
    pl_tex carrier=pl_tex_create(gpu,pl_tex_params(.w=w,.h=h,.format=fmt,.renderable=true));
    assert(carrier);
    struct dvbridge_identity id={123,1,1};
    for(int fel=0;fel<2;fel++){
        header->disable_residual_flag=!fel;
        header->el_spatial_resampling_filter_flag=fel;
        src.enhancement_layer=fel?&el:NULL;
        for(int hdr=0;hdr<2;hdr++)for(int bits=10;bits<=12;bits+=2){
            struct dvbridge_policy p=*base;
            p.expert_black_nits=0;
            if(hdr){
                p.mode=DVBRIDGE_MODE_HDR10_EXPERT;
                p.expert_output_bits=bits;
                p.expert_output_limited=true;
                p.lldv_edid_generation=p.lldv_edid_version=0;
                memset(p.lldv_primaries,0,sizeof(p.lldv_primaries));
            }
            const struct cb1_master_el_source hint={.filter=hdr ?
                PL_CB1_DOVI_EL_BILINEAR : PL_CB1_DOVI_EL_MASTER};
            for(int probe=0;probe<2;probe++){
                dvbridge_renderer_reset(r);
                dvbridge_renderer_set_reference_el_source(r,&hint);
                dvbridge_renderer_set_fel_filter(r,hdr?DVBRIDGE_FEL_BILINEAR:DVBRIDGE_FEL_REFERENCE);
                struct dvbridge_geometry g={w,h,0,0,w,h,w,h};
                if(probe){
                    for(int i=0;i<2;i++){
                        id.picture++;
                        dvbridge_lldv_picture_area(r,&id,&src,m,bytes,&g);
                        assert(g.picture_bars[2]==(unsigned)(i*bars) &&
                               g.picture_bars[3]==g.picture_bars[2]);
                    }
                }
                if(hdr){
                    assert(dvbridge_render_hdr10_policy_rgb_curve(r,&p,&id,&src,m,bytes,1,1,g,NULL));
                    assert(dvbridge_render_policy_output(r)->fel_reconstructed==fel);
                    assert(dvbridge_render_policy_output(r)->creative.l2_coverage.applied & (1u<<5));
                    assert(dvbridge_render_hdr10_policy_pack422_depth(r,carrier,bits));
                }else{
                    assert(dvbridge_render_player_led_frame(r,&p,&src,m,bytes,1,1,output,
                        NULL,NULL,NULL,NULL,NULL,&g)==CB1_MASTER_READY);
                    assert(dvbridge_pack_player_led_422(r,&p,output,carrier,bits,false));
                }
                GLuint fbo=0;
                pl_opengl_unwrap(gpu,carrier,NULL,NULL,&fbo);
                assert(fbo);
                glBindFramebuffer(GL_FRAMEBUFFER,fbo);
                glReadPixels(0,0,w,h,GL_RGBA,GL_UNSIGNED_BYTE,probe?b:a);
                assert(glGetError()==GL_NO_ERROR);
                glBindFramebuffer(GL_FRAMEBUFFER,0);
            }
            assert(!memcmp(a+4*w*bars,b+4*w*bars,(size_t)4*w*(h-2*bars)));
            for(int y=0;y<h;y++)if(y<bars || y>=h-bars)
                for(int i=4*w*y;i<4*w*(y+1);i+=4)
                    assert(b[i]==128 && b[i+1]==16 && !b[i+2]);
        }
    }
    /* One EL-only mark must revoke an already confirmed mask immediately. */
    struct dvbridge_geometry g={w,h,0,0,w,h,w,h};
    for(int filter=0;filter<2;filter++)for(int plane=0;plane<2;plane++){
        const struct cb1_master_el_source hint={.filter=filter ?
            PL_CB1_DOVI_EL_BILINEAR : PL_CB1_DOVI_EL_MASTER};
        dvbridge_renderer_set_reference_el_source(r,&hint);
        for(int i=0;i<2;i++){
            id.picture++;
            dvbridge_lldv_picture_area(r,&id,&src,m,bytes,&g);
        }
        assert(g.picture_bars[2]==(unsigned)bars);
        const int index=plane?w*h/8-1:0;
        codes[index]=513<<6;
        matte_plane(gpu,&el,plane,codes);
        id.picture++;
        dvbridge_lldv_picture_area(r,&id,&src,m,bytes,&g);
        assert(!g.picture_bars[2] && !g.picture_bars[3]);
        codes[index]=512<<6;
        matte_plane(gpu,&el,plane,codes);
    }
    dvbridge_renderer_set_reference_el_source(r,NULL);
    dvbridge_renderer_set_fel_filter(r,DVBRIDGE_FEL_DEFAULT);
    dvbridge_renderer_reset(r);
    free_source(gpu,src);
    free_source(gpu,el);
    pl_tex_destroy(gpu,&output);
    pl_tex_destroy(gpu,&carrier);
    av_free(m);
    free(codes);
    free(a);
    free(b);
}

static void check_lldv_mattes(pl_gpu gpu,struct dvbridge_renderer *renderer,
    const struct dvbridge_policy *base,const AVDOVIMetadata *metadata,size_t bytes)
{
    enum { W=260,H=128,B=16 };
    struct pl_frame src=source_frame(gpu,W,H,false);
    AVDOVIMetadata *meta=av_memdup(metadata,bytes);
    assert(meta);
    meta->num_ext_blocks=2;
    av_dovi_get_ext(meta,1)->l2.trim_offset=4095;
    av_dovi_get_ext(meta,1)->l2.target_max_pq=2081;
    struct dvbridge_geometry g={W,H,0,0,W,H,W,H};
    pl_tex output=reference_texture(gpu,W,H,NULL);
    uint16_t y[H][W];
    for (int variant=0;variant<11;variant++) {
        const int black=variant==1 || variant==10 ? 64 : 0;
        av_dovi_get_header(meta)->bl_video_full_range_flag=!black;
        av_dovi_get_header(meta)->vdr_rpu_profile=black ? 1 : 0;
        av_dovi_get_color(meta)->signal_color_space=black ? 0 : 2;
        av_dovi_get_color(meta)->ycc_to_rgb_offset[0]=(AVRational){!!black,16};
        for (int row=0;row<H;row++)
            for (int x=0;x<W;x++)
                y[row][x]=((row<B || row>=H-B ? black : 512+x) << 6);
        if(!black)for (int x=0;x<W/20;x++) y[H-B][x]=8<<6;
        if (variant==2) y[2][W-1]=400<<6;
        if (variant==3) memset(y[B],0,sizeof(y[B]));
        if (variant==4) memset(y,0,sizeof(y));
        if (variant==5) memset(y[H-1],128,sizeof(y[H-1]));
        if (variant==7) y[9][12]=6<<6;
        if (variant==8)
            for (int row=0;row<B;row++)
                for (int x=0;x<W;x++) y[row][x]=y[H-1-row][x]=2<<6;
        if(variant==9)
            for(int x=0;x<W;x++)y[5][x]=1<<6;
        /* Perfect decoded black can become chromatic during reshaping. */
        av_dovi_get_mapping(meta)->curves[1].poly_coef[0][0]=variant==10 ? 2 : 0;
        src.enhancement_layer=variant==6 ? &src : NULL;
        struct pl_tex_params params=src.planes[0].texture->params;
        pl_tex_destroy(gpu,&src.planes[0].texture);
        params.initial_data=y;
        src.planes[0].texture=pl_tex_create(gpu,&params);
        assert(src.planes[0].texture);
        struct dvbridge_identity id={1,1,1};
        dvbridge_renderer_reset(renderer);
        for (int i=0;i<2;i++) {
            dvbridge_lldv_picture_area(renderer,&id,&src,meta,bytes,&g);
            assert(!g.picture_bars[2] && !g.picture_bars[3]);
        }
        id.picture++;
        dvbridge_lldv_picture_area(renderer,&id,&src,meta,bytes,&g);
        const unsigned expected=variant<2 ? B : 0;
        assert(g.picture_bars[2]==expected && g.picture_bars[3]==expected);
        if (variant) continue;
        id.stream++;
        dvbridge_lldv_picture_area(renderer,&id,&src,meta,bytes,&g);
        assert(!g.picture_bars[2]);
        id.picture+=5;
        dvbridge_lldv_picture_area(renderer,&id,&src,meta,bytes,&g);
        assert(!g.picture_bars[2]);
        for (int hdr=0;hdr<2;hdr++) {
            struct dvbridge_policy p=*base;
            p.expert_black_nits=0;
            if (hdr) {
                p.mode=DVBRIDGE_MODE_HDR10_EXPERT;
                p.lldv_edid_generation=p.lldv_edid_version=0;
                memset(p.lldv_primaries,0,sizeof(p.lldv_primaries));
            }
            float sample[3][2][4];
            for (int i=0;i<3;i++) {
                dvbridge_renderer_reset(renderer);
                meta->num_ext_blocks=i ? 3 : 2;
                *av_dovi_get_ext(meta,2)=(AVDOVIDmData){.level=5,.l5={
                    .top_offset=i==1 ? B : 0,.bottom_offset=i==1 ? B : 0}};
                for(int j=0;j<2;j++) {
                    id.picture++;
                    dvbridge_lldv_picture_area(renderer,&id,&src,meta,bytes,&g);
                }
                assert(g.picture_bars[2]==(!i ? B : 0) && !g.ignore_l5);
                if (hdr)
                    assert(dvbridge_render_hdr10_policy_rgb_curve(renderer,&p,&id,&src,meta,bytes,
                        1,0,g,NULL));
                else
                    assert(dvbridge_render_player_led_frame(renderer,&p,&src,meta,bytes,1,NAN,
                        output,NULL,NULL,NULL,NULL,NULL,&g)==CB1_MASTER_READY);
                pl_tex image=hdr ? dvbridge_render_texture(renderer) : output;
                reference_read(gpu,image,4,H-B,1,1,sample[i][0]);
                reference_read(gpu,image,4,H/2,1,1,sample[i][1]);
            }
            assert(!memcmp(sample[0],sample[1],sizeof(sample[0])));
            assert(!memcmp(sample[0][1],sample[2][1],sizeof(sample[0][1])));
            assert(sample[0][1][0]>sample[0][0][0]);
            assert(memcmp(sample[0][0],sample[2][0],3*sizeof(float)));
            meta->num_ext_blocks=2;
        }
    }
    dvbridge_renderer_reset(renderer);
    av_free(meta);
    free_source(gpu,src);
    pl_tex_destroy(gpu,&output);
}

static void check_dynamic_samples(pl_gpu gpu,struct dvbridge_renderer *renderer,
    const struct dvbridge_policy *base,const AVDOVIMetadata *metadata,size_t bytes)
{
    enum { W=256,H=128 };
    struct pl_frame src=source_frame(gpu,W,H,false);
    src.repr.levels=PL_COLOR_LEVELS_LIMITED;
    AVDOVIMetadata *meta=av_memdup(metadata,bytes);
    assert(meta);
    av_dovi_get_header(meta)->bl_video_full_range_flag=0;
    av_dovi_get_header(meta)->vdr_rpu_profile=1;
    av_dovi_get_color(meta)->signal_color_space=0;
    av_dovi_get_color(meta)->signal_full_range_flag=0;
    av_dovi_get_color(meta)->ycc_to_rgb_offset[0]=(AVRational){1,16};
    struct dvbridge_policy policy=*base;
    policy.expert_black_nits=0;
    struct dvbridge_curve_config curve={
        .revision=policy.revision,.source_hdr=true,.output_hdr10=true,.target_nits=1000,
        .sdr_white_nits=203,.gamut=policy.tv.gamut,.profile_id=1,.profile_revision=1,
        .hdr_mapping={.mode=PL_CB1_BASE_DYNAMIC_LIBPLACEBO,.target_peak=1000,
            .dynamic={.strength=1,.fallback_peak=4000,.adaptation_speed=1}}};
    curve.dynamic_revision=1;
    pl_tex output=reference_texture(gpu,W,H,NULL);
    float average[2],scene[2],sample[2][4];
    /* The DV route toggles the observer. On the two HDR10 routes only
     * the masked pixels change. The last case disables L5 as a control. */
    for(int route=0;route<6;route++){
        const bool hdr=route!=0 && route!=5;
        policy=*base;policy.expert_black_nits=0;
        struct dvbridge_geometry g={W,H,0,0,W,H,W,H};
        g.ignore_l5=route==3;
        if(hdr){
            policy.mode=DVBRIDGE_MODE_HDR10_EXPERT;
            policy.lldv_edid_generation=policy.lldv_edid_version=0;
            memset(policy.lldv_primaries,0,sizeof(policy.lldv_primaries));
            *av_dovi_get_ext(meta,1)=(AVDOVIDmData){.level=5,.l5={.top_offset=16,.bottom_offset=32}};
            meta->num_ext_blocks=2;
        }
        memset(curve.dynamic_source_crop,0,sizeof(curve.dynamic_source_crop));
        if (route>=4) {
            meta->num_ext_blocks=1;
            g.crop[1]=16;g.crop[2]=W;g.crop[3]=H-32;
            if(!hdr)memcpy(curve.dynamic_source_crop,g.crop,sizeof(g.crop));
        }
        for(int variant=0;variant<2;variant++){
            dvbridge_renderer_reset(renderer);
            uint16_t y[H][W];
            for(int row=0;row<H;row++)
                for(int x=0;x<W;x++){
                    const bool margin=(hdr || route==5) && (row<16 || row>=H-32);
                    y[row][x]=(margin ? (variant ? 940 : 64) : (x<W/2 ? 64 : 760))<<6;
                }
            struct pl_tex_params params=src.planes[0].texture->params;
            pl_tex_destroy(gpu,&src.planes[0].texture);
            params.initial_data=y;
            src.planes[0].texture=pl_tex_create(gpu,&params);
            assert(src.planes[0].texture);
            if (g.ignore_l5) {
                assert(dvbridge_profile_picture_area(renderer,&src,meta,bytes,&g));
                assert(g.picture_bars[2]==(variant ? 0 : 16));
                assert(g.picture_bars[3]==(variant ? 0 : 32));
            }
            /* Frame two consumes the histogram from frame one. */
            for(int i=1;i<=2;i++){
                struct dvbridge_identity id={1,i,1};
                dvbridge_renderer_begin_studio_peak(renderer,!hdr && variant ? &id : NULL);
                if(!hdr)
                    assert(dvbridge_render_player_led_curve(renderer,&policy,&src,meta,bytes,i,NAN,
                        output,NULL,&curve)==CB1_MASTER_READY);
                else if(route==2)
                    assert(dvbridge_render_hdr10_policy_direct_curve(renderer,&policy,&id,&src,
                        meta,bytes,i,0,g,output,true,true,12,&curve));
                else
                    assert(dvbridge_render_hdr10_policy_rgb_curve(renderer,&policy,&id,&src,
                        meta,bytes,i,0,g,&curve));
                pl_tex image=hdr && route!=2 ? dvbridge_render_texture(renderer) : output;
                reference_read(gpu,image,W-8,H/2,1,1,sample[variant]);
                if(hdr && route!=2)assert(dvbridge_render_hdr10_policy_resolve(renderer,output,true,true,10));
                if(hdr)assert(dvbridge_render_policy_commit(renderer,&id,output));
                if(i==1){
                    // Reading the image need not complete the separate histogram dispatch.
                    GLsync done=glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE,0);
                    assert(done);
                    GLenum status=glClientWaitSync(done,GL_SYNC_FLUSH_COMMANDS_BIT,5000000000ULL);
                    glDeleteSync(done);
                    assert(status==GL_ALREADY_SIGNALED || status==GL_CONDITION_SATISFIED);
                }
            }
            float fallback;
            assert(dvbridge_renderer_studio_dynamic_peak(renderer,&scene[variant],&fallback,&average[variant]));
            assert(scene[variant]>0 && average[variant]>0);
            // Recompose the same picture under a new presentation revision.
            // The authored profile and the sampled source have not changed.
            if (route==0 || route==1) {
                unsigned saved_revision=policy.revision;
                policy.revision=curve.revision=saved_revision+1;
                struct dvbridge_identity refresh={1,2,policy.revision};
                if (hdr)
                    assert(dvbridge_render_hdr10_policy_rgb_curve(renderer,&policy,&refresh,&src,
                        meta,bytes,2,0,g,&curve));
                else
                    assert(dvbridge_render_player_led_curve(renderer,&policy,&src,meta,bytes,2,NAN,
                        output,NULL,&curve)==CB1_MASTER_READY);
                pl_tex image=hdr ? dvbridge_render_texture(renderer) : output;
                float repeated[4],peak,avg;
                reference_read(gpu,image,W-8,H/2,1,1,repeated);
                assert(dvbridge_renderer_studio_dynamic_peak(renderer,&peak,&fallback,&avg));
                assert(peak==scene[variant] && avg==average[variant]);
                for (int c=0;c<3;c++) assert(repeated[c]==sample[variant][c]);
                if (hdr) {
                    assert(dvbridge_render_hdr10_policy_resolve(renderer,output,true,true,10));
                    assert(dvbridge_render_policy_commit(renderer,&refresh,output));
                }
                policy.revision=curve.revision=saved_revision;
            }
        }
        if(g.ignore_l5){
            assert(average[0]!=average[1]);
            continue;
        }
        assert(average[0]==average[1] && scene[0]==scene[1]);
        for(int i=0;i<3;i++)assert(fabsf(sample[0][i]-sample[1][i])<1e-6f);
    }
    dvbridge_renderer_begin_studio_peak(renderer,NULL);
    dvbridge_renderer_reset(renderer);
    av_free(meta);
    free_source(gpu,src);
    pl_tex_destroy(gpu,&output);
}

static void check_dynamic_limit(pl_gpu gpu,struct dvbridge_renderer *renderer,
    const struct dvbridge_policy *base,const struct pl_frame *source,AVDOVIMetadata *metadata,
    size_t bytes,pl_tex target)
{
    for (unsigned route=0;route<2;route++) {
        struct dvbridge_policy policy=*base;
        policy.tv.peak_nits=2400;
        if(route) {
            policy.mode=DVBRIDGE_MODE_HDR10_EXPERT;
            policy.lldv_edid_generation=policy.lldv_edid_version=0;
            memset(policy.lldv_primaries,0,sizeof(policy.lldv_primaries));
        }
        float peaks[2]={0};
        for(unsigned limit=0;limit<2;limit++){
            struct dvbridge_curve_config curve={
                .revision=policy.revision,.source_hdr=true,.output_hdr10=true,
                .target_nits=2400,.sdr_white_nits=203,.gamut=policy.tv.gamut,
                .black_nits=policy.expert_black_nits,
                .profile_id=1,.profile_revision=1+limit,
                .processing={.quick={.black_nits=policy.expert_black_nits,.white_nits=203,.peak_nits=600,.domain_nits=2400,
                    .shadow_end_nits=203,.shadow_strength=.4f}},
                .hdr_mapping={.mode=PL_CB1_BASE_DYNAMIC_EXPANSION,.target_peak=600,
                    .expansion_start=.1f,.dynamic={.strength=1,.fallback_peak=4000,
                        .adaptation_speed=1,.limit_highlights=limit}}
            };
            assert(dvbridge_curve_controls_validate(&curve));
            render_creative_receipt(renderer,&policy,source,metadata,bytes,target,&curve);
            float row[32];
            reference_read(gpu,route ? dvbridge_render_texture(renderer) : target,0,0,8,1,row);
            for(unsigned i=0;i<32;i++)
                if(i%4!=3)peaks[limit]=fmaxf(peaks[limit],row[i]);
            if(route){
                peaks[limit]=pl_hdr_rescale(PL_HDR_PQ,PL_HDR_NITS,peaks[limit]);
            }else{
                peaks[limit]*=2400;
            }
        }
        assert(peaks[0]>650 && peaks[0]<2410);
        assert(peaks[1]>200 && peaks[1]<610);
    }
}

static void check_l3_receipt(struct dvbridge_renderer *renderer,const struct dvbridge_policy *base,
    const struct pl_frame *source,const AVDOVIMetadata *metadata,size_t bytes,pl_tex target)
{
    AVDOVIMetadata *m=av_memdup(metadata,bytes);
    assert(m);
    *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={12,3696,2081}};
    *av_dovi_get_ext(m,1)=(AVDOVIDmData){.level=3,.l3={2048,2048,2112},
        .dvbridge_raw_magic=0x41424456,.dvbridge_original_length=5,
        .dvbridge_original_bytes={0x80,0x08,0x00,0x84,0x00}};
    m->num_ext_blocks=2;
    const struct dvbridge_curve_config filter={.revision=base->revision,.source_hdr=true,.output_hdr10=true,
        .target_nits=1000,.sdr_white_nits=203,.num_points=3,.points={{0,0},{200,80},{10000,1000}}};
    struct dvbridge_curve_config replacement=filter;
    replacement.num_points=0;
    replacement.hdr_mapping=(struct pl_cb1_hdr_mapping){.mode=PL_CB1_BASE_HDR,.target_peak=1000,
        .compressor={.threshold_nits=150,.ratio=2,.knee_stops=1}};
    struct dvbridge_policy policy=*base;
    const unsigned l3=1u<<3;
    for (unsigned route=0;route<2;route++) {
        if (route) {
            policy.mode=DVBRIDGE_MODE_HDR10_EXPERT;
            policy.lldv_edid_generation=policy.lldv_edid_version=0;
            memset(policy.lldv_primaries,0,sizeof(policy.lldv_primaries));
        }
        struct dvbridge_creative_plan receipt=render_creative_receipt(renderer,&policy,source,m,bytes,target,NULL);
        assert(receipt.applied_levels & l3);
        receipt=render_creative_receipt(renderer,&policy,source,m,bytes,target,&filter);
        assert(receipt.applied_levels & l3);
        receipt=render_creative_receipt(renderer,&policy,source,m,bytes,target,&replacement);
        assert(!(receipt.applied_levels & l3));
        assert((receipt.preserved_levels & l3) && receipt.analysis[2]==2209);
    }
    av_free(m);
}

static void check_l2_detail(pl_gpu gpu,struct dvbridge_renderer *renderer,pl_tex target,
    const struct dvbridge_policy *policy,const struct pl_frame *source,AVDOVIMetadata *isolated,
    size_t bytes,const struct dvbridge_curve_config *replacement)
{
    AVDOVIDmData *trim=av_dovi_get_ext(isolated,1);
    struct dvbridge_creative_plan receipt;
    const int weights[]={2048,512,3072,-1};
    float rows[4][8*4];
    for(unsigned i=0;i<4;i++){
        trim->l2.ms_weight=weights[i];
        receipt=render_creative_receipt(renderer,policy,source,isolated,bytes,target,NULL);
        const bool active=i==1 || i==2;
        assert(receipt.l2_detail.executed==active);
        assert(receipt.reason==DVBRIDGE_CREATIVE_OK);
        assert(!!(receipt.applied_levels&(1u<<2))==active && !(receipt.applied_levels&(1u<<8)));
        assert(receipt.l2_coverage.applied==(active?32u:0u));
        assert(!!(receipt.l2_coverage.preserved&32)!=active);
        assert(!receipt.l8_coverage.applied);
        pl_tex image=policy->mode==DVBRIDGE_MODE_PLAYER_LED?target:dvbridge_render_texture(renderer);
        reference_read(gpu,image,0,0,8,1,rows[i]);
    }
    assert(!memcmp(rows[0],rows[3],sizeof(rows[0])));
    /* The two bright samples form a rising edge. Negative detail softens
     * it, positive detail increases contrast without overshooting. */
    for(int c=0;c<3;c++){
        for(unsigned x=0;x<6;x++)
            for(unsigned k=1;k<=2;k++)
                assert(fabsf(rows[0][4*x+c]-rows[k][4*x+c])<2e-6f);
        const float gap=rows[0][28+c]-rows[0][24+c];
        assert(rows[1][28+c]-rows[1][24+c]<gap);
        assert(rows[2][28+c]-rows[2][24+c]>gap);
        assert(rows[2][28+c]<=rows[0][28+c]+2e-6f);
    }
    trim->l2.ms_weight=512;
    AVDOVIDmData *scene=av_dovi_get_ext(isolated,0);
    const AVDOVIDmData original=*scene;
    scene->l1.max_pq=2500;
    receipt=render_creative_receipt(renderer,policy,source,isolated,bytes,target,NULL);
    assert(!receipt.l2_detail.executed && !receipt.l2_coverage.applied);
    assert(receipt.reason==DVBRIDGE_CREATIVE_DETAIL_NO_COMPRESSION);
    if(policy->mode==DVBRIDGE_MODE_HDR10_EXPERT){
        render_creative_receipt(renderer,policy,source,isolated,bytes,target,replacement);
        assert(!dvbridge_render_policy_output(renderer)->l2_bypassed_by_profile);
    }
    *scene=(AVDOVIDmData){.level=5};
    receipt=render_creative_receipt(renderer,policy,source,isolated,bytes,target,NULL);
    assert(!receipt.l1_present && !receipt.l2_detail.executed);
    *scene=original;
    receipt=render_creative_receipt(renderer,policy,source,isolated,bytes,target,replacement);
    assert(!receipt.l2_detail.executed && !(receipt.applied_levels&(1u<<2)));
    assert(receipt.reason==DVBRIDGE_CREATIVE_OK);
    if(policy->mode==DVBRIDGE_MODE_HDR10_EXPERT){
        assert(dvbridge_render_policy_output(renderer)->l2_bypassed_by_profile);
        trim->l2.ms_weight=2048;
        render_creative_receipt(renderer,policy,source,isolated,bytes,target,replacement);
        assert(!dvbridge_render_policy_output(renderer)->l2_bypassed_by_profile);
        trim->l2.ms_weight=512;
    }
    dvbridge_renderer_set_l2_trims_disabled(renderer,true);
    receipt=render_creative_receipt(renderer,policy,source,isolated,bytes,target,NULL);
    assert(!receipt.l2_detail.executed && !receipt.l2_coverage.applied);
    dvbridge_renderer_set_l2_trims_disabled(renderer,false);
    AVDOVIDmData *upper=av_dovi_get_ext(isolated,2);
    *upper=player_led_l8(2048,2048);
    isolated->num_ext_blocks=3;
    receipt=render_creative_receipt(renderer,policy,source,isolated,bytes,target,NULL);
    assert(!receipt.l2_detail.executed && !(receipt.applied_levels&(1u<<2)));
    assert(receipt.l8_coverage.applied==32);
    /* With otherwise neutral trims both families use the same signed value. */
    float l8[8*4];
    pl_tex image=policy->mode==DVBRIDGE_MODE_PLAYER_LED?target:dvbridge_render_texture(renderer);
    reference_read(gpu,image,0,0,8,1,l8);
    for(unsigned i=0;i<8*4;i++)assert(fabsf(l8[i]-rows[2][i])<2e-6f);
    scene->l1.max_pq=2500;
    receipt=render_creative_receipt(renderer,policy,source,isolated,bytes,target,NULL);
    assert(receipt.reason==DVBRIDGE_CREATIVE_DETAIL_NO_COMPRESSION);
    assert(!(receipt.l8_coverage.applied&32));
    *scene=original;
    *upper=*trim;
    trim->l2.target_max_pq=2851;
    upper->l2.target_max_pq=3388;
    upper->l2.ms_weight=3072;
    receipt=render_creative_receipt(renderer,policy,source,isolated,bytes,target,NULL);
    assert(receipt.l2_detail.executed && receipt.l2_detail.num_anchors==2);
    trim->l2.target_max_pq=2081;
    receipt=render_creative_receipt(renderer,policy,source,isolated,bytes,target,NULL);
    assert(!receipt.l2_detail.executed && !(receipt.applied_levels&(1u<<2)));
    trim->l2.target_max_pq=2851;
    upper->l2.ms_weight=-1;
    receipt=render_creative_receipt(renderer,policy,source,isolated,bytes,target,NULL);
    assert(!receipt.l2_detail.executed && !(receipt.applied_levels&(1u<<2)));
    isolated->num_ext_blocks=2;
    receipt=render_creative_receipt(renderer,policy,source,isolated,bytes,target,NULL);
    assert(!receipt.l2_detail.executed && receipt.l2_detail.state==DVBRIDGE_DETAIL_UNRESOLVED);
    assert(receipt.reason==DVBRIDGE_CREATIVE_SPATIAL_UNQUALIFIED);
    trim->l2.target_max_pq=3079;
    trim->l2.ms_weight=-1;
}

static void check_l2_receipt(pl_gpu gpu,struct dvbridge_renderer *renderer,const struct dvbridge_policy *base,
    const struct pl_frame *source,AVDOVIMetadata *metadata,size_t bytes,pl_tex target)
{
    const struct dvbridge_curve_config filter={.revision=base->revision,.source_hdr=true,.output_hdr10=true,
        .target_nits=1000,.sdr_white_nits=203,.num_points=3,.points={{0,0},{200,80},{10000,1000}}};
    struct dvbridge_curve_config replacement=filter;
    replacement.num_points=0;
    replacement.hdr_mapping=(struct pl_cb1_hdr_mapping){.mode=PL_CB1_BASE_HDR,.target_peak=1000,
        .compressor={.threshold_nits=150,.ratio=2,.knee_stops=1}};
    AVDOVIMetadata *isolated=av_memdup(metadata,bytes);
    assert(isolated);
    *av_dovi_get_ext(isolated,0)=(AVDOVIDmData){.level=1,.l1={0,3696,2081}};
    isolated->num_ext_blocks=2;
    AVDOVIDmData *trim=av_dovi_get_ext(isolated,1);
    *trim=(AVDOVIDmData){.level=2,.l2={.target_max_pq=3079,.trim_slope=2304,.trim_offset=2048,
        .trim_power=2048,.trim_chroma_weight=2048,.trim_saturation_gain=2048,.ms_weight=-1}};
    struct dvbridge_policy policy=*base;
    for(unsigned native=0;native<2;native++) {
        if(native) {
            policy.mode=DVBRIDGE_MODE_HDR10_EXPERT;
            policy.lldv_edid_generation=policy.lldv_edid_version=0;
            memset(policy.lldv_primaries,0,sizeof(policy.lldv_primaries));
        }
        trim->l2.trim_saturation_gain=2048;
        trim->l2.trim_slope=2048;
        trim->l2.trim_chroma_weight=3072;
        struct dvbridge_creative_plan receipt=render_creative_receipt(renderer,&policy,source,isolated,bytes,target,NULL);
        assert(!(receipt.applied_levels&(1u<<2)) && (receipt.preserved_levels&(1u<<2)));
        trim->l2.trim_chroma_weight=2048;
        check_l2_detail(gpu,renderer,target,&policy,source,isolated,bytes,&replacement);
        trim->l2.trim_slope=2304;
        receipt=render_creative_receipt(renderer,&policy,source,isolated,bytes,target,&filter);
        assert((receipt.applied_levels&(1u<<2)) && (receipt.l2_coverage.applied&7));
        const uint64_t original_hash=receipt.source_hash;
        dvbridge_renderer_set_l2_trims_disabled(renderer,true);
        receipt=render_creative_receipt(renderer,&policy,source,isolated,bytes,target,&filter);
        assert(!(receipt.applied_levels&(1u<<2)) && receipt.source_hash==original_hash);
        assert((receipt.preserved_levels&(1u<<2)) && !receipt.l2_coverage.applied);
        assert(isolated->num_ext_blocks==2 && trim->l2.trim_slope==2304);
        AVDOVIDmData saved=*av_dovi_get_ext(isolated,2);
        *av_dovi_get_ext(isolated,2)=player_led_l8(3072,2048);
        isolated->num_ext_blocks=3;
        receipt=render_creative_receipt(renderer,&policy,source,isolated,bytes,target,NULL);
        assert((receipt.applied_levels&(1u<<8)) && !(receipt.applied_levels&(1u<<2)));
        *av_dovi_get_ext(isolated,2)=saved;
        isolated->num_ext_blocks=2;
        dvbridge_renderer_set_l2_trims_disabled(renderer,false);
        receipt=render_creative_receipt(renderer,&policy,source,isolated,bytes,target,&filter);
        assert((receipt.applied_levels&(1u<<2)) && receipt.source_hash==original_hash);
        if(native)assert(!dvbridge_render_policy_output(renderer)->l2_bypassed_by_profile);
        receipt=render_creative_receipt(renderer,&policy,source,isolated,bytes,target,&replacement);
        assert(!(receipt.applied_levels&(1u<<2)) && receipt.l2_coverage.applied==0);
        assert((receipt.l2_coverage.preserved&7)==7 && receipt.codes[0]!=2048);
        if(native)assert(dvbridge_render_policy_output(renderer)->l2_bypassed_by_profile);
        trim->l2.trim_saturation_gain=2304;
        receipt=render_creative_receipt(renderer,&policy,source,isolated,bytes,target,&replacement);
        assert((receipt.applied_levels&(1u<<2)) && receipt.l2_coverage.applied==0x18);
        if(native) {
            assert(!dvbridge_render_policy_output(renderer)->l2_bypassed_by_profile);
            isolated->num_ext_blocks=1;
            render_creative_receipt(renderer,&policy,source,isolated,bytes,target,&replacement);
            assert(!dvbridge_render_policy_output(renderer)->l2_bypassed_by_profile);
        }
    }
    av_free(isolated);
}

static void check_detail_position(struct dvbridge_renderer *renderer, pl_gpu gpu,
                                  const struct dvbridge_policy *base, bool l2)
{
    size_t bytes;
    AVDOVIMetadata *metadata=expert_fixture(&bytes,false);
    av_dovi_get_header(metadata)->bl_video_full_range_flag=1;
    *av_dovi_get_ext(metadata,0)=(AVDOVIDmData){.level=1,.l1={12,3849,2290}};
    AVDOVIDmData *trim=av_dovi_get_ext(metadata,1);
    metadata->num_ext_blocks=2;
    struct pl_frame source=source_frame(gpu,64,48,false);
    const struct dvbridge_policy policy={.revision=base->revision,.mode=DVBRIDGE_MODE_HDR10_EXPERT,
        .tv={1000,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
    const struct dvbridge_geometry placements[]={
        {64,48,0,0,64,48,64,48},
        {64,48,6,4,64,48,80,64},
    };
    float rows[2][2][64*4];
    for (unsigned l5=0;l5<2;l5++) {
        metadata->num_ext_blocks=2+l5;
        if (l5)
            *av_dovi_get_ext(metadata,2)=(AVDOVIDmData){.level=5,.l5={
                .left_offset=9,.right_offset=5,.top_offset=2,.bottom_offset=5}};
        for (unsigned placed=0;placed<2;placed++) {
            const struct dvbridge_geometry g=placements[placed];
            for (unsigned detail=0;detail<2;detail++) {
                *trim=player_led_l8(2048,2048);
                if (!detail) {
                    trim->l8.ms_weight=2048;
                    trim->dvbridge_original_bytes[8]=8;
                }
                if (l2)
                    *trim=(AVDOVIDmData){.level=2,.l2={.target_max_pq=3079,.trim_slope=2048,
                        .trim_power=2048,.trim_offset=2048,.trim_chroma_weight=2048,
                        .trim_saturation_gain=2048,.ms_weight=detail?3072:2048}};
                const struct dvbridge_identity id={1,1+4*l5+2*placed+detail,base->revision};
                assert(dvbridge_render_hdr10_policy_rgb(renderer,&policy,&id,&source,metadata,bytes,1,1,g));
                const struct dvbridge_creative_plan *plan=&dvbridge_render_policy_output(renderer)->creative;
                const unsigned applied=l2?plan->l2_coverage.applied:plan->l8_coverage.applied;
                assert((bool)(applied & (1u<<5)) == (bool)detail);
                if(detail)assert(plan->applied_levels&(1u<<(l2?2:8)));
                pl_tex output=dvbridge_render_texture(renderer);
                reference_read(gpu,output,g.x,g.y+(l5?2:0),64,1,rows[placed][detail]);
                if (placed) {
                    float bar[64*4];
                    reference_read(gpu,output,g.x,g.y-1,64,1,bar);
                    for (unsigned x=0;x<64;x++)
                        for (unsigned c=0;c<3;c++)
                            assert(bar[4*x+c]==0);
                }
            }
            float delta=0;
            for (unsigned x=0;x<64;x++)
                for (unsigned c=0;c<3;c++)
                    delta=fmaxf(delta,fabsf(rows[placed][0][4*x+c]-rows[placed][1][4*x+c]));
            assert(delta>2.0f/65535.0f);
        }
        for (unsigned detail=0;detail<2;detail++)
            for (unsigned x=0;x<64;x++)
                for (unsigned c=0;c<3;c++)
                    assert(fabsf(rows[0][detail][4*x+c]-rows[1][detail][4*x+c])<=2.0f/65535.0f);
    }
    free_source(gpu,source);
    av_free(metadata);
}

static void check_unbracketed_hdr(const struct dvbridge_policy *base)
{
    size_t bytes;
    AVDOVIMetadata *m = expert_fixture(&bytes, false);
    av_dovi_get_color(m)->source_max_pq = 3696;
    *av_dovi_get_ext(m, 1) = player_led_l8(2304, 2048);
    AVDOVIDmData *home = av_dovi_get_ext(m, 2);
    *home = player_led_l8(2048, 2048);
    home->l8.target_display_index = home->dvbridge_original_bytes[0] = 1;

    const unsigned peaks[] = {1000, 1500, 2485, 4000, 6000};
    for (unsigned route = 0; route < 2; ++route) {
        struct dvbridge_policy policy = *base;
        if (route) {
            policy.mode = DVBRIDGE_MODE_HDR10_EXPERT;
            policy.lldv_edid_version = policy.lldv_edid_generation = 0;
        }
        for (unsigned i = 0; i < sizeof(peaks)/sizeof(*peaks); ++i) {
            policy.tv.peak_nits = peaks[i];
            struct cb1_hdr10_expert_plan plans[2];
            for (unsigned ref = 0; ref < 2; ++ref) {
                m->num_ext_blocks = 2 + ref;
                struct dvbridge_cm4_coefficients coeff;
                assert(cb1_player_led_prepare(&plans[ref], &coeff, &policy, m, bytes, false));
                const struct dvbridge_creative_plan *p = &plans[ref].creative;
                assert(p->cm4_lower.present && p->cm4_lower.target.display_index == 49);
                const double span = 3696.0 - p->cm4_lower.target.max_pq;
                const double weight = fmax(0, fmin(1, (3696.0 - p->cm4_output.max_pq) / span));
                assert(fabs((1 - p->cm4_weight) - weight) < 1e-6);
                assert(fabs(plans[ref].tone_shape[0] - weight / 8) < 1e-6);
            }
            assert(plans[0].tone_shape[0] == plans[1].tone_shape[0]);
        }
    }
    av_free(m);
}


static void check_l8_scene_contrast(struct dvbridge_renderer *renderer, pl_gpu gpu,
                                    const struct dvbridge_policy *base, const struct pl_frame *source,
                                    const AVDOVIMetadata *metadata, size_t bytes, pl_tex target)
{
    AVDOVIMetadata *m = av_memdup(metadata, bytes);
    assert(m);
    m->num_ext_blocks = 2;
    /* All scenes fit the display. Changes in their bounds must still
     * invalidate the trim LUT. A Clip offset and a new L1 maximum agree. */
    const unsigned cases[][4] = {
        {0, 2816, 2048, 2048}, {0, 2816, 3072, 2048}, {0, 2816, 1024, 2048},
        {0, 2688, 1024, 2048}, {0, 2816, 1024, 1920}, {768, 2816, 1024, 2048},
        {0, 2816, 2048, 2048},
    };
    for (unsigned hdr = 0; hdr < 2; ++hdr) {
        struct dvbridge_policy policy = *base;
        policy.expert_black_nits = 0;
        if (hdr) {
            policy.mode = DVBRIDGE_MODE_HDR10_EXPERT;
            policy.lldv_edid_generation = policy.lldv_edid_version = 0;
        }
        enum { count = sizeof(cases) / sizeof(*cases) };
        float pixels[count][32];
        for (size_t i = 0; i < count; ++i) {
            const unsigned *c = cases[i];
            *av_dovi_get_ext(m, 0) = (AVDOVIDmData){.level=1, .l1={c[0],c[1],2048}};
            AVDOVIDmData *a = av_dovi_get_ext(m, 1);
            *a = player_led_l8(2048, 2048);
            a->l8.ms_weight = 2048;
            a->l8.target_mid_contrast = c[2];
            a->l8.clip_trim = c[3];
            a->dvbridge_original_bytes[8] = 8;
            a->dvbridge_original_bytes[10] = c[2] >> 4;
            a->dvbridge_original_bytes[11] = (c[2] << 4) | (c[3] >> 8);
            a->dvbridge_original_bytes[12] = c[3];
            render_creative_receipt(renderer, &policy, source, m, bytes, target, NULL);
            reference_read(gpu, hdr ? dvbridge_render_texture(renderer) : target, 0, 0, 8, 1, pixels[i]);
            for (unsigned x = 1; x <= 6; ++x) {
                const double peak = policy.tv.peak_nits;
                const double neutral = 4095 * (hdr ? pixels[0][4*x] : wire_pq(pixels[0][4*x], peak));
                const double actual = 4095 * (hdr ? pixels[i][4*x] : wire_pq(pixels[i][4*x], peak));
                const double span = neutral < 2048 ? 2048.0 - c[0] : c[1] + c[3] - 4096.0;
                const double u = fmax(0, 1 - fabs(neutral - 2048) / span);
                const double expected = (c[2] - 2048.0) / 4096 * (neutral - 2048) * u * u;
                assert(fabs(actual - neutral - expected) < 2);
            }
        }
        assert(!memcmp(pixels[3], pixels[4], sizeof(pixels[3])));
        assert(!memcmp(pixels[0], pixels[count-1], sizeof(pixels[0])));
    }
    av_free(m);
}

static void check_l8_pq_response(struct dvbridge_renderer *renderer, pl_gpu gpu,
                                 const struct dvbridge_policy *base, const struct pl_frame *source,
                                 const AVDOVIMetadata *metadata, size_t bytes, pl_tex target)
{
    AVDOVIMetadata *m = av_memdup(metadata, bytes);
    assert(m);
    *av_dovi_get_ext(m, 0) = (AVDOVIDmData){.level=1, .l1={0,3696,2081}};
    m->num_ext_blocks = 2;
    const unsigned words[][3] = {
        {2048,2048,2048}, {2112,2048,2048}, {1984,2048,2048},
        {2048,2112,2048}, {1984,2112,2048}, {2048,2048,2112},
        {2112,1984,1984}, {3072,2048,2048}, {1792,2048,2048},
        {2048,1792,2048}, {2048,2048,2048}
    };
    AVDOVIDmData *a = av_dovi_get_ext(m, 1);
    for (unsigned hdr = 0; hdr < 2; ++hdr) {
        struct dvbridge_policy policy = *base;
        policy.expert_black_nits = 0;
        if (hdr) {
            policy.mode = DVBRIDGE_MODE_HDR10_EXPERT;
            policy.lldv_edid_generation = policy.lldv_edid_version = 0;
        }
        double baseline = 0, white = 0;
        for (unsigned i = 0; i < sizeof(words)/sizeof(*words); ++i) {
            const unsigned *w = words[i];
            *a = player_led_l8(w[0], w[1]);
            a->l8.trim_power = w[2];
            a->dvbridge_original_bytes[4] = w[2] >> 4;
            a->dvbridge_original_bytes[5] = ((w[2] & 15) << 4) | 8;
            a->l8.ms_weight = 2048;
            a->dvbridge_original_bytes[8] = 8;
            render_creative_receipt(renderer, &policy, source, m, bytes, target, NULL);
            float row[32];
            reference_read(gpu, hdr ? dvbridge_render_texture(renderer) : target, 0, 0, 8, 1, row);
            const double peak = pl_hdr_rescale(PL_HDR_NITS, PL_HDR_PQ, policy.tv.peak_nits);
            const double q = hdr ? row[12] : wire_pq(row[12], policy.tv.peak_nits);
            if (!i) baseline = q / peak;
            const double last = hdr ? row[28] : wire_pq(row[28], policy.tv.peak_nits);
            if (!i) white = last;
            if (w[0] == 1792 || w[1] == 1792) {
                /* A reduction inside the display range must survive at white. */
                const double intended = white * w[0]/2048.0 + peak * (w[1]/2048.0 - 1);
                assert(fabs(last - intended) < 2.0/4095);
            }
            /* At +50% slope the endpoint guard gives x(3-x²)/2. */
            const double expected = w[0] == 3072 ? .5 * baseline * (3 - baseline * baseline) :
                pow(baseline * w[0]/2048.0 + w[1]/2048.0 - 1, w[2]/2048.0);
            assert(baseline > .2 && baseline < .8);
            assert(fabs(q - expected * peak) < 2.0/4095);
            for (unsigned x = 1; x < 8; ++x)
                assert(isfinite(row[4*x]) && row[4*x] >= row[4*x-4]);
        }
    }
    av_free(m);
}


static void check_l8_lift(struct dvbridge_renderer *renderer, pl_gpu gpu,
                          const struct dvbridge_policy *base, const struct pl_frame *source,
                          const AVDOVIMetadata *metadata, size_t bytes, pl_tex target)
{
    AVDOVIMetadata *isolated = av_memdup(metadata, bytes);
    assert(isolated);
    *av_dovi_get_ext(isolated, 0) = (AVDOVIDmData){.level=1, .l1={12,3849,2290}};
    isolated->num_ext_blocks = 2;
    AVDOVIDmData *trim = av_dovi_get_ext(isolated, 1);
    /* V6 #339 frames 1802 and 1994, 1000-nit BT.2020 anchor. */
    const unsigned trims[][2] = {{2048,2048}, {0,4095}, {4095,0}};
    struct dvbridge_curve_config replacement = {
        .revision=base->revision, .source_hdr=true, .output_hdr10=true,
        .target_nits=1000, .sdr_white_nits=203,
        .hdr_mapping={.mode=PL_CB1_BASE_HDR, .target_peak=1000,
                      .compressor={.threshold_nits=150, .ratio=2, .knee_stops=1}},
    };
    struct dvbridge_policy policy = *base;
    policy.expert_black_nits = 0;
    for (unsigned hdr = 0; hdr < 2; hdr++) {
        if (hdr) {
            policy.mode = DVBRIDGE_MODE_HDR10_EXPERT;
            policy.lldv_edid_generation = policy.lldv_edid_version = 0;
            memset(policy.lldv_primaries, 0, sizeof(policy.lldv_primaries));
        }
        const unsigned targets[] = {600, 1000, 2600};
        for (unsigned t = 0; t < sizeof(targets)/sizeof(targets[0]); t++) {
            policy.tv.peak_nits = targets[t];
            replacement.target_nits = replacement.hdr_mapping.target_peak = targets[t];
            float pixels[3][32], profile[3][32];
            for (unsigned i = 0; i < 3; i++) {
                *trim = player_led_l8(trims[i][0], trims[i][1]);
                trim->l8.ms_weight = 2048;
                trim->dvbridge_original_bytes[8] = 8;
                render_creative_receipt(renderer, &policy, source, isolated, bytes, target, NULL);
                reference_read(gpu, hdr ? dvbridge_render_texture(renderer) : target,
                               0, 0, 8, 1, pixels[i]);
                const struct dvbridge_creative_plan receipt =
                    render_creative_receipt(renderer, &policy, source, isolated, bytes, target, &replacement);
                assert(!(receipt.applied_levels & (1u << 8)) && !receipt.l8_coverage.applied);
                assert(receipt.l8_coverage.preserved == receipt.l8_coverage.present);
                reference_read(gpu, hdr ? dvbridge_render_texture(renderer) : target,
                               0, 0, 8, 1, profile[i]);
            }
            trim->l8.target_mid_contrast = 3072;
            trim->l8.clip_trim = 1024;
            trim->dvbridge_original_bytes[10] = 0xc0;
            trim->dvbridge_original_bytes[11] = 0x04;
            render_creative_receipt(renderer, &policy, source, isolated, bytes, target, &replacement);
            float without_native_tone[32];
            reference_read(gpu, hdr ? dvbridge_render_texture(renderer) : target,
                           0, 0, 8, 1, without_native_tone);
            assert(!memcmp(profile[0], without_native_tone, sizeof(without_native_tone)));

            trim->l8.trim_saturation_gain = 2304;
            trim->dvbridge_original_bytes[7] = 0x90;
            const struct dvbridge_creative_plan colour_receipt =
                render_creative_receipt(renderer, &policy, source, isolated, bytes, target, &replacement);
            /* At 600 nits the P3 master is nearer than the BT.2020 grade. */
            assert(!!(colour_receipt.applied_levels & (1u << 8)) == (targets[t]!=600));
            assert(colour_receipt.l8_coverage.applied == (targets[t]==600?0:1u<<4));
            for (unsigned i = 1; i < 3; i++) {
                assert(!memcmp(profile[0], profile[i], sizeof(profile[0])));
                assert(fabsf(pixels[i][0] - pixels[0][0]) < 1e-6f);
            }
            /* Mid-low ramp step. Lift stays directional and preserves detail. */
            assert(pixels[1][12] > pixels[0][12] && pixels[0][12] > pixels[2][12]);
            assert(pixels[2][12] > pixels[2][8]);
            const float cap = hdr ? pl_hdr_rescale(PL_HDR_NITS, PL_HDR_PQ, policy.tv.peak_nits) : 1;
            for (unsigned i = 0; i < 3; i++)
                for (unsigned x = 0; x < 8; x++)
                    for (unsigned c = 0; c < 3; c++) {
                        const float v = pixels[i][4*x+c];
                        assert(isfinite(v) && v >= 0 && v <= cap + 1e-6f);
                        assert(fabsf(v - pixels[i][4*x]) < 0.003f);
                    }
        }
    }
    av_free(isolated);
}

static void check_l3_scene_codes(pl_gpu gpu,struct dvbridge_renderer *renderer,
    const AVDOVIMetadata *meta,size_t bytes,pl_tex target,pl_tex carrier)
{
    AVDOVIMetadata *m=av_memdup(meta,bytes);
    assert(m);
    const unsigned ramp[]={0,64,80,120,160,560,725,924};
    for(unsigned colour=0;colour<2;colour++){
        struct pl_frame src=ramp_frame(gpu,8,8,colour?472:512,colour?568:512,ramp);
        uint8_t expected[5][2][32];
        for(unsigned dv=0;dv<2;dv++){
            struct dvbridge_policy policy={.revision=1,
                .mode=dv?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
                .tv={1000,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
            float control[32],hdr_reference[32];
            for(int i=0;i<5;i++){
                /* Vary the encoding of the minimum and mean independently. */
                const int lo=(int[]){0,0,128,-128,0}[i];
                const int mid=(int[]){0,0,0,128,-128}[i];
                *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,
                    .l1={i?354-2*lo:0,3696,2081-2*mid}};
                *av_dovi_get_ext(m,1)=l3_offsets(2048+lo,2048,2048+mid);
                m->num_ext_blocks=2;
                struct dvbridge_creative_plan cp;
                assert(dvbridge_render_player_led(renderer,&policy,&src,m,bytes,1,NAN,target,&cp)==CB1_MASTER_READY);
                assert(cp.analysis[0]==(i?354:0) && cp.analysis[2]==2081);
                float rgb[32];
                reference_read(gpu,target,0,0,8,1,rgb);
                if(!i)memcpy(control,rgb,sizeof(control));
                if(i && !colour){
                    assert(4095*(wire_pq(control[8],1000)-wire_pq(rgb[8],1000))>4);
                    assert(rgb[0]==control[0]);
                    /* Only the lower Hermite span depends on the minimum.
                     * Changing the mean by a fractional code moves both spans. */
                    if(!mid)for(int x=5;x<8;x++)assert(rgb[4*x]==control[4*x]);
                }
                for(unsigned depth=0;depth<2;depth++){
                    const unsigned bits=10+2*depth;
                    uint8_t row[32];
                    assert(dvbridge_pack_player_led_422(renderer,&policy,target,carrier,bits,false));
                    read_pack(gpu,carrier,row);
                    if(colour)check_pack_oracle(rgb,row,bits,&policy);
                    if(!dv)memcpy(expected[i][depth],row,32);
                    assert(!memcmp(row,expected[i][depth],32));
                    if(i && !mid)assert(!memcmp(row,expected[1][depth],32));
                }
                if(!dv){
                    float hdr[32];
                    render_creative_receipt(renderer,&policy,&src,m,bytes,target,NULL);
                    reference_read(gpu,dvbridge_render_texture(renderer),0,0,8,1,hdr);
                    if(!i)memcpy(hdr_reference,hdr,sizeof(hdr));
                    if(i==1){
                        if(!colour)assert((hdr_reference[8]-hdr[8])*4095>4);
                        memcpy(hdr_reference,hdr,sizeof(hdr));
                    }
                    if(i>1)assert((!memcmp(hdr_reference,hdr,sizeof(hdr)))==!mid);
                }
            }
            /* A compatibility carrier alone cannot activate CM4 shadows. */
            m->num_ext_blocks=1;
            *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={354,3696,2081}};
            const enum cb1_cmv40_mode modes[]={CB1_CMV40_DISABLED,CB1_CMV40_AUTO2,
                CB1_CMV40_ALWAYS,CB1_CMV40_DISABLED};
            for(unsigned i=0;i<4;i++){
                dvbridge_renderer_set_cmv40(renderer,&(struct cb1_cmv40_options){.mode=modes[i]});
                struct dvbridge_creative_plan cp;
                assert(dvbridge_render_player_led(renderer,&policy,&src,m,bytes,1,NAN,target,&cp)==CB1_MASTER_READY);
                assert(cp.cmv40_status==(modes[i]?CB1_CMV40_APPEND:CB1_CMV40_OFF));
                float row[32];
                reference_read(gpu,target,0,0,8,1,row);
                assert(!cp.authored_cm4_analysis);
                if(!i)memcpy(control,row,sizeof(control));
                else assert(!memcmp(row,control,sizeof(control)));
            }
        }
        free_source(gpu,src);
    }
    av_free(m);
}

static void check_l3_mid_contrast(pl_gpu gpu,struct dvbridge_renderer *renderer,
    const struct dvbridge_policy *base,const AVDOVIMetadata *meta,size_t bytes,pl_tex target)
{
    const unsigned ramp[]={0,160,314,390,430,520,650,740};
    struct pl_frame src=ramp_frame(gpu,8,8,512,512,ramp);
    AVDOVIMetadata *m=av_memdup(meta,bytes);
    assert(m);
    m->num_ext_blocks=3;
    for(unsigned hdr=0;hdr<2;hdr++){
        struct dvbridge_policy policy={.revision=1,
            .mode=hdr?DVBRIDGE_MODE_HDR10_EXPERT:DVBRIDGE_MODE_PLAYER_LED,
            .tv={2000,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
        /* With no compression the two sides of the cubic can be checked
         * directly. Sample 390 lies between the two effective pivots. */
        const unsigned means[]={1500,1500,1500,1628,1500};
        float pixels[5][32];
        for(unsigned i=0;i<5;i++){
            *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={0,3079,means[i]}};
            *av_dovi_get_ext(m,1)=l3_offsets(2048,2048,i==2?2112:2048);
            AVDOVIDmData *trim=av_dovi_get_ext(m,2);
            *trim=player_led_colour_anchor(38,2048,2048);
            if(i)trim->l8.target_mid_contrast=trim->dvbridge_original_bytes[10]=0;
            struct dvbridge_creative_plan cp=render_creative_receipt(renderer,&policy,&src,m,bytes,target,NULL);
            assert(!!(cp.applied_levels&(1u<<3))==(i==2));
            assert(!!(cp.l8_coverage.applied&(1u<<6))==!!i);
            reference_read(gpu,hdr?dvbridge_render_texture(renderer):target,0,0,8,1,pixels[i]);
            const double pivot=(i==2 || i==3)?1628:1500;
            for(unsigned x=1;x<8;x++){
                const double neutral=4095*(hdr?pixels[0][4*x]:wire_pq(pixels[0][4*x],2000));
                const double actual=4095*(hdr?pixels[i][4*x]:wire_pq(pixels[i][4*x],2000));
                const double span=neutral<pivot?pivot:3079-pivot;
                const double u=fmax(0,1-fabs(neutral-pivot)/span);
                const double expected=i?-.5*(neutral-pivot)*u*u:0;
                assert(fabs(actual-neutral-expected)<2);
            }
        }
        assert(pixels[1][12]<pixels[0][12] && pixels[2][12]>pixels[0][12]);
        assert(!memcmp(pixels[2],pixels[3],sizeof(pixels[0])));
        assert(!memcmp(pixels[1],pixels[4],sizeof(pixels[0])));
        /* Measure source PQ from the uncompressed neutral ramp. Under
         * compression the L8 lobe must follow the resolved CM4 pivot. */
        const unsigned words[]={2048,903,1296,1648,2048,2443,2672,2951,2048};
        const unsigned pivots[]={2290,354,786,1490,2290,3080,3538,3849,2290};
        double input[8],neutral[sizeof(words)/sizeof(words[0])][8];
        for(int x=2;x<=6;x++)
            input[x]=4095*(hdr?pixels[0][4*x]:wire_pq(pixels[0][4*x],2000));
        policy=*base;
        policy.tv.peak_nits=2600;
        policy.expert_black_nits=0;
        if(hdr){
            policy.mode=DVBRIDGE_MODE_HDR10_EXPERT;
            policy.lldv_edid_generation=policy.lldv_edid_version=0;
            memset(policy.lldv_primaries,0,sizeof(policy.lldv_primaries));
        }
        for(unsigned contrast=0;contrast<2;contrast++){
            AVDOVIDmData *trim=av_dovi_get_ext(m,2);
            *trim=player_led_colour_anchor(1,2048,2048);
            if(contrast)trim->l8.target_mid_contrast=trim->dvbridge_original_bytes[10]=0;
            for(unsigned i=0;i<sizeof(words)/sizeof(words[0]);i++){
                for(unsigned canonical=0;canonical<2;canonical++){
                    *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,
                        .l1={canonical?354:12,3849,canonical?pivots[i]:2290}};
                    *av_dovi_get_ext(m,1)=l3_offsets(canonical?2048:2219,2048,canonical?2048:words[i]);
                    struct dvbridge_creative_plan cp=render_creative_receipt(renderer,&policy,&src,m,bytes,target,NULL);
                    assert(cp.analysis[2]==pivots[i] && !!(cp.l8_coverage.applied&(1u<<6))==contrast);
                    float *row=pixels[canonical];
                    reference_read(gpu,hdr?dvbridge_render_texture(renderer):target,0,0,8,1,row);
                    for(unsigned x=1;x<8;x++)assert(row[4*x]>=row[4*x-4]);
                    if(canonical)continue;
                    /* The 100-nit trim fades to neutral at the mastering
                     * peak. Target PQ12 3505 lies between 2081 and 3696. */
                    const double bias=-.5*(3696-3505)/(3696-2081);
                    for(int x=2;x<=6;x++){
                        double q=4095*(hdr?row[4*x]:wire_pq(row[4*x],2600));
                        if(!contrast){neutral[i][x]=q;continue;}
                        double d=input[x]-pivots[i];
                        double span=d<0?pivots[i]-354:3849-pivots[i];
                        double u=span>0?fmax(0,1-fabs(d)/span):0;
                        assert(fabs(q-neutral[i][x]-bias*d*u*u)<.5);
                    }
                }
                const double mean=v6_mean(words[i]);
                if(words[i]==2048)assert(!memcmp(pixels[0],pixels[1],sizeof(pixels[0])));
                if(!contrast){
                    const double target=pl_hdr_rescale(PL_HDR_NITS,PL_HDR_PQ,2600);
                    for(unsigned canonical=0;canonical<2;canonical++){
                        const double m0=canonical?pivots[i]/4095.:mean;
                        const double step=fmax(3849./4095,m0)/1023;
                        for(int x=2;x<=6;x++){
                            double index=input[x]/4095/step,j=floor(index);
                            double a=reference_cm4(j*step,3849./4095,target,m0,354./4095);
                            double b=reference_cm4((j+1)*step,3849./4095,target,m0,354./4095);
                            float value=pixels[canonical][4*x];
                            double actual=hdr?value:wire_pq(value,2600);
                            assert(fabs(actual-a-(b-a)*(index-j))*4095<.5);
                        }
                    }
                }
                if(!i)memcpy(pixels[2],pixels[0],sizeof(pixels[0]));
                if(words[i]==2048)assert(!memcmp(pixels[2],pixels[0],sizeof(pixels[0])));
            }
        }
    }
    av_free(m);
    free_source(gpu,src);
}

static void check_l8_mid_contrast(struct dvbridge_renderer *renderer, pl_gpu gpu,
                                  const struct dvbridge_policy *base, const struct pl_frame *source,
                                  const AVDOVIMetadata *metadata, size_t bytes, pl_tex target)
{
    AVDOVIMetadata *isolated = av_memdup(metadata, bytes);
    assert(isolated);
    AVDOVIDmData *analysis = av_dovi_get_ext(isolated, 0);
    isolated->num_ext_blocks = 2;
    AVDOVIDmData *trim = av_dovi_get_ext(isolated, 1);
    const unsigned contrast[] = {2048, 4095, 0};
    struct dvbridge_policy policy = *base;
    policy.expert_black_nits = 0;
    for (unsigned hdr = 0; hdr < 2; hdr++) {
        if (hdr) {
            policy.mode = DVBRIDGE_MODE_HDR10_EXPERT;
            policy.lldv_edid_generation = policy.lldv_edid_version = 0;
            memset(policy.lldv_primaries, 0, sizeof(policy.lldv_primaries));
        }
        const unsigned targets[] = {600, 1000, 2600, 1000, 1000};
        for (unsigned t = 0; t < sizeof(targets)/sizeof(targets[0]); t++) {
            policy.tv.peak_nits = targets[t];
            const unsigned peak_code = floorf(4095 * pl_hdr_rescale(PL_HDR_NITS, PL_HDR_PQ, targets[t]));
            const unsigned average = t == 3 ? 0 : t == 4 ? peak_code : peak_code/2;
            bool below = false, above = false;
            *analysis = (AVDOVIDmData){.level=1, .l1={0,peak_code,average}};
            uint16_t luma[8*8];
            for (unsigned x = 0; x < 8; x++) {
                const float pq = peak_code * x / (4095.f * 7);
                const uint16_t code = lroundf(pq * 1023);
                for (unsigned y = 0; y < 8; y++)
                    luma[8*y+x] = code << 6;
            }
            struct pl_frame ramp = *source;
            struct pl_tex_params params = source->planes[0].texture->params;
            params.initial_data = luma;
            ramp.planes[0].texture = pl_tex_create(gpu, &params);
            assert(ramp.planes[0].texture);
            float pixels[4][32];
            for (unsigned i = 0; i < 4; i++) {
                const unsigned value = contrast[i%3];
                *trim = player_led_l8(2048, 2048);
                trim->l8.ms_weight = 2048;
                trim->l8.target_mid_contrast = value;
                trim->dvbridge_original_bytes[8] = 8;
                trim->dvbridge_original_bytes[10] = value >> 4;
                trim->dvbridge_original_bytes[11] = (value & 15) << 4 | 8;
                render_creative_receipt(renderer, &policy, &ramp, isolated, bytes, target, NULL);
                reference_read(gpu, hdr ? dvbridge_render_texture(renderer) : target,
                               0, 0, 8, 1, pixels[i]);
            }
            assert(!memcmp(pixels[0], pixels[3], sizeof(pixels[0])));
            const float pivot = average / 4095.f;
            const float tolerance = .25f / 1023;
            for (unsigned x = 1; x < 8; x++) {
                float pq[3];
                for (unsigned i = 0; i < 3; i++)
                    pq[i] = hdr ? pixels[i][4*x] :
                        pl_hdr_rescale(PL_HDR_NITS, PL_HDR_PQ, pixels[i][4*x] * policy.tv.peak_nits);
                const float max_change = pq[1] - pq[0];
                const float min_change = pq[2] - pq[0];
                if (pq[0] < pivot - .003f) {
                    assert(max_change <= tolerance && min_change >= -tolerance);
                    below |= max_change < -tolerance && min_change > tolerance;
                } else if (pq[0] > pivot + .003f) {
                    assert(max_change >= -tolerance && min_change <= tolerance);
                    above |= max_change > tolerance && min_change < -tolerance;
                }
            }
            const float cap = hdr ? pl_hdr_rescale(PL_HDR_NITS, PL_HDR_PQ, policy.tv.peak_nits) : 1;
            for (unsigned i = 0; i < 3; i++)
                for (unsigned x = 0; x < 8; x++)
                    for (unsigned c = 0; c < 3; c++) {
                        const float v = pixels[i][4*x+c];
                        assert(isfinite(v) && v >= 0 && v <= cap + 1e-6f);
                        assert(fabsf(v - pixels[i][4*x]) < 0.003f);
                        if (x)
                            assert(v >= pixels[i][4*(x-1)+c]);
                    }
            assert(below == (average > 0));
            assert(above == (average < peak_code));
            pl_tex_destroy(gpu, &ramp.planes[0].texture);
        }
    }
    av_free(isolated);
}

int main(int argc,char **argv)
{
    check_lldv_reported_l10();
    check_lldv_bt709_target();
    check_lldv_edid_grid_trims();
    struct reference_gpu gl=reference_gpu_create();
    pl_gpu gpu=gl.gl->gpu;
    struct dvbridge_renderer *renderer=dvbridge_renderer_create(gpu);
    assert(renderer);
    struct pl_frame source=source_frame(gpu,8,8,false);
    pl_tex output=reference_texture(gpu,8,8,NULL);
    const pl_fmt rgba8=pl_find_fmt(gpu,PL_FMT_UNORM,4,8,8,PL_FMT_CAP_RENDERABLE);
    pl_tex carrier=pl_tex_create(gpu,pl_tex_params(.w=8,.h=8,.format=rgba8,.renderable=true));
    assert(carrier);
    size_t bytes;
    AVDOVIMetadata *meta=expert_fixture(&bytes,false);
    av_dovi_get_header(meta)->bl_video_full_range_flag=1;
    AVDOVIColorMetadata *color=av_dovi_get_color(meta);
    color->signal_color_space=2; color->signal_full_range_flag=1; color->signal_bit_depth=12;
    const AVRational matrix[9]={{1,1},{0,1},{1,2},{1,1},{-1,4},{-1,4},{1,1},{1,2},{0,1}};
    memcpy(color->ycc_to_rgb_matrix,matrix,sizeof(matrix));
    for(int i=1;i<3;i++)color->ycc_to_rgb_offset[i]=(AVRational){1,2};
    meta->num_ext_blocks=1;
    const struct dvbridge_policy policy={.revision=1,.mode=DVBRIDGE_MODE_PLAYER_LED,
        .tv={1000,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020},.expert_black_nits=.01,
        .lldv_edid_generation=1,.lldv_edid_version=2,.lldv_primaries={.708,.292,.170,.797,.131,.046}};
    check_player_led_domains(gpu,renderer,policy,output,carrier);
    check_spatial_light(gpu,renderer,policy,output);
    check_gui_samples(gpu,renderer,policy,output,carrier);
    check_packed_grid(gpu,renderer,policy,carrier);
    check_neutral_floor(gpu,renderer,policy,output,carrier);
    check_l8_projection(gpu,renderer,meta,bytes,output,carrier);
    check_l8_source_radius(gpu,renderer,meta,bytes,output);
    check_l8_scene_limit(gpu,renderer,meta,output,carrier);
    check_l8_chroma_weight(gpu);
    check_l8_saturation(gpu,renderer,output,carrier);
    check_l8_unity(gpu);
    check_l8_weak_channel();
    check_l8_volume();
    check_l8_chroma_ramps(gpu);
    check_l8_precision(gpu,renderer,output,carrier);
    check_l8_faces(gpu,renderer,output,carrier);
    check_l8_display_basis(gpu,renderer,&policy,meta,bytes,output,carrier);
    check_l8_colour_midpoint(gpu,renderer,&policy,meta,bytes,output,carrier);
    check_home_colour_codes(gpu,renderer,&policy,meta,bytes,output,carrier);
    check_detail_position(renderer,gpu,&policy,false);
    check_detail_position(renderer,gpu,&policy,true);
    check_lldv_mattes(gpu,renderer,&policy,meta,bytes);
    check_reconstructed_mattes(gpu,renderer,&policy,meta,bytes,256,128,16);
    check_dynamic_samples(gpu,renderer,&policy,meta,bytes);
    check_unbracketed_hdr(&policy);
    check_l8_scene_contrast(renderer,gpu,&policy,&source,meta,bytes,output);
    check_l8_pq_response(renderer,gpu,&policy,&source,meta,bytes,output);
    check_l8_lift(renderer,gpu,&policy,&source,meta,bytes,output);
    check_l3_scene_codes(gpu,renderer,meta,bytes,output,carrier);
    check_l3_mid_contrast(gpu,renderer,&policy,meta,bytes,output);
    check_l8_mid_contrast(renderer, gpu, &policy, &source, meta, bytes, output);
    const struct dvbridge_curve_config curve={.revision=1,.source_hdr=true,.output_hdr10=true,
        .target_nits=1000,.sdr_white_nits=203,.num_points=3,.points={{0,0},{200,80},{10000,1000}}};
    struct dvbridge_creative_plan baseline, adjusted;
    float a[32],b[32],again[32];
    uint8_t pack_a[2][32], pack_b[2][32];
    assert(dvbridge_render_player_led(renderer,&policy,&source,meta,bytes,1,NAN,output,&baseline)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,1,a);
    for(unsigned depth=0;depth<2;depth++){
        assert(dvbridge_pack_player_led_422(renderer,&policy,output,carrier,10+2*depth,false));
        read_pack(gpu,carrier,pack_a[depth]);
    }
    assert(dvbridge_render_player_led_curve(renderer,&policy,&source,meta,bytes,1,NAN,output,&adjusted,&curve)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,1,b);
    assert(adjusted.source_hash==baseline.source_hash &&
           adjusted.preserved_levels==baseline.preserved_levels &&
           adjusted.applied_levels==baseline.applied_levels);
    assert(fabsf(a[0]-b[0])<1.0e-6f && fabsf(b[0]-.00001f)<1.0e-6f);
    assert(memcmp(a,b,sizeof(a)));
    // The synthetic LMS basis gives the two sub-floor samples different
    // chromaticities. Check their packed luma below, not the order of red.
    assert(fabsf(b[4]-.00001f)<1.0e-8f);
    for(unsigned i=0;i<8;i++){
        assert(fabsf(a[4*i]*b[4*i+1]-a[4*i+1]*b[4*i])<2.0e-6f);
        assert(fabsf(a[4*i]*b[4*i+2]-a[4*i+2]*b[4*i])<2.0e-6f);
        assert(b[4*i]>=0 && b[4*i]<=1 && (i<2 || b[4*i]>=b[4*i-4]));
    }
    for(unsigned depth=0;depth<2;depth++){
        assert(dvbridge_pack_player_led_422(renderer,&policy,output,carrier,10+2*depth,false));
        read_pack(gpu,carrier,pack_b[depth]);
        assert(memcmp(pack_a[depth],pack_b[depth],32));
        unsigned previous=0;
        for(unsigned i=0;i<8;i++){
            const uint8_t *p=pack_b[depth]+4*i;
            unsigned y=(p[1]<<4)+(p[2]&15),c=(p[0]<<4)+(p[2]>>4);
            if(y<256 || y>3760 || abs((int)c-2048)>8 || p[3]!=255)
                fprintf(stderr,"packed depth %u pixel %u: Y=%u C=%u alpha=%u\n",10+2*depth,i,y,c,p[3]);
            assert(y>=256 && y<=3760 && abs((int)c-2048)<=8 && p[3]==255);
            assert(y>=previous);
            if(i<2)assert(y==(depth?331:332) && c==2048);
            previous=y;
            assert(depth || ((y|c)&3)==0);
        }
    }
    assert(dvbridge_render_player_led_curve(renderer,&policy,&source,meta,bytes,1,NAN,output,NULL,NULL)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,1,again);
    assert(!memcmp(a,again,sizeof(a)));
    // No authored curve: a sparse sample at x=0 on the ramp is exact black
    // with the configured floor; zero light is a valid result too.
    struct dvbridge_identity studio_id={1,2,3};
    dvbridge_renderer_begin_studio_peak(renderer,&studio_id);
    assert(dvbridge_render_player_led(renderer,&policy,&source,meta,bytes,1,NAN,output,NULL)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,1,again);
    glFinish();
    float measured=-1;
    assert(dvbridge_renderer_read_studio_peak(renderer,&studio_id,&measured));
    assert(fabsf(measured-policy.expert_black_nits)<.001f);
    assert(!memcmp(a,again,sizeof(a)));
    dvbridge_renderer_begin_studio_peak(renderer,NULL);
    struct dvbridge_policy zero=policy;
    zero.expert_black_nits=0;
    assert(dvbridge_render_player_led(renderer,&zero,&source,meta,bytes,1,NAN,output,NULL)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,1,b);
    ++studio_id.picture;
    dvbridge_renderer_begin_studio_peak(renderer,&studio_id);
    assert(dvbridge_render_player_led(renderer,&zero,&source,meta,bytes,1,NAN,output,NULL)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,1,again);
    glFinish();
    assert(dvbridge_renderer_read_studio_peak(renderer,&studio_id,&measured) && measured==0);
    assert(dvbridge_renderer_read_studio_output_peak(renderer,&studio_id,&measured) && measured==0);
    assert(!memcmp(b,again,sizeof(b)));
    dvbridge_renderer_begin_studio_peak(renderer,NULL);
    struct dvbridge_curve_config wrong=curve;wrong.target_nits=2000;
    assert(dvbridge_render_player_led_curve(renderer,&policy,&source,meta,bytes,1,NAN,output,NULL,&wrong)==CB1_MASTER_INVALID);
    struct dvbridge_policy no_edid=policy;no_edid.lldv_edid_version=0;
    assert(dvbridge_render_player_led_curve(renderer,&no_edid,&source,meta,bytes,1,NAN,output,NULL,&curve)==CB1_MASTER_INVALID);


    // Point-free processing shares the post-trim film stage and packing.
    struct dvbridge_curve_config profile=curve;
    profile.num_points=0;
    profile.profile_id=31; profile.profile_revision=1;
    profile.processing=(struct pl_cb1_processing){.profile_id=31,.profile_revision=1,
        .mask=UINT64_C(1)<<PL_CB1_TWEAK_EXPOSURE};
    profile.processing.values[PL_CB1_TWEAK_EXPOSURE]=-1;
    assert(dvbridge_render_player_led_curve(renderer,&policy,&source,meta,bytes,1,NAN,
        output,&adjusted,&profile)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,1,b);
    assert(memcmp(a,b,sizeof(a)) && adjusted.source_hash==baseline.source_hash);
    for(unsigned i=1;i<8;i++)
        assert(fabsf(b[4*i]-pl_cb1_processing_luma(&profile.processing,a[4*i]))<.002f);
    for(unsigned depth=0;depth<2;depth++){
        assert(dvbridge_pack_player_led_422(renderer,&policy,output,carrier,10+2*depth,false));
        read_pack(gpu,carrier,pack_b[depth]);
        assert(memcmp(pack_a[depth],pack_b[depth],32));
    }
    assert(dvbridge_render_player_led(renderer,&policy,&source,meta,bytes,1,NAN,output,NULL)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,1,again);
    assert(!memcmp(a,again,sizeof(a)));

    profile.processing=(struct pl_cb1_processing){.quick={.black_nits=(float)policy.expert_black_nits,
        .white_nits=203,.peak_nits=1000,.domain_nits=1000,.shadow_end_nits=203,.shadow_strength=.5}};
    profile.black_nits=(float)policy.expert_black_nits;profile.gamut=policy.tv.gamut;
    assert(dvbridge_render_player_led_curve(renderer,&policy,&source,meta,bytes,1,NAN,
        output,NULL,&profile)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,1,b);
    assert(memcmp(a,b,sizeof a));
    for(unsigned i=0;i<8;i++)
        assert(fabs(b[4*i]*1000-quick_nits_reference(&profile.processing.quick,a[4*i]*1000))<.2);
    assert(dvbridge_render_player_led(renderer,&policy,&source,meta,bytes,1,NAN,output,NULL)==CB1_MASTER_READY);
    reference_read(gpu,output,0,0,8,1,again);
    assert(!memcmp(a,again,sizeof(a)));

    check_native_inputs(gpu,renderer,&policy,output,carrier);
    check_asymmetric(gpu,renderer,&policy,meta,bytes,output,carrier,&curve);
    check_post_trim_gain(gpu,renderer,&source,&policy,meta,bytes,output,&curve);
    check_advanced_target(gpu,renderer,&policy,&source,meta,bytes,output,carrier);
    check_fel(gpu,renderer,&source,&policy,meta,bytes,output,&profile,carrier);
    check_dynamic_limit(gpu,renderer,&policy,&source,meta,bytes,output);
    check_l3_receipt(renderer,&policy,&source,meta,bytes,output);
    check_l2_receipt(gpu,renderer,&policy,&source,meta,bytes,output);
    if(argc==2 && !strcmp(argv[1],"host")){
        struct pl_frame fhd=source_frame(gpu,3840,2160,false);
        const pl_buf host=pl_buf_create(gpu,pl_buf_params(.size=(size_t)3840*2160*4*sizeof(float),
            .storable=true,.host_mapped=true,.host_readable=true));
        assert(host && host->data);
        pl_tex scratch=pl_tex_create(gpu,pl_tex_params(.w=3840,.h=2160,.format=rgba8,.renderable=true));
        assert(scratch);
        unsigned rows[2];
        for(unsigned quick=0;quick<2;quick++){
            const struct dvbridge_curve_config *selected=quick?&profile:&curve;
            assert(dvbridge_render_player_led_curve(renderer,&policy,&source,meta,bytes,1,NAN,
                output,&adjusted,selected)==CB1_MASTER_READY);
            reference_read(gpu,output,0,0,8,1,b);
            assert(dvbridge_render_player_led_host_curve(renderer,&policy,&fhd,meta,bytes,1,NAN,
                scratch,host,&adjusted,rows,NULL,selected)==CB1_MASTER_READY);
            glFinish();
            assert(rows[0]==0 && rows[1]==2160);
            const float *first_row=(const float *)host->data;
            for(unsigned i=0;i<32;i++) assert(fabsf(first_row[i]-b[i])<1e-5f);
        }

        /* An overlay in the bottom bar extends the host rows without exposing
         * a line on the other side. Test straight SDR and premultiplied PQ. */
        const unsigned saved_count=meta->num_ext_blocks;
        *av_dovi_get_ext(meta,meta->num_ext_blocks++)=(AVDOVIDmData){.level=5,.l5={
            .top_offset=180,.bottom_offset=180}};
        const int subtitle_y=2100, subtitle_x=4;
        const size_t components=(size_t)3840*2160*4;
        const size_t pixel=((size_t)(2159-subtitle_y)*3840+subtitle_x)*4;
        const float lut[]={0,1};
        pl_tex degamma=pl_tex_create(gpu,pl_tex_params(.w=2,.h=1,
            .format=pl_find_fmt(gpu,PL_FMT_FLOAT,1,16,32,PL_FMT_CAP_SAMPLEABLE|PL_FMT_CAP_LINEAR),.sampleable=true,.initial_data=lut));
        assert(degamma);
        for(unsigned pq=0;pq<2;pq++){
            void *pixels=calloc(components,pq?sizeof(float):sizeof(uint8_t));
            assert(pixels);
            if(pq){
                float *d=pixels;
                d[pixel]=d[pixel+1]=d[pixel+2]=.25f; // 0.5 PQ encoded at 50% coverage
                d[pixel+3]=.5f;
            }else{
                uint8_t *d=pixels;
                d[pixel]=d[pixel+1]=d[pixel+2]=255;
                d[pixel+3]=128;
            }
            pl_tex overlay=pl_tex_create(gpu,pl_tex_params(.w=3840,.h=2160,
                .format=pl_find_named_fmt(gpu,pq?"rgba16f":"rgba8"),
                .sampleable=true,.initial_data=pixels));
            free(pixels);
            assert(overlay);
            const struct dvbridge_native_overlay ui={.texture=overlay,.degamma=degamma,
                .input_pq=pq,.rect={subtitle_x,subtitle_y,subtitle_x+2,subtitle_y+1}};
            assert(dvbridge_render_player_led_host_curve(renderer,&policy,&fhd,meta,bytes,1,NAN,
                scratch,host,&adjusted,rows,&ui,NULL)==CB1_MASTER_READY);
            glFinish();
            assert(rows[0]==180 && rows[1]==subtitle_y+1);
            const float *data=(const float*)host->data;
            const size_t at=((size_t)subtitle_y*3840+subtitle_x)*4;
            const float expected=pq? .5f*pl_hdr_rescale(PL_HDR_PQ,PL_HDR_NITS,.5f)/policy.tv.peak_nits :
                203.0f*(128.0f/255.0f)/policy.tv.peak_nits;
            for(unsigned c=0;c<3;c++){
                assert(fabsf(data[at+c]-expected)<.0008f);
                assert(data[at+4+c]==0);
            }
            pl_tex_destroy(gpu,&overlay);
        }
        pl_tex_destroy(gpu,&degamma);
        meta->num_ext_blocks=saved_count;

        pl_buf buf=host;
        pl_buf_destroy(gpu,&buf);
        pl_tex_destroy(gpu,&scratch);
        free_source(gpu,fhd);
    }
    dvbridge_renderer_destroy(renderer);
    pl_tex_destroy(gpu,&carrier);
    pl_tex_destroy(gpu,&output);
    free_source(gpu,source);
    reference_gpu_destroy(&gl);
    av_free(meta);
    puts("PASS player-led curve preserves the EDID target and 10/12-bit YCbCr 4:2:2 codes");
}
