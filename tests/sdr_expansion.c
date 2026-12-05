/* SPDX-License-Identifier: MIT */
#include "reference_test.h"
#include "cb1_sdr_expansion.h"
#include "cb1_hdr10_ai.h"
#include "dvbridge_gl_frame.h"
#include <GLES2/gl2ext.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/shaders/custom.h>

static unsigned image_passes;
extern bool __real_pl_render_image(pl_renderer, const struct pl_frame *, const struct pl_frame *,
    const struct pl_render_params *);
bool __wrap_pl_render_image(pl_renderer r, const struct pl_frame *src, const struct pl_frame *dst,
                             const struct pl_render_params *params)
{
    ++image_passes;
    return __real_pl_render_image(r,src,dst,params);
}

static void compare_hdr10_paths(pl_gpu gpu, struct dvbridge_renderer *renderer,
    const struct pl_frame *source)
{
    const int w=(int)source->crop.x1,h=(int)source->crop.y1;
    struct dvbridge_identity id={32,0,3};
    const struct dvbridge_policy policy={.revision=id.revision,.mode=DVBRIDGE_MODE_HDR10_BASIC};
    pl_dispatch dispatch=pl_dispatch_create(NULL,gpu);
    pl_tex screen=reference_texture(gpu,w,h,NULL);
    float *expected=calloc(w*h*4,sizeof(float)), *actual=calloc(w*h*4,sizeof(float));
    assert(dispatch && expected && actual);
    const unsigned depths[]={10,12,16};
    for (unsigned crop=0;crop<3;++crop) for (unsigned combination=0;combination<6;++combination) {
        const unsigned bits=depths[combination/2];
        const bool limited=combination%2;
        struct dvbridge_geometry g={w,h,0,0,w,h,w,h};
        if (crop==2) { g.y=1; g.height=h-2; }
        if (crop==1) { g.crop[0]=1; g.crop[2]=w-1; g.crop[3]=h; }
        for (unsigned fast=0;fast<2;++fast) {
            ++id.picture;
            unsigned start=image_passes;
            if (fast)
                assert(dvbridge_render_sdr_hdr10(renderer,&policy,&id,source,-.5,g));
            else {
                struct pl_frame pq;
                assert(dvbridge_prepare_sdr_expansion(renderer,&id,source,-.5,false,&pq,NULL)==CB1_AI_READY);
                assert(dvbridge_render_expanded_hdr10(renderer,&policy,&id,g));
            }
            assert(image_passes-start==(fast && !crop ? 1u : 2u));
            pl_tex film=dvbridge_render_texture(renderer);
            assert(film && film->params.format->type==PL_FMT_FLOAT);
            pl_shader sh=pl_dispatch_begin(dispatch);
            assert(pl_shader_custom(sh,&(struct pl_custom_shader){
                .output=PL_SHADER_SIG_COLOR,.body="color=vec4(.17,.08,.12,.41);"}));
            assert(pl_dispatch_finish(dispatch,pl_dispatch_params(.shader=&sh,.target=film,
                .rect={0,0,w/2,h},.blend_params=&pl_alpha_overlay)));
            assert(dvbridge_render_hdr10_policy_resolve(renderer,screen,true,limited,bits));
            reference_read(gpu,screen,0,0,w,h,fast ? actual : expected);
            assert(dvbridge_render_policy_commit(renderer,&id,screen));
            if (fast) assert(!memcmp(actual,expected,w*h*4*sizeof(float)));
        }
    }
    struct dvbridge_geometry g={w,h,0,0,w,h,w,h};
    struct dvbridge_curve_config profile={
        .revision=id.revision+1,.output_hdr10=true,.target_nits=1000,
        .sdr_white_nits=203,.gamut=DVBRIDGE_GAMUT_BT2020,
        .profile_id=42,.profile_revision=2,
        .num_points=2,.points={{0,0},{100,700}},
    };
    for (unsigned staged=0;staged<2;++staged) {
        if (staged) {g.y=1;g.height=h-2;}
        ++id.picture;
        profile.revision=id.revision+1;
        // Stale runtime revision must be rejected before either rendering path.
        assert(!dvbridge_render_sdr_hdr10_curve(renderer,&policy,&id,source,-.5,g,&profile));
        assert(!dvbridge_render_policy_output(renderer));
        profile.revision=id.revision;
        assert(dvbridge_render_sdr_hdr10_curve(renderer,&policy,&id,source,-.5,g,&profile));
        assert(dvbridge_render_policy_output(renderer));
        dvbridge_render_policy_cancel(renderer);
    }
    g=(struct dvbridge_geometry){w,h,0,0,w,h,w,h};
    assert(!dvbridge_render_sdr_hdr10(renderer,&policy,&id,source,NAN,g));
    assert(!dvbridge_render_policy_output(renderer));
    free(actual);free(expected);
    pl_tex_destroy(gpu,&screen);
    pl_dispatch_destroy(&dispatch);
}


static float encode_pq(double nits)
{
    double v = pow(nits / 10000.0, 2610.0 / 16384.0);
    return pow((3424.0 / 4096 + 2413.0 / 128 * v) / (1 + 2392.0 / 128 * v),
               2523.0 / 32);
}

static void read_pq(pl_gpu gpu, pl_tex image, int w, int h, uint16_t *wire)
{
    GLuint fbo, tex=pl_opengl_unwrap(gpu,image,NULL,NULL,NULL);
    glGenFramebuffers(1,&fbo);
    glBindFramebuffer(GL_FRAMEBUFFER,fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,tex,0);
    glReadPixels(0,0,w,h,GL_RGBA,GL_UNSIGNED_SHORT,wire);
    assert(glGetError()==GL_NO_ERROR);
    glBindFramebuffer(GL_FRAMEBUFFER,0);
    glDeleteFramebuffers(1,&fbo);
}

static void test_decoded_planes(pl_gpu gpu, struct dvbridge_renderer *renderer)
{
    const enum dvbridge_gl_layout layouts[]={DVBRIDGE_NV12,DVBRIDGE_YUV420P8,DVBRIDGE_P010};
    const enum pl_color_system matrices[]={PL_COLOR_SYSTEM_BT_601,PL_COLOR_SYSTEM_BT_709,
                                          PL_COLOR_SYSTEM_BT_2020_NC};
    const enum pl_color_primaries primaries[]={PL_COLOR_PRIM_BT_601_625,PL_COLOR_PRIM_BT_709,
                                               PL_COLOR_PRIM_BT_2020};
    struct dvbridge_identity id={19,0,12};
    for (unsigned gamut=0;gamut<3;++gamut) {
        uint16_t limited[4][3];
        for (unsigned layout=0;layout<3;++layout) for (unsigned full=0;full<2;++full) {
            ++id.picture;
            const bool planar=layouts[layout]==DVBRIDGE_YUV420P8;
            const bool ten=layouts[layout]==DVBRIDGE_P010;
            const int count=planar ? 3 : 2;
            const double samples[][3]={{0,0,0},{.5,0,0},{1,0,0},{.55,-.15,.25}};
            struct dvbridge_gl_plane planes[3]={0};
            GLuint textures[3];
            glGenTextures(count,textures);
            glPixelStorei(GL_UNPACK_ALIGNMENT,1);
            for (int c=0;c<count;++c) {
                int w=c ? 16 : 32, h=c ? 4 : 8, n=c && !planar ? 2 : 1;
                uint8_t bytes[256];
                uint16_t words[256];
                for (int y=0;y<h;++y) for (int x=0;x<w;++x) for (int j=0;j<n;++j) {
                    int component=c+j, i=(y*w+x)*n+j;
                    double v=samples[x/(w/4)][component];
                    int code=component ? 128+lround(v*(full ? 255 : 224)) :
                        (full ? 0 : 16)+lround(v*(full ? 255 : 219));
                    bytes[i]=code;
                    int code10=!full ? 4*code : component ? 512+lround((code-128)*1023./255.) :
                                                       lround(code*1023./255.);
                    words[i]=(uint16_t)(code10*64);
                }
                glBindTexture(GL_TEXTURE_2D,textures[c]);
                glTexImage2D(GL_TEXTURE_2D,0,ten ? (n==2 ? GL_RG16_EXT : GL_R16_EXT) :
                    (n==2 ? GL_RG8 : GL_R8),w,h,0,n==2 ? GL_RG : GL_RED,
                    ten ? GL_UNSIGNED_SHORT : GL_UNSIGNED_BYTE,ten ? (void*)words : bytes);
                glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
                planes[c]=(struct dvbridge_gl_plane){textures[c],w,h};
            }
            struct dvbridge_gl_frame imported={0};
            assert(dvbridge_gl_frame_import(&imported,gpu,layouts[layout],32,8,planes));
            imported.frame.repr.sys=matrices[gamut];
            imported.frame.repr.levels=full ? PL_COLOR_LEVELS_FULL : PL_COLOR_LEVELS_LIMITED;
            imported.frame.color.primaries=primaries[gamut];
            imported.frame.color.transfer=PL_COLOR_TRC_BT_1886;
            struct pl_frame out;
            assert(dvbridge_prepare_sdr_expansion(renderer,&id,&imported.frame,0,false,&out,NULL)==CB1_AI_READY);
            uint16_t pixels[32*8*4];
            read_pq(gpu,out.planes[0].texture,32,8,pixels);
            for (int n=0;n<4;++n) {
                const uint16_t *rgb=pixels+4*(32*3+8*n+4);
                for (int c=0;c<3;++c) {
                    if (!layout && !full) limited[n][c]=rgb[c];
                    const int tolerance=full ? 450 : 40;
                    if (abs((int)rgb[c]-limited[n][c])>=tolerance)
                        fprintf(stderr,"gamut=%u layout=%u full=%u patch=%d channel=%d got=%u reference=%u\n",
                                gamut,layout,full,n,c,rgb[c],limited[n][c]);
                    assert(abs((int)rgb[c]-limited[n][c])<tolerance);
                    if (!n) assert(!rgb[c]);
                }
                if (n==3) assert(rgb[0]>rgb[1] && rgb[0]>rgb[2]);
            }
            if (gamut==1 && !layout && !full)
                compare_hdr10_paths(gpu,renderer,&imported.frame);
            dvbridge_gl_frame_release(&imported);
            glDeleteTextures(count,textures);
        }
    }
}


struct measured_l1 {
    unsigned raw_min, raw_max, raw_avg, min, max, avg, refresh;
    uint16_t patch;
};
static struct measured_l1 temporal_picture(pl_gpu gpu, struct dvbridge_renderer *r,
    struct dvbridge_identity id, double pts, float surround, bool flash, bool commit)
{
    enum { W=20, H=4, TARGET_W=320, TARGET_H=64 };
    float data[W*H*4];
    for (unsigned i=0; i<W*H; ++i) {
        const float level = surround<0 ? 0.f : i == 0 ? 0.f : i == 1 ? .50f :
            (flash && i == W*H-1) ? 1.09f : surround;
        for (unsigned c=0; c<3; ++c) data[4*i+c]=level;
        data[4*i+3]=1;
    }
    pl_tex input=reference_texture(gpu,W,H,data);
    struct pl_frame source=reference_frame(input,W,H), pq;
    source.repr=pl_color_repr_rgb; source.repr.levels=PL_COLOR_LEVELS_FULL;
    source.color.primaries=PL_COLOR_PRIM_BT_709; source.color.transfer=PL_COLOR_TRC_GAMMA24;
    struct cb1_ai_result raw;
    enum cb1_ai_status status=dvbridge_prepare_sdr_expansion(r,&id,&source,pts,true,&pq,&raw);
    glFinish();
    if(status==CB1_AI_PENDING)
        status=dvbridge_prepare_sdr_expansion(r,&id,NULL,pts,true,&pq,&raw);
    assert(status==CB1_AI_READY);
    uint16_t pixels[W*H*4]; read_pq(gpu,pq.planes[0].texture,W,H,pixels);
    struct dvbridge_policy policy={.revision=id.revision,.mode=DVBRIDGE_MODE_STANDARD};
    struct dvbridge_geometry geometry={W,H,0,0,TARGET_W,TARGET_H,TARGET_W,TARGET_H};
    assert(dvbridge_render_hdr10_ai_rgb(r,&policy,&raw,&pq,&geometry));
    const struct dvbridge_dv_policy_output *out=dvbridge_render_dv_policy_output(r);
    assert(out && out->candidate);
    const AVDOVIDmData *l1=av_dovi_find_level(out->output_metadata,1);
    unsigned count;
    const uint32_t *packet=dvbridge_packets(out->candidate,&count);
    assert(l1 && packet && count && out->value.l1[0]==l1->l1.min_pq &&
           out->value.l1[1]==l1->l1.max_pq && out->value.l1[2]==l1->l1.avg_pq);
    struct measured_l1 result={raw.raw.l1_min,raw.raw.l1_max,raw.raw.l1_avg,
        l1->l1.min_pq,l1->l1.max_pq,l1->l1.avg_pq,packet[6],pixels[4]};
    assert(result.min<=result.avg && result.avg<=result.max);
    if (commit) {
        pl_tex screen=pl_tex_create(gpu,pl_tex_params(.w=TARGET_W,.h=TARGET_H,
            .format=pl_find_named_fmt(gpu,"rgba8"),.renderable=true));
        unsigned fbo;
        assert(screen && pl_opengl_unwrap(gpu,screen,NULL,NULL,&fbo));
        assert(dvbridge_render_dv_policy_resolve(r,screen,fbo,false));
        out=dvbridge_render_dv_policy_output(r);
        assert(out && dvbridge_render_dv_policy_commit(r,&id,screen,out->resolve_serial));
        glFinish();
        while(dvbridge_render_dv_policy_poll(r)==DVBRIDGE_DV_PENDING) {}
        pl_tex_destroy(gpu,&screen);
    } else {
        dvbridge_render_dv_policy_cancel(r);glFinish();
        while(dvbridge_render_dv_policy_poll(r)==DVBRIDGE_DV_PENDING) {}
    }
    pl_tex_destroy(gpu,&input);
    return result;
}

static void test_temporal_metadata(pl_gpu gpu,struct dvbridge_renderer *r)
{
    dvbridge_renderer_reset(r);
    dvbridge_renderer_set_sdr_source_epoch(r,11);
    const double dt=1./24;
    struct dvbridge_identity id={101,1,101};
    const struct measured_l1 base=temporal_picture(gpu,r,id,0,.5f,false,true);
    id.picture++;id.revision++;
    const struct measured_l1 bright=temporal_picture(gpu,r,id,dt,.95f,true,true);
    /* A fixed mid-tone patch remains identical despite changing surroundings.
     * Its display metadata must remain fixed despite the raw frame mean. */
    assert(base.patch==bright.patch && bright.raw_avg>base.raw_avg+200);
    printf("SDR temporal raw avg %u -> %u, emitted %u -> %u; raw peak %u -> %u\n",
           base.raw_avg,bright.raw_avg,base.avg,bright.avg,base.raw_max,bright.raw_max);
    fflush(stdout);
    assert(bright.min==base.min && bright.max==base.max && bright.avg==base.avg);
    assert(bright.max>=bright.raw_max); /* do not underreport a real peak */
    assert(base.avg==lround(encode_pq(100)*4095) &&
           base.max==ceil(encode_pq(600)*4095) && !base.min);
    assert(base.refresh==1 && bright.refresh==0); /* new render revision is not a scene cut */
    /* Reprepare the same decoded picture on a geometry-only revision. */
    id.revision++;
    struct measured_l1 repeat=temporal_picture(gpu,r,id,dt,.95f,true,true);
    assert(repeat.min==bright.min && repeat.max==bright.max && repeat.avg==bright.avg && repeat.refresh==0);
    id.picture++;id.revision++;
    const struct measured_l1 after=temporal_picture(gpu,r,id,2*dt,.5f,false,true);
    assert(after.patch==base.patch && after.raw_max==base.raw_max);
    assert(after.min==base.min && after.max==base.max && after.avg==base.avg);
    /* A cancelled candidate cannot influence the following delivered frame. */
    id.picture++;id.revision++;
    temporal_picture(gpu,r,id,3*dt,.95f,true,false);
    id.picture++;id.revision++;
    const struct measured_l1 recovered=temporal_picture(gpu,r,id,4*dt,.5f,false,true);
    assert(recovered.avg==base.avg && recovered.max==base.max);
    /* Preserve L5/overlay visibility edges; only a no-op revision is ignored. */
    dvbridge_renderer_set_overlay_visible(r,true);
    id.picture++;id.revision++;
    assert(temporal_picture(gpu,r,id,5*dt,.5f,false,true).refresh==1);
    dvbridge_renderer_set_overlay_visible(r,false);
    id.picture++;id.revision++;
    assert(temporal_picture(gpu,r,id,6*dt,.5f,false,true).refresh==1);
    id.picture++;id.revision++;
    const struct measured_l1 dark=temporal_picture(gpu,r,id,7*dt,-1.f,false,true);
    assert(!dark.raw_max && !dark.patch && dark.min==base.min && dark.max==base.max && dark.avg==base.avg);
    id.picture++;id.revision++;
    const struct measured_l1 from_black=temporal_picture(gpu,r,id,8*dt,.5f,false,true);
    assert(from_black.avg==base.avg && from_black.max==base.max);
    /* A short forward seek changes the decoder epoch even at nearly equal PTS. */
    dvbridge_renderer_set_sdr_source_epoch(r,12);
    id.picture++;id.revision++;
    const struct measured_l1 short_seek=temporal_picture(gpu,r,id,9*dt,.95f,true,true);
    assert(short_seek.avg==base.avg && short_seek.max==base.max && short_seek.refresh==1);
    /* A genuine source-time jump must discard all prior description history. */
    id.picture++;id.revision++;
    const struct measured_l1 seek=temporal_picture(gpu,r,id,10,.2f,false,true);
    assert(seek.min==base.min && seek.max==base.max && seek.avg==base.avg && seek.refresh==1);
    dvbridge_renderer_reset(r);
    id.picture++;id.revision++;
    const struct measured_l1 reset=temporal_picture(gpu,r,id,10+dt,.95f,true,true);
    assert(reset.avg==base.avg && reset.max==base.max && reset.refresh==1);
    puts("SDR fixed guidance: stable patch, committed history, repeat, seek and reset passed");
}


/* Guidance stays fixed across sustained changes, cadence and black frames. */
static unsigned temporal_cadence(unsigned fps)
{
    struct cb1_sdr_l1_history committed={0},pending;
    struct cb1_ai_result raw={.id={7,1,7},.raw={.l1_min=30,.l1_max=1799,.l1_avg=1000,
        .l3_min=2048,.l3_max=2048,.l3_avg=2048},.source_flags=CB1_SOURCE_SDR_EXPANDED};
    struct cb1_ai_result signal;
    cb1_sdr_l1_stabilize(&committed,&raw,1920,1080,600,&pending,&signal);
    const unsigned avg=signal.raw.l1_avg, max=signal.raw.l1_max;
    assert(signal.source_flags&CB1_SOURCE_SCENE_REFRESH && !signal.raw.l1_min);
    committed=pending;
    for (unsigned step=1;step<=3*fps;++step) {
        raw.id.picture++;raw.id.revision++;raw.pts=step/(double)fps;
        raw.raw.l1_min=0;raw.raw.l1_max=step%7 ? 2851 : 0;
        raw.raw.l1_avg=step%7 ? 2400 : 0;
        cb1_sdr_l1_stabilize(&committed,&raw,1920,1080,600,&pending,&signal);
        assert(!(signal.source_flags&CB1_SOURCE_SCENE_REFRESH));
        assert(!signal.raw.l1_min && signal.raw.l1_avg==avg && signal.raw.l1_max==max);
        assert(signal.raw.l1_max>=raw.raw.l1_max);
        committed=pending;
    }
    // A changed target while paused invalidates the previous fixed envelope.
    raw.id.revision++;
    cb1_sdr_l1_stabilize(&committed,&raw,1920,1080,200,&pending,&signal);
    const unsigned lower_max=signal.raw.l1_max;
    assert(lower_max<max && lower_max>avg && signal.raw.l1_avg==avg &&
           (signal.source_flags&CB1_SOURCE_SCENE_REFRESH));
    committed=pending;
    raw.pts-=2.;
    cb1_sdr_l1_stabilize(&committed,&raw,1920,1080,200,&pending,&signal);
    assert(signal.raw.l1_max==lower_max && (signal.source_flags&CB1_SOURCE_SCENE_REFRESH));
    return avg;
}

int main(void)
{
    struct reference_gpu gpu = reference_gpu_create();
    struct dvbridge_retirement_owner *owner = dvbridge_retirement_owner_create(gpu.gl->gpu);
    struct dvbridge_renderer *renderer = dvbridge_renderer_create_with_owner(owner);
    assert(renderer);
    assert(dvbridge_renderer_supports_sdr_expansion(renderer,false) &&
           dvbridge_renderer_supports_sdr_expansion(renderer,true) &&
           !dvbridge_renderer_supports_sdr_expansion(NULL,false));
    const int w = 20, h = 4;
    float data[20 * 4 * 4];
    for (int i = 0; i < w * h; ++i) {
        float level = (i % w) / (float)(w - 1);
        for (int c = 0; c < 3; ++c)
            data[4*i+c] = i / w == h - 1 && c ? 0 : level;
        if (i / w == 1 && i % w < 2)
            for (int c = 0; c < 3; ++c) data[4*i+c] = i % w ? 1.09f : .90f;
        data[4*i+3] = 1;
    }
    pl_tex input = reference_texture(gpu.gl->gpu, w, h, data);
    struct pl_frame source = reference_frame(input, w, h), output = {0};
    source.repr = pl_color_repr_rgb;
    source.repr.levels = PL_COLOR_LEVELS_FULL;
    source.color.primaries = PL_COLOR_PRIM_BT_709;
    source.color.transfer = PL_COLOR_TRC_GAMMA24;
    struct dvbridge_identity id = {3, 7, 2};
    float mids[2];
    for (unsigned dv = 0; dv < 2; ++dv) {
        const unsigned peak = dv ? 600 : 1000;
        ++id.revision;
        struct cb1_ai_result description = {0};
        enum cb1_ai_status status = dvbridge_prepare_sdr_expansion(renderer, &id, &source,
            0, dv, &output, &description);
        glFinish();
        if (status == CB1_AI_PENDING)
            status = dvbridge_prepare_sdr_expansion(renderer, &id, NULL, 0, dv, &output, &description);
        assert(status == CB1_AI_READY && output.num_planes == 1);
        assert(output.color.primaries == PL_COLOR_PRIM_BT_2020 && output.color.transfer == PL_COLOR_TRC_PQ);
        assert(output.color.hdr.max_luma == peak && output.planes[0].texture->params.w == w);
        float pixels[20 * 4 * 4];
        uint16_t wire[20 * 4 * 4];
        read_pq(gpu.gl->gpu,output.planes[0].texture,w,h,wire);
        for (int i=0;i<4*w*h;++i) pixels[i]=wire[i]/65535.f;
        assert(pixels[0] == 0 && pixels[1] == 0 && pixels[2] == 0);
        for (int x = 1; x < w; ++x) {
            assert(pixels[4*x] > pixels[4*(x-1)]);
            assert(fabs(pixels[4*x]-pixels[4*x+1]) < .0003);
        }
        assert(fabs(pixels[4*w] - encode_pq(203)) < .0005);
        assert(fabs(pixels[4*(w+1)] - encode_pq(peak)) < .0005);
        mids[dv] = pixels[4*(w/2)];
        assert(pixels[4*(w-1)] > encode_pq(203) && pixels[4*(w-1)] <= encode_pq(peak)+.001);
        const float *red = pixels + 4*(w*h-1);
        assert(red[0] > red[1] && red[1] > red[2] && red[2] > 0);
        if (!dv) {
            struct dvbridge_policy policy={.revision=id.revision,.mode=DVBRIDGE_MODE_HDR10_BASIC};
            struct dvbridge_geometry g={w,h,0,0,w,h,w,h};
            assert(dvbridge_render_expanded_hdr10(renderer,&policy,&id,g));
            pl_tex screen=reference_texture(gpu.gl->gpu,w,h,NULL);
            assert(dvbridge_render_hdr10_policy_resolve(renderer,screen,false,false,10));
            float presented[20*4*4];
            reference_read(gpu.gl->gpu,screen,0,0,w,h,presented);
            for (int i=0;i<w*h;++i) for (int c=0;c<3;++c)
                assert(fabs(presented[4*i+c] - pixels[4*i+c]) <= 2./1023.);
            assert(dvbridge_render_policy_commit(renderer,&id,screen));
            struct dvbridge_hdr10_policy_output signal;
            assert(dvbridge_render_policy_committed(renderer,&signal));
            assert(signal.hdr10.max_luminance==1000 && !signal.hdr10.max_cll && !signal.hdr10.max_fall);
            pl_tex_destroy(gpu.gl->gpu,&screen);
        } else {
            assert(description.id.stream==id.stream && description.id.picture==id.picture &&
                   description.id.revision==id.revision && !description.model);
            double sum=0, maximum=0;
            for (int i=0;i<w*h;i++) {
                double q=fmax(pixels[4*i],fmax(pixels[4*i+1],pixels[4*i+2]));
                sum+=q; maximum=fmax(maximum,q);
            }
            assert(description.raw.l1_min==0 && abs((int)description.raw.l1_max-lround(maximum*4095))<=1);
            assert(abs((int)description.raw.l1_avg-lround(sum/(w*h)*4095))<=1);
            assert(description.raw.l3_min==2048 && description.raw.l3_avg==2048 && description.raw.l3_max==2048);
            struct dvbridge_policy policy={.revision=id.revision,.mode=DVBRIDGE_MODE_STANDARD};
            struct dvbridge_geometry g={w,h,0,0,w,h,w,h};
            struct cb1_ai_result mismatched=description;
            ++mismatched.id.picture;
            assert(!dvbridge_render_hdr10_ai_rgb(renderer,&policy,&mismatched,&output,&g));
            assert(dvbridge_render_hdr10_ai_rgb(renderer,&policy,&description,&output,&g));
            const struct dvbridge_dv_policy_output *prepared=dvbridge_render_dv_policy_output(renderer);
            assert(prepared && prepared->bytes && prepared->value.identity.picture==id.picture);
            const AVDOVIMetadata *m=prepared->output_metadata;
            assert(av_dovi_find_level(m,1)->l1.max_pq>=description.raw.l1_max &&
                   av_dovi_find_level(m,3)->l3.max_pq_offset==2048 &&
                   !av_dovi_find_level(m,2) && !av_dovi_find_level(m,8));
            dvbridge_render_dv_policy_cancel(renderer);
            glFinish();
            while(dvbridge_render_dv_policy_poll(renderer)==DVBRIDGE_DV_PENDING) {}
        }
    }
    assert(fabs(mids[0]-mids[1]) < .0005);
    const enum pl_cb1_base_mode presets[] = {PL_CB1_BASE_BT2408, PL_CB1_BASE_BT2446A_INVERSE};
    for (unsigned p=0; p<2; ++p) {
        const float peak = p ? 1000 : 203;
        for (unsigned dv=0; dv<2; ++dv) {
            ++id.picture;
            struct dvbridge_curve_config profile={.revision=id.revision,.output_hdr10=true,
                .target_nits=peak,.sdr_white_nits=peak,.conversion_preset=true,
                .hdr_mapping={.mode=presets[p],.target_peak=peak}};
            struct cb1_ai_result description={0};
            enum cb1_ai_status status=dvbridge_prepare_sdr_expansion_curve(renderer,&id,&source,
                id.picture,dv,&output,&description,&profile);
            glFinish();
            if (status==CB1_AI_PENDING)
                status=dvbridge_prepare_sdr_expansion_curve(renderer,&id,NULL,id.picture,
                    dv,&output,&description,&profile);
            assert(status==CB1_AI_READY && output.color.hdr.max_luma==peak);
            uint16_t wire[20*4*4];
            read_pq(gpu.gl->gpu,output.planes[0].texture,w,h,wire);
            assert(wire[0]==0);
            for (int x=1; x<w; ++x) {
                const float source_nits=100*powf(x/(float)(w-1),2.4f);
                const float expected=pl_cb1_standard_mapping_sample(presets[p],source_nits);
                assert(fabs(wire[4*x]/65535.f-encode_pq(expected))<.0007);
                assert(wire[4*x]>=wire[4*(x-1)]);
            }
            if (dv)
                assert(description.raw.l1_max+1>=lround(wire[4*(w-1)]/65535.f*4095));
        }
    }
    ++id.picture;
    float black[20*4*4]={0};
    pl_tex black_input=reference_texture(gpu.gl->gpu,w,h,black);
    source.planes[0].texture=black_input;
    struct cb1_ai_result dark;
    enum cb1_ai_status status=dvbridge_prepare_sdr_expansion(renderer,&id,&source,-0.5,true,&output,&dark);
    glFinish();
    if (status==CB1_AI_PENDING)
        status=dvbridge_prepare_sdr_expansion(renderer,&id,NULL,-0.5,true,&output,&dark);
    assert(status==CB1_AI_READY && !dark.raw.l1_min && !dark.raw.l1_max && !dark.raw.l1_avg);
    struct dvbridge_policy standard={.revision=id.revision,.mode=DVBRIDGE_MODE_STANDARD};
    struct dvbridge_geometry geometry={w,h,0,0,w,h,w,h};
    assert(dvbridge_render_hdr10_ai_rgb(renderer,&standard,&dark,&output,&geometry));
    const struct dvbridge_dv_policy_output *packet=dvbridge_render_dv_policy_output(renderer);
    assert(packet && av_dovi_find_level(packet->output_metadata,1)->l1.max_pq>0);
    dvbridge_render_dv_policy_cancel(renderer);
    glFinish();
    while(dvbridge_render_dv_policy_poll(renderer)==DVBRIDGE_DV_PENDING) {}
    if (pl_opengl_has_ext(gpu.gl,"GL_KHR_shader_subgroup")) {
        GLint stages=0,features=0;
        glGetIntegerv(0x9533,&stages);
        glGetIntegerv(0x9534,&features);
        if ((stages & GL_FRAGMENT_SHADER_BIT) && (features & 0x81)==0x81) {
            struct dvbridge_geometry fill={w,h,0,0,320,64,320,64};
            pl_tex screen=pl_tex_create(gpu.gl->gpu,pl_tex_params(.w=320,.h=64,
                .format=pl_find_named_fmt(gpu.gl->gpu,"rgba8"),.renderable=true));
            unsigned fbo;
            assert(screen && pl_opengl_unwrap(gpu.gl->gpu,screen,NULL,NULL,&fbo));
            assert(dvbridge_render_hdr10_ai_packed_overlay(renderer,&standard,&dark,
                &output,&fill,screen,fbo,false,NULL));
            assert(dvbridge_render_dv_policy_resolve(renderer,screen,fbo,false));
            packet=dvbridge_render_dv_policy_output(renderer);
            assert(packet && dvbridge_render_dv_policy_commit(renderer,&id,screen,packet->resolve_serial));
            dvbridge_render_dv_policy_cancel(renderer);
            glFinish();
            while (dvbridge_render_dv_policy_poll(renderer)==DVBRIDGE_DV_PENDING) {}
            pl_tex_destroy(gpu.gl->gpu,&screen);
            puts("Packed DV frame committed");
        }
    }
    pl_tex_destroy(gpu.gl->gpu,&black_input);
    ++id.picture;
    source.planes[0].texture=input;
    source.color.transfer=PL_COLOR_TRC_PQ;
    assert(dvbridge_prepare_sdr_expansion(renderer,&id,&source,1,true,&output,
                                         &(struct cb1_ai_result){0}) == CB1_AI_INCOMPATIBLE);
    source.color.transfer=PL_COLOR_TRC_GAMMA24;
    compare_hdr10_paths(gpu.gl->gpu,renderer,&source);
    test_decoded_planes(gpu.gl->gpu,renderer);
    test_temporal_metadata(gpu.gl->gpu,renderer);
    assert(abs((int)temporal_cadence(24)-(int)temporal_cadence(60))<=1);
    pl_tex_destroy(gpu.gl->gpu,&input);
    dvbridge_renderer_destroy(renderer);
    assert(dvbridge_retirement_owner_destroy(&owner));
    reference_gpu_destroy(&gpu);
    return 0;
}
