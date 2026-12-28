/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "cb1_hdr10_expert.h"
#include "dvbridge_render.h"
#include "hdr10_expert_fixture.h"
#include <libplacebo/opengl.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static void read_pixels(pl_gpu gpu,pl_tex texture,float pixels[8])
{
    GLuint fbo;glGenFramebuffers(1,&fbo);glBindFramebuffer(GL_FRAMEBUFFER,fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,
        pl_opengl_unwrap(gpu,texture,NULL,NULL,NULL),0);
    assert(glCheckFramebufferStatus(GL_FRAMEBUFFER)==GL_FRAMEBUFFER_COMPLETE);
    glReadPixels(0,0,2,1,GL_RGBA,GL_FLOAT,pixels);assert(glGetError()==GL_NO_ERROR);
    glBindFramebuffer(GL_FRAMEBUFFER,0);glDeleteFramebuffers(1,&fbo);
}
static double pq(double nits)
{
    double x=pow(nits/10000,2610.0/16384);
    return pow((3424.0/4096+(2413.0/128)*x)/(1+(2392.0/128)*x),2523.0/32);
}

static void check_neutral_ramp(pl_gpu gpu, const struct pl_frame *base,
                               AVDOVIMetadata *m, size_t bytes, struct dvbridge_policy policy)
{
    /* The guard band keeps the chroma filter away from the neutral ramp. */
    enum { RAMP = 877, START = 896, BLOCK = 32, W = START + 7*BLOCK, H = 8 };
    static const uint16_t patches[][3] = {
        {512,511,512}, {512,513,512}, {512,512,511}, {512,512,513},
        /* 75% BT.2020 red, green and blue in narrow range. */
        {237,418,848}, {509,270,203}, {103,848,485},
    };
    uint16_t y[W*H], uv[W*H/2];
    for (unsigned i=0; i<W*H; ++i) {
        const unsigned x = i%W;
        unsigned luma = x < RAMP ? 64+x : 512, chroma = 512;
        if (x >= START) {
            const uint16_t *patch = patches[(x-START)/BLOCK];
            luma = patch[0];
            chroma = patch[1+(x%2)];
        }
        y[i] = luma << 6;
        if (i<W*H/2)
            uv[i] = chroma << 6;
    }
    struct pl_frame frame = *base;
    frame.crop.x1 = W;
    frame.planes[0].texture=pl_tex_create(gpu, pl_tex_params(.w=W,.h=H,
        .format=base->planes[0].texture->params.format,.sampleable=true,.initial_data=y));
    frame.planes[1].texture=pl_tex_create(gpu, pl_tex_params(.w=W/2,.h=H/2,
        .format=base->planes[1].texture->params.format,.sampleable=true,.initial_data=uv));
    const bool paired = !av_dovi_get_header(m)->disable_residual_flag;
    struct pl_frame el = frame;
    if (paired) {
        for (unsigned i=0; i<W*H; ++i)
            y[i] = 512 << 6;
        el.planes[0].texture=pl_tex_create(gpu, pl_tex_params(.w=W,.h=H,
            .format=base->planes[0].texture->params.format,.sampleable=true,.initial_data=y));
        el.planes[1].texture=pl_tex_create(gpu, pl_tex_params(.w=W/2,.h=H/2,
            .format=base->planes[1].texture->params.format,.sampleable=true,.initial_data=y));
        assert(el.planes[0].texture && el.planes[1].texture);
        frame.enhancement_layer = &el;
    }
    struct dvbridge_renderer *r = dvbridge_renderer_create(gpu);
    assert(r && frame.planes[0].texture && frame.planes[1].texture);
    policy.expert_output_limited=false;
    const bool player_led = policy.mode == DVBRIDGE_MODE_PLAYER_LED;
    pl_tex linear = NULL;
    if (player_led) {
        pl_fmt rgba = pl_find_fmt(gpu,PL_FMT_FLOAT,4,32,32,PL_FMT_CAP_RENDERABLE|PL_FMT_CAP_SAMPLEABLE);
        linear = pl_tex_create(gpu,pl_tex_params(.w=W,.h=H,.format=rgba,.sampleable=true,.renderable=true));
        assert(linear);
        assert(dvbridge_render_player_led(r,&policy,&frame,m,bytes,0,paired ? 0 : NAN,linear,NULL)==CB1_MASTER_READY);
    }
    for (unsigned bits=10; bits<=12; bits+=2) {
        const bool packed = player_led || bits==12;
        const struct dvbridge_identity id={7,bits,1};
        const struct dvbridge_geometry g={W,H,0,0,W,H,W,H};
        pl_fmt fmt = packed ? pl_find_fmt(gpu,PL_FMT_UNORM,4,8,8,PL_FMT_CAP_RENDERABLE) :
            pl_find_fmt(gpu,PL_FMT_FLOAT,4,32,32,PL_FMT_CAP_RENDERABLE);
        pl_tex dst=pl_tex_create(gpu, pl_tex_params(.w=W,.h=H,.format=fmt,.renderable=true));
        assert(dst);
        policy.expert_output_bits=bits;
        policy.expert_output_limited=packed;
        if (player_led) {
            assert(dvbridge_pack_player_led_422(r,&policy,linear,dst,bits,false));
        } else {
            assert(dvbridge_render_hdr10_policy_rgb(r,&policy,&id,&frame,m,bytes,0,0,g));
            if (bits==12)
                assert(dvbridge_render_hdr10_policy_pack422(r,dst));
            else
                assert(dvbridge_render_hdr10_policy_resolve(r,dst,false,false,bits));
        }
        GLuint fbo=0;
        pl_opengl_unwrap(gpu,dst,NULL,NULL,&fbo);
        assert(fbo);
        glBindFramebuffer(GL_FRAMEBUFFER,fbo);
        if (packed) {
            uint8_t row[W*4];
            glReadPixels(0,0,W,1,GL_RGBA,GL_UNSIGNED_BYTE,row);
            for (unsigned x=0; x<RAMP; ++x)
                assert(16*row[4*x] + (row[4*x+2]>>4) == 2048);
            assert(row[1] < row[4*(RAMP-1)+1]);
            for (unsigned band=0; band<4; ++band) {
                unsigned x = START + band*BLOCK + BLOCK/2 + band/2;
                int c = 16*row[4*x] + (row[4*x+2]>>4);
                assert(band%2 ? c > 2048 : c < 2048);
            }
            for (unsigned i=0; i<3; ++i) {
                unsigned x = START + (4+i)*BLOCK + BLOCK/2;
                assert((row[4*x] > 128) == (i==2));
                assert((row[4*x+4] > 128) == (i==0));
            }
        } else {
            float row[W*4];
            glReadPixels(0,0,W,1,GL_RGBA,GL_FLOAT,row);
            for (unsigned x=0; x<RAMP; ++x)
                assert(row[4*x]==row[4*x+1] && row[4*x]==row[4*x+2]);
            assert(row[0] < row[4*(RAMP-1)]);
            for (unsigned band=0; band<4; ++band) {
                unsigned x = START + band*BLOCK + BLOCK/2;
                float delta = row[4*x+(band<2 ? 2 : 0)] - row[4*x+1];
                assert(band%2 ? delta > 0 : delta < 0);
            }
            for (unsigned i=0; i<3; ++i) {
                const float *rgb = row + 4*(START + (4+i)*BLOCK + BLOCK/2);
                assert(rgb[i] > rgb[(i+1)%3] && rgb[i] > rgb[(i+2)%3]);
            }
        }
        assert(glGetError()==GL_NO_ERROR);
        glBindFramebuffer(GL_FRAMEBUFFER,0);
        if (!player_led)
            assert(dvbridge_render_policy_commit(r,&id,dst));
        pl_tex_destroy(gpu,&dst);
    }
    pl_tex_destroy(gpu,&linear);
    dvbridge_renderer_destroy(r);
    if (paired) {
        pl_tex_destroy(gpu,&el.planes[1].texture);
        pl_tex_destroy(gpu,&el.planes[0].texture);
    }
    pl_tex_destroy(gpu,&frame.planes[1].texture);
    pl_tex_destroy(gpu,&frame.planes[0].texture);
}

/* Neutral FEL codes can sit closer to a half step than one LUT sampling
 * phase. Check the packed output against the RPU, with a single rounding. */
static void check_fel_rounding(pl_gpu gpu, const struct pl_frame *base,
                               AVDOVIMetadata *m, size_t bytes, pl_tex linear,
                               struct dvbridge_policy ll, bool compressed)
{
    av_dovi_get_header(m)->coef_log2_denom=23;
    AVDOVIDataMapping *map=av_dovi_get_mapping(m);
    for (unsigned c=0; c<3; c++) {
        map->curves[c].poly_coef[0][1]=1<<23;
        map->nlq[c]=(AVDOVINLQParams){.vdr_in_max=1<<20,.nlq_offset=512,.linear_deadzone_slope=2048};
    }
    const AVDOVIDmData l1=compressed ? (AVDOVIDmData){.level=1,.l1={12,3849,2290}} :
                                      (AVDOVIDmData){.level=1,.l1={0,2081,1229}};
    const AVDOVIDmData l3=compressed ? l3_offsets(2219,2048,2048) : l3_offsets(2048,1007,1434);
    struct pl_frame bl=*base,el=*base;
    uint16_t y[64],residual[64];
    /* The RPU's first half-step in 12-bit video lies between 2351 and
     * 2352. Use four identical rows on either side of the change in BL. */
    const int base_code[]={64, 651};
    for (int i=0; i<64; i++) {
        y[i]=(i%8==7?940:base_code[i/32])<<6;
        residual[i]=(512+i%8)<<6;
    }
    pl_fmt fmt=base->planes[0].texture->params.format;
    bl.planes[0].texture=pl_tex_create(gpu,pl_tex_params(.w=8,.h=8,.format=fmt,.sampleable=true,.initial_data=y));
    el.planes[0].texture=pl_tex_create(gpu,pl_tex_params(.w=8,.h=8,.format=fmt,.sampleable=true,.initial_data=residual));
    /* The decoder supplies distinct base and enhancement textures. */
    for (int i=0; i<32; i++)
        residual[i]=512<<6;
    el.planes[1].texture=pl_tex_create(gpu,pl_tex_params(.w=4,.h=4,.format=base->planes[1].texture->params.format,
        .sampleable=true,.initial_data=residual));
    bl.enhancement_layer=&el;
    pl_tex carrier=pl_tex_create(gpu,pl_tex_params(.w=8,.h=8,.renderable=true,
        .format=pl_find_fmt(gpu,PL_FMT_UNORM,4,8,8,PL_FMT_CAP_RENDERABLE)));
    struct dvbridge_renderer *r=dvbridge_renderer_create(gpu);
    assert(r && bl.planes[0].texture && el.planes[0].texture && el.planes[1].texture && carrier);
    dvbridge_renderer_set_fel_filter(r,DVBRIDGE_FEL_REFERENCE);
    /* Include display limits on either side of a transport half-step. */
    const struct { double peak, black; } targets[]={
        {50,0}, {300,0}, {440,0}, {600,0}, {700,0}, {932,0}, {1000,0},
        {1795,0}, {1894,0}, {2145,0}, {2600,0}, {2622,0}, {1000,.1437}, {1000,.1493},
        {1000,.2512}, {1000,.283},
    };
    enum { ORIGINAL, MID_STEP, MID_NEUTRAL, SHARED_FLOOR, RAISED_FLOOR, ZERO_FLOOR, LOW_WHITE, NO_L8 };
    struct dvbridge_identity id={9,0,1};
    for (unsigned t=0; t<sizeof(targets)/sizeof(*targets); t++)
    for (unsigned dv=0; dv<2; dv++)
    for (unsigned bits=10; bits<=12; bits+=2)
    for (unsigned pass=ORIGINAL; pass<=NO_L8; pass++) {
        /* Warm cache transitions across a one-word Mid change. A Studio
         * curve may share the display floor or intentionally raise it. */
        if (pass!=ORIGINAL && targets[t].peak!=932 && targets[t].peak!=2622 && targets[t].black!=.283)continue;
        if (pass>SHARED_FLOOR && targets[t].black!=.283)continue;
        const bool clip_scene=pass!=ORIGINAL && !compressed;
        *av_dovi_get_ext(m,0)=clip_scene ? (AVDOVIDmData){.level=1,.l1={0,3000,1512}} : l1;
        *av_dovi_get_ext(m,1)=clip_scene ? l3_offsets(2048,2048,2048) : l3;
        m->num_ext_blocks=pass!=ORIGINAL && pass!=NO_L8?3:2;
        if (m->num_ext_blocks==3) {
            AVDOVIDmData *a=av_dovi_get_ext(m,2);
            *a=player_led_colour_anchor(49,2048,2048);
            const unsigned mid=pass==MID_STEP?2049:pass==MID_NEUTRAL?2048:1024;
            a->l8.target_mid_contrast=mid;
            a->dvbridge_original_bytes[10]=mid>>4;
            a->dvbridge_original_bytes[11]=((mid&15)<<4)|8;
        }
        struct dvbridge_policy p=dv?ll:(struct dvbridge_policy){.revision=1,
            .mode=DVBRIDGE_MODE_HDR10_EXPERT,.tv={0,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
        p.tv.peak_nits=targets[t].peak;
        p.expert_black_nits=targets[t].black;
        p.revision=++id.revision;
        const double black=pass==RAISED_FLOOR?1:targets[t].black;
        const struct dvbridge_curve_config profile={.revision=p.revision,.source_hdr=true,
            .output_hdr10=true,.target_nits=p.tv.peak_nits,.sdr_white_nits=203,.black_nits=pass==ZERO_FLOOR?0:black,
            .num_points=3,.points={{0,0},{200,80},{10000,pass==LOW_WHITE?800:p.tv.peak_nits}}};
        const struct dvbridge_curve_config *curve=pass>=SHARED_FLOOR?&profile:NULL;
        if (dv) {
            assert(dvbridge_render_player_led_curve(r,&p,&bl,m,bytes,0,0,linear,NULL,curve)==CB1_MASTER_READY);
            assert(dvbridge_pack_player_led_422(r,&p,linear,carrier,bits,false));
        } else {
            p.expert_output_bits=bits;
            p.expert_output_limited=true;
            id.picture++;
            assert(dvbridge_render_hdr10_policy_rgb_curve(r,&p,&id,&bl,m,bytes,0,0,
                (struct dvbridge_geometry){8,8,0,0,8,8,8,8},curve));
            assert(dvbridge_render_hdr10_policy_pack422_depth(r,carrier,bits));
            assert(dvbridge_render_policy_commit(r,&id,carrier));
        }
        GLuint fbo=0;
        pl_opengl_unwrap(gpu,carrier,NULL,NULL,&fbo);
        assert(fbo);
        uint8_t pixels[8][32];
        glBindFramebuffer(GL_FRAMEBUFFER,fbo);
        glReadPixels(0,0,8,8,GL_RGBA,GL_UNSIGNED_BYTE,pixels);
        glBindFramebuffer(GL_FRAMEBUFFER,0);
        assert(glGetError()==GL_NO_ERROR);
        const int step=1<<(12-bits);
        /* HDR10 has a hard film ceiling before overlays. DV rounds on
         * final packing of the normalized, display-referred signal. */
        const double peak=pq(targets[t].peak)*3504/step;
        const int cap=dv?lround(peak):floor(peak);
        for (int zone=0; zone<2; zone++) {
            const uint8_t *row=pixels[dv?4*zone+1:6-4*zone];
            for (int x=0; x<8; x++) {
                const int code=4*((x==7?940:base_code[zone])-64)+x;
                const double signal=code*(9574.0/8192)/4096;
                const double expected=pass==LOW_WHITE && x==7?pq(800):fmax(pq(black),signal);
                const int value=lround(expected*3504/step);
                const int packed=16*row[4*x+1]+(row[4*x+2]&15);
                /* Compression and Mid preserve the plateaus. Clip with
                 * no active trim must still reproduce every interior code. */
                if ((!compressed && (pass==ORIGINAL || pass==MID_NEUTRAL)) ||
                    signal<=pq(targets[t].black) || x==7)
                    assert(packed==256+step*(value<cap?value:cap));
                assert(packed>=256 && packed<=256+step*cap);
                assert(16*row[4*x]+(row[4*x+2]>>4)==2048);
            }
        }
    }
    dvbridge_renderer_destroy(r);
    pl_tex_destroy(gpu,&carrier);
    pl_tex_destroy(gpu,&el.planes[1].texture);
    pl_tex_destroy(gpu,&el.planes[0].texture);
    pl_tex_destroy(gpu,&bl.planes[0].texture);
}

static void limited_dolby_gray(pl_gpu gpu)
{
    struct dvbridge_renderer *r=dvbridge_renderer_create(gpu);
    assert(r);
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    av_dovi_get_header(m)->vdr_rpu_profile=1;
    AVDOVIColorMetadata *c=av_dovi_get_color(m);
    const int nonlinear[]={9574,0,13802,9574,-1540,-5348,9574,17610,0};
    const int linear[]={7222,8771,390,2654,12430,1300,0,422,15962};
    for(unsigned i=0;i<9;i++){
        c->ycc_to_rgb_matrix[i]=(AVRational){nonlinear[i],8192};
        c->rgb_to_lms_matrix[i]=(AVRational){linear[i],16384};
    }
    c->ycc_to_rgb_offset[0]=(AVRational){1,16};
    c->ycc_to_rgb_offset[1]=c->ycc_to_rgb_offset[2]=(AVRational){1,2};
    uint16_t gray[8*8],neutral[4*4*2];
    for(unsigned i=0;i<8*8;i++)
        gray[i]=(i%2?680:400)<<6;
    for(unsigned i=0;i<4*4*2;i++)
        neutral[i]=512<<6;
    pl_fmt fmt=pl_find_fmt(gpu,PL_FMT_UNORM,1,16,16,PL_FMT_CAP_SAMPLEABLE);
    pl_tex y=pl_tex_create(gpu,pl_tex_params(.w=8,.h=8,.format=fmt,.sampleable=true,
        .initial_data=gray));
    fmt=pl_find_fmt(gpu,PL_FMT_UNORM,2,16,16,PL_FMT_CAP_SAMPLEABLE);
    pl_tex uv=pl_tex_create(gpu,pl_tex_params(.w=4,.h=4,.format=fmt,.sampleable=true,
        .initial_data=neutral));
    fmt=pl_find_fmt(gpu,PL_FMT_FLOAT,4,32,32,PL_FMT_CAP_SAMPLEABLE|PL_FMT_CAP_RENDERABLE);
    pl_tex output=pl_tex_create(gpu,pl_tex_params(.w=8,.h=8,.format=fmt,.sampleable=true,.renderable=true));
    assert(y && uv && output);
    struct pl_frame frame={.num_planes=2,.color=pl_color_space_hdr10,
        .planes={{.texture=y,.components=1,.component_mapping={0}},
            {.texture=uv,.components=2,.component_mapping={1,2},.shift_x=-.5f}},
        .repr={.sys=PL_COLOR_SYSTEM_BT_2020_NC,.levels=PL_COLOR_LEVELS_LIMITED,.bits={16,10,6}},
        .crop={0,0,8,8}};
    struct dvbridge_policy policy={.revision=1,.mode=DVBRIDGE_MODE_HDR10_EXPERT,
        .tv={1000,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020},.expert_output_bits=10};
    const AVDOVIColorMetadata original = *c;
    c->signal_bit_depth=12;
    c->signal_full_range_flag=1;
    check_neutral_ramp(gpu,&frame,m,bytes,policy);
    const struct dvbridge_policy ll={.revision=1,.mode=DVBRIDGE_MODE_PLAYER_LED,
        .tv={1000,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020},.expert_black_nits=.01,
        .lldv_edid_generation=1,.lldv_edid_version=2,.lldv_primaries={.708,.292,.170,.797,.131,.046}};
    check_neutral_ramp(gpu,&frame,m,bytes,ll);
    AVDOVIMetadata *paired = av_memdup(m,bytes);
    assert(paired);
    av_dovi_get_header(paired)->disable_residual_flag=0;
    for (unsigned j=0; j<3; ++j) {
        av_dovi_get_mapping(paired)->nlq[j].nlq_offset=512;
        av_dovi_get_mapping(paired)->nlq[j].vdr_in_max=2048;
        av_dovi_get_mapping(paired)->nlq[j].linear_deadzone_slope=4;
    }
    check_neutral_ramp(gpu,&frame,paired,bytes,policy);
    check_neutral_ramp(gpu,&frame,paired,bytes,ll);
    check_fel_rounding(gpu,&frame,paired,bytes,output,ll,false);
    check_fel_rounding(gpu,&frame,paired,bytes,output,ll,true);
    av_free(paired);
    *c = original;
    for(unsigned variant=0;variant<4;variant++){
        const bool limited=variant&1;
        frame.repr.bits=(variant&2)?(struct pl_bit_encoding){0,10,0}:
            (struct pl_bit_encoding){16,10,6};
        const struct dvbridge_identity id={2,variant+1,1};
        const struct dvbridge_geometry g={8,8,0,0,8,8,8,8};
        policy.expert_output_limited=limited;
        assert(dvbridge_render_hdr10_policy_rgb(r,&policy,&id,&frame,m,bytes,0,0,g));
        assert(dvbridge_render_hdr10_policy_resolve(r,output,false,limited,10));
        float rgb[8];
        read_pixels(gpu,output,rgb);
        for(unsigned x=0;x<8;x+=4){
            assert(rgb[x]>0.1f && rgb[x]<0.9f);
            assert(rgb[x]==rgb[x+1] && rgb[x]==rgb[x+2]);
        }
        assert(dvbridge_render_policy_commit(r,&id,output));
    }
    /* A neutral enhancement layer must preserve grey through both polynomial
     * and MMR reshaping. Include the near-black codes most sensitive to an
     * incorrect chroma centre, and verify that a real residual still acts. */
    uint16_t residual[8*8];
    for(unsigned i=0;i<8*8;i++)
        residual[i]=512<<6;
    pl_tex el_y=pl_tex_create(gpu,pl_tex_params(.w=8,.h=8,.format=y->params.format,
        .sampleable=true,.initial_data=residual));
    assert(el_y);
    frame.repr.bits=(struct pl_bit_encoding){16,10,6};
    struct pl_frame el=frame;
    for(unsigned i=0;i<8*8;i++)
        gray[i]=(i%2?680:100)<<6;
    pl_tex ramp=pl_tex_create(gpu,pl_tex_params(.w=8,.h=8,.format=y->params.format,
        .sampleable=true,.initial_data=gray));
    assert(ramp);
    frame.planes[0].texture=ramp;
    el.planes[0].texture=el_y;
    pl_tex el_uv=pl_tex_create(gpu,pl_tex_params(.w=4,.h=4,.format=uv->params.format,
        .sampleable=true,.initial_data=neutral));
    assert(el_uv);
    el.planes[1].texture=el_uv;
    frame.enhancement_layer=&el;
    av_dovi_get_header(m)->disable_residual_flag=0;
    AVDOVIDataMapping *mapping=av_dovi_get_mapping(m);
    for(int channel=0;channel<3;channel++){
        mapping->nlq[channel].nlq_offset=512;
        mapping->nlq[channel].linear_deadzone_slope=4;
    }
    AVDOVIReshapingCurve *cr=&mapping->curves[2];
    cr->mapping_idc[0]=AV_DOVI_MAPPING_MMR;
    cr->mmr_order[0]=1;
    cr->mmr_coef[0][0][2]=4096;
    policy.expert_output_bits=12;
    policy.expert_output_limited=false;
    const struct dvbridge_geometry g={8,8,0,0,8,8,8,8};
    for(unsigned opt=0;opt<2;opt++){
        dvbridge_renderer_set_processing_optimizations(r,opt);
        float previous=0;
        for(unsigned sample=0;sample<2;sample++){
            mapping->nlq[0].nlq_offset=sample?508:512;
            struct dvbridge_hdr10_session session;
            assert(dvbridge_hdr10_session_init(&session,m,bytes));
            assert(dvbridge_render_hdr10_direct(r,&session,&frame,m,bytes,0,0,g,output,false,false,12));
            float basic[8];
            read_pixels(gpu,output,basic);
            for(unsigned x=0;x<8;x+=4){
                assert(basic[x]>0 && basic[x]<1);
                assert(fabsf(basic[x]-basic[x+1])<=1.0f/4095 &&
                       fabsf(basic[x]-basic[x+2])<=1.0f/4095);
            }
            const struct dvbridge_identity id={3,1+2*opt+sample,1};
            assert(dvbridge_render_hdr10_policy_rgb(r,&policy,&id,&frame,m,bytes,0,0,g));
            assert(dvbridge_render_policy_output(r)->fel_reconstructed);
            assert(dvbridge_render_hdr10_policy_resolve(r,output,false,false,12));
            float rgb[8];
            read_pixels(gpu,output,rgb);
            for(unsigned x=0;x<8;x+=4){
                assert(rgb[x]>0 && rgb[x]<1);
                assert(fabsf(rgb[x]-rgb[x+1])<=1.0f/4095 &&
                       fabsf(rgb[x]-rgb[x+2])<=1.0f/4095);
            }
            assert(rgb[0]>previous);
            previous=rgb[0];
            assert(dvbridge_render_policy_commit(r,&id,output));
        }
    }
    pl_tex_destroy(gpu,&el_uv);
    pl_tex_destroy(gpu,&ramp);
    pl_tex_destroy(gpu,&el_y);
    av_free(m);
    dvbridge_renderer_destroy(r);
    pl_tex_destroy(gpu,&y);
    pl_tex_destroy(gpu,&uv);
    pl_tex_destroy(gpu,&output);
}

int main(void)
{
    EGLDisplay display=eglGetDisplay(EGL_DEFAULT_DISPLAY);
    assert(eglInitialize(display,NULL,NULL) && eglBindAPI(EGL_OPENGL_ES_API));
    const EGLint attributes[]={EGL_SURFACE_TYPE,EGL_PBUFFER_BIT,EGL_RENDERABLE_TYPE,EGL_OPENGL_ES3_BIT,EGL_NONE};
    const EGLint size[]={EGL_WIDTH,1,EGL_HEIGHT,1,EGL_NONE},version[]={EGL_CONTEXT_CLIENT_VERSION,3,EGL_NONE};
    EGLConfig config;EGLint count;assert(eglChooseConfig(display,attributes,&config,1,&count) && count);
    EGLSurface surface=eglCreatePbufferSurface(display,config,size);
    EGLContext context=eglCreateContext(display,config,EGL_NO_CONTEXT,version);
    assert(eglMakeCurrent(display,surface,surface,context));
    pl_opengl gl=pl_opengl_create(NULL,pl_opengl_params(.egl_display=display,.egl_context=context,
        .get_proc_addr=(pl_voidfunc_t (*)(const char *))eglGetProcAddress,.allow_software=true));assert(gl);
    struct dvbridge_renderer *r=dvbridge_renderer_create(gl->gpu);assert(r);
    pl_fmt fmt=pl_find_fmt(gl->gpu,PL_FMT_FLOAT,4,32,32,PL_FMT_CAP_RENDERABLE|PL_FMT_CAP_SAMPLEABLE);assert(fmt);
    const float pixels[]={.9,.9,.9,1,.9,.9,.9,1,.9,.9,.9,1,.9,.9,.9,1};
    pl_tex input=pl_tex_create(gl->gpu,pl_tex_params(.w=2,.h=2,.format=fmt,.sampleable=true,.initial_data=pixels));
    pl_tex output=pl_tex_create(gl->gpu,pl_tex_params(.w=3840,.h=2160,.format=fmt,.renderable=true));assert(input && output);
    struct pl_frame frame={.num_planes=1,.planes={{.texture=input,.components=4,.component_mapping={0,1,2,3}}},.crop={0,0,2,2}};
    size_t bytes;AVDOVIMetadata *m=expert_fixture(&bytes,false);
    void *original=av_memdup(m,bytes);assert(original);
    struct dvbridge_policy policy={.revision=1,.mode=DVBRIDGE_MODE_HDR10_EXPERT,
        .tv={50,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
    struct dvbridge_identity id={1,1,1};
    const double peaks[]={50,600.1,1000,2000,10000};
    for(unsigned p=0;p<5;p++)for(unsigned bits=10;bits<=12;bits+=2)for(unsigned limited=0;limited<2;limited++){
        policy.tv.peak_nits=peaks[p];
        assert(dvbridge_render_hdr10_policy_direct(r,&policy,&id,&frame,m,bytes,0,0,
            (struct dvbridge_geometry){2,2,0,0,3840,2160},output,false,limited,bits));
        float actual[8];read_pixels(gl->gpu,output,actual);
        unsigned span=limited?219u<<(bits-8):(1u<<bits)-1,offset=limited?16u<<(bits-8):0;
        unsigned cap=floor(offset+span*pq(peaks[p]));
        for(unsigned c=0;c<8;c++)if(c%4!=3){
            unsigned code=lround(actual[c]*((1u<<bits)-1));
            assert(code>=offset && code<=cap);
        }
        id.picture++;
    }
    /* Same real RGB composition surface used by Kodi: film first, GUI later. */
    policy.tv.peak_nits=50;policy.expert_output_bits=10;
    assert(dvbridge_render_hdr10_policy_rgb(r,&policy,&id,&frame,m,bytes,0,0,
        (struct dvbridge_geometry){2,2,0,0,2,2}));
    const float gui[]={.8,.8,.8,1};
    glBindTexture(GL_TEXTURE_2D,pl_opengl_unwrap(gl->gpu,dvbridge_render_texture(r),NULL,NULL,NULL));
    glTexSubImage2D(GL_TEXTURE_2D,0,0,0,1,1,GL_RGBA,GL_FLOAT,gui);assert(glGetError()==GL_NO_ERROR);
    glBindTexture(GL_TEXTURE_2D,0);
    assert(dvbridge_render_hdr10_policy_resolve(r,output,false,false,10));
    float actual[8];read_pixels(gl->gpu,output,actual);
    for(unsigned c=0;c<3;c++){
        assert(lround(actual[c]*1023)==lround(.8*1023));
        assert(lround(actual[4+c]*1023)<=(long)floor(pq(50)*1023));
    }
    /* Render HDR10, both LLDV depths, then HDR10 again on an offscreen surface. */
    /* The packed test uses a known linear picture on the same renderer. */
    pl_tex linear=pl_tex_create(gl->gpu,pl_tex_params(.w=2,.h=2,.format=fmt,.sampleable=true,.initial_data=pixels));
    pl_fmt rgba8=pl_find_fmt(gl->gpu,PL_FMT_UNORM,4,8,8,PL_FMT_CAP_RENDERABLE);assert(rgba8);
    pl_tex carrier=pl_tex_create(gl->gpu,pl_tex_params(.w=2,.h=2,.format=rgba8,.renderable=true));
    assert(linear && carrier);
    pl_tex sdr_target=pl_tex_create(gl->gpu,pl_tex_params(.w=2,.h=2,.format=fmt,.renderable=true));
    assert(sdr_target);
    const struct dvbridge_policy sdr={.revision=policy.revision,.mode=DVBRIDGE_MODE_SDR};
    struct pl_frame sdr_frame=frame;sdr_frame.repr.alpha=PL_ALPHA_NONE;
    const struct dvbridge_geometry native={2,2,0,0,2,2,2,2};
    float sdr_before[8], sdr_after[8];
    id.picture++;
    assert(dvbridge_render_hdr10_policy_direct(r,&sdr,&id,&sdr_frame,m,bytes,0,0,native,sdr_target,false,true,10));
    read_pixels(gl->gpu,sdr_target,sdr_before);
    assert(dvbridge_render_policy_commit(r,&id,sdr_target));

    policy.tv.peak_nits=1000;policy.expert_output_limited=true;
    const struct dvbridge_geometry raster={2,2,0,0,3840,2160};
    float before[8], after[8];
    id.picture++;
    assert(dvbridge_render_hdr10_policy_direct(r,&policy,&id,&frame,m,bytes,0,0,raster,output,false,true,10));
    read_pixels(gl->gpu,output,before);
    assert(!dvbridge_render_hdr10_policy_pack422_depth(r,carrier,10));
    assert(!dvbridge_render_hdr10_policy_resolve(r,output,false,true,10));
    assert(dvbridge_render_policy_commit(r,&id,output));

    assert(dvbridge_pack_player_led_422(r,&policy,linear,carrier,10,false));
    assert(dvbridge_pack_player_led_422(r,&policy,linear,carrier,12,false));
    assert(!dvbridge_render_candidate(r));

    id.picture++;
    assert(dvbridge_render_hdr10_policy_direct(r,&policy,&id,&frame,m,bytes,0,0,raster,output,false,true,10));
    read_pixels(gl->gpu,output,after);
    assert(!memcmp(before,after,sizeof(before)));
    assert(dvbridge_render_policy_commit(r,&id,output));
    id.picture++;
    assert(dvbridge_render_hdr10_policy_direct(r,&sdr,&id,&sdr_frame,m,bytes,0,0,native,sdr_target,false,true,10));
    read_pixels(gl->gpu,sdr_target,sdr_after);
    assert(!memcmp(sdr_before,sdr_after,sizeof(sdr_before)));
    assert(dvbridge_render_policy_commit(r,&id,sdr_target));
    pl_tex_destroy(gl->gpu,&sdr_target);
    pl_tex_destroy(gl->gpu,&carrier);pl_tex_destroy(gl->gpu,&linear);

    limited_dolby_gray(gl->gpu);

    assert(!memcmp(m,original,bytes));
    av_free(original);av_free(m);dvbridge_renderer_destroy(r);
    pl_tex_destroy(gl->gpu,&input);pl_tex_destroy(gl->gpu,&output);pl_opengl_destroy(&gl);
    eglMakeCurrent(display,EGL_NO_SURFACE,EGL_NO_SURFACE,EGL_NO_CONTEXT);
    eglDestroyContext(display,context);eglDestroySurface(display,surface);eglTerminate(display);
    puts("PASS scaled 10/12-bit strict film ceilings and bright GUI preservation");
}
