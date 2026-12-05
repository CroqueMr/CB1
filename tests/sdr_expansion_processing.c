/* SPDX-License-Identifier: MIT */
#include "reference_test.h"
#include "cb1_sdr_expansion.h"
#include <libplacebo/cb1_processing.h>

static void read_wire(pl_gpu gpu, pl_tex image, int w, int h, uint16_t *wire)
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

static struct dvbridge_curve_config profile(uint64_t revision, float peak)
{
    return (struct dvbridge_curve_config) {.revision=revision,.output_hdr10=true,
        .target_nits=peak,.sdr_white_nits=203,.gamut=DVBRIDGE_GAMUT_BT2020,
        .profile_id=12,.profile_revision=revision,
        .processing={.profile_id=12,.profile_revision=revision}};
}

static void ready(struct cb1_sdr_expansion **ctx, pl_gpu gpu, pl_renderer renderer,
    const struct dvbridge_identity *id, const struct pl_frame *source, bool dv,
    struct pl_frame *output, struct cb1_ai_result *description,
    const struct dvbridge_curve_config *p)
{
    enum cb1_ai_status status=cb1_sdr_expansion_prepare_curve(ctx,gpu,renderer,id,
        source,0,dv,output,description,p);
    glFinish();
    if (status==CB1_AI_PENDING)
        status=cb1_sdr_expansion_prepare_curve(ctx,gpu,renderer,id,NULL,0,dv,
            output,description,p);
    assert(status==CB1_AI_READY && output->num_planes==1);
}

static void measured(struct cb1_sdr_expansion *ctx,const struct cb1_ai_result *d,
    const struct pl_frame *out,const uint16_t *wire,unsigned pixels)
{
    unsigned lo=65535,hi=0; uint64_t sum=0;
    for (unsigned i=0;i<pixels;++i) {
        unsigned q=wire[4*i];
        if (wire[4*i+1]>q) q=wire[4*i+1];
        if (wire[4*i+2]>q) q=wire[4*i+2];
        lo=q<lo?q:lo; hi=q>hi?q:hi; sum+=q;
    }
    assert(abs((int)d->raw.l1_min-lround((double)lo/65535*4095))<=1);
    assert(abs((int)d->raw.l1_max-lround((double)hi/65535*4095))<=1);
    assert(abs((int)d->raw.l1_avg-lround((double)sum/pixels/65535*4095))<=1);
    assert(d->raw.l3_min==2048 && d->raw.l3_avg==2048 && d->raw.l3_max==2048);
    assert(cb1_sdr_expansion_matches_dv(ctx,d,out));
}

int main(void)
{
    struct reference_gpu ref=reference_gpu_create();
    pl_gpu gpu=ref.gl->gpu;
    pl_renderer renderer=pl_renderer_create(ref.log,gpu);
    assert(renderer);
    const int w=257,h=2;
    float rgb[w*h*4];
    for (int i=0;i<w*h;++i) {
        const float u = (i%w)/(float)(w-1);
        // Keep 109% super-white for the float-pattern recipe test below.
        float v=i/w==0 ? 1.09f*u : u;
        for (int c=0;c<3;++c) rgb[4*i+c]=i/w==0?v:(c==0?v:v*.5f);
        rgb[4*i+3]=1;
    }
    pl_tex tex=reference_texture(gpu,w,h,rgb);
    struct pl_frame source=reference_frame(tex,w,h);
    source.repr=pl_color_repr_rgb;
    source.repr.levels=PL_COLOR_LEVELS_FULL;
    source.color.primaries=PL_COLOR_PRIM_BT_709;
    source.color.transfer=PL_COLOR_TRC_GAMMA24;
    struct cb1_sdr_expansion *ctx=NULL;
    struct dvbridge_identity id={7,3,10};
    for (unsigned dv=0;dv<2;++dv) {
        const float peak=dv?600:1000;
        struct pl_frame out={0}; struct cb1_ai_result desc={0};
        uint16_t raw[w*h*4], neutral[w*h*4], changed[w*h*4], reset[w*h*4];
        ++id.revision;
        ready(&ctx,gpu,renderer,&id,&source,dv,&out,&desc,NULL);
        read_wire(gpu,out.planes[0].texture,w,h,raw);
        ++id.revision;
        struct dvbridge_curve_config p=profile(id.revision,peak);
        p.processing.mask=PL_CB1_TWEAK_BIT(PL_CB1_TWEAK_PIVOT);
        p.processing.values[PL_CB1_TWEAK_PIVOT]=.4;
        ready(&ctx,gpu,renderer,&id,&source,dv,&out,&desc,&p);
        read_wire(gpu,out.planes[0].texture,w,h,neutral);
        assert(!memcmp(raw,neutral,sizeof(raw)));
        // Opting in with Auto is indistinguishable from raw.
        ++id.revision;
        p=profile(id.revision,peak);
        p.conversion_preset=true;
        ready(&ctx,gpu,renderer,&id,&source,dv,&out,&desc,&p);
        read_wire(gpu,out.planes[0].texture,w,h,neutral);
        assert(!memcmp(raw,neutral,sizeof(raw)));
        // Low targets retain a monotone ramp. Check the same samples that
        // Studio plots against the actual encoded picture.
        for (unsigned custom=0;custom<3;++custom) {
            const float target=(float[]){100,350,2300}[custom];
            ++id.revision;
            p=profile(id.revision,target);
            p.conversion_preset=true;
            ready(&ctx,gpu,renderer,&id,&source,dv,&out,&desc,&p);
            assert(out.color.hdr.max_luma==target);
            read_wire(gpu,out.planes[0].texture,w,h,changed);
            for (int i=0;i<w;++i) {
                const float source_nits=100*powf(1.09f*i/(w-1),2.4f);
                const float output=dvbridge_sample_sdr_expansion(source_nits,target);
                const float pq=pl_hdr_rescale(PL_HDR_NITS,PL_HDR_PQ,output);
                assert(output<=target && fabsf(changed[4*i]/65535.f-pq)<.0006f);
                if (i) assert(changed[4*i]>=changed[4*(i-1)]);
            }
            if (dv) measured(ctx,&desc,&out,changed,w*h);
        }
        ++id.revision;
        p=profile(id.revision,peak);
        p.processing.quick=(struct pl_cb1_quick_tone){.white_nits=203,.peak_nits=peak,
            .shadow_end_nits=203,.shadow_strength=.7,.highlight_start_nits=203,
            .highlight_strength=.5,.domain_nits=peak};
        ready(&ctx,gpu,renderer,&id,&source,dv,&out,&desc,&p);
        read_wire(gpu,out.planes[0].texture,w,h,changed);
        assert(memcmp(changed,raw,sizeof raw));
        if(dv) measured(ctx,&desc,&out,changed,w*h);
        ++id.revision;
        p=profile(id.revision,peak);
        p.processing.mask=PL_CB1_TWEAK_BIT(PL_CB1_TWEAK_RED_GAIN);
        p.processing.values[PL_CB1_TWEAK_RED_GAIN]=.5f;
        ready(&ctx,gpu,renderer,&id,&source,dv,&out,&desc,&p);
        read_wire(gpu,out.planes[0].texture,w,h,changed);
        assert(changed[4*(w/2)]<changed[4*(w/2)+1]);
        assert(abs((int)changed[4*(w/2)+1]-raw[4*(w/2)+1])<=2);
        assert(memcmp(changed,raw,sizeof(raw)));
        if (dv) measured(ctx,&desc,&out,changed,w*h);
        else {
            pl_fmt fmt=pl_find_fmt(gpu,PL_FMT_UNORM,4,16,16,PL_FMT_CAP_RENDERABLE|PL_FMT_CAP_SAMPLEABLE);
            pl_tex direct=pl_tex_create(gpu,pl_tex_params(.w=w,.h=h,.format=fmt,
                .renderable=true,.sampleable=true));
            struct pl_frame film;
            assert(direct && cb1_sdr_expansion_hdr10_into_curve(&ctx,gpu,renderer,&source,direct,&film,&p));
            read_wire(gpu,direct,w,h,reset);
            assert(!memcmp(changed,reset,sizeof(changed)));
            pl_tex_destroy(gpu,&direct);
        }
        ++id.revision;
        p=profile(id.revision,peak);
        p.num_points=3;
        p.points[0]=(struct dvbridge_curve_point){0,0};
        p.points[1]=(struct dvbridge_curve_point){50,peak/4};
        p.points[2]=(struct dvbridge_curve_point){100,peak/2};
        ready(&ctx,gpu,renderer,&id,&source,dv,&out,&desc,&p);
        read_wire(gpu,out.planes[0].texture,w,h,changed);
        const float pq=pl_hdr_rescale(PL_HDR_NITS,PL_HDR_PQ,peak/2);
        assert(fabsf(changed[4*(w-1)]/65535.0f-pq)<.0003f);
        if (dv) measured(ctx,&desc,&out,changed,w*h);
        // Authored curve + imported LUT, including a lifted encoded black.
        ++id.revision;
        p.revision=p.profile_revision=p.processing.profile_revision=id.revision;
        float lut[]={.05f,.05f,.05f, .25f,.30f,.35f, .8f,.8f,.8f};
        p.processing.lut_count=3;
        p.processing.lut=lut;
        for (unsigned c=0;c<3;c++) p.processing.lut_max[c]=1;
        ready(&ctx,gpu,renderer,&id,&source,dv,&out,&desc,&p);
        read_wire(gpu,out.planes[0].texture,w,h,changed);
        const float black=pl_hdr_rescale(PL_HDR_NITS,PL_HDR_PQ,.05f*peak);
        assert(fabsf(changed[0]/65535.0f-black)<.0003f);
        if (dv) measured(ctx,&desc,&out,changed,w*h);
        // A stale caller cannot alias the same frame's analysis.
        ++p.processing.profile_revision;
        assert(cb1_sdr_expansion_prepare_curve(&ctx,gpu,renderer,&id,NULL,
            0,dv,&out,&desc,&p)==CB1_AI_INVALID);
        // A failed import must not permanently disable the active hook.
        ++id.revision;
        p.revision=p.profile_revision=p.processing.profile_revision=id.revision;
        lut[0]=NAN;
        assert(cb1_sdr_expansion_prepare_curve(&ctx,gpu,renderer,&id,&source,
            0,dv,&out,&desc,&p)==CB1_AI_INCOMPATIBLE);
        ++id.revision;
        p.revision=p.profile_revision=p.processing.profile_revision=id.revision;
        lut[0]=.05f;
        ready(&ctx,gpu,renderer,&id,&source,dv,&out,&desc,&p);
        read_wire(gpu,out.planes[0].texture,w,h,reset);
        assert(!memcmp(changed,reset,sizeof(changed)));
        if (dv) measured(ctx,&desc,&out,reset,w*h);
        // Invalid input-side mapping cannot be silently ignored.
        ++id.revision;
        p=profile(id.revision,peak);
        p.processing.mask=PL_CB1_TWEAK_BIT(PL_CB1_TWEAK_MAPPING);
        p.processing.values[PL_CB1_TWEAK_MAPPING]=1;
        assert(cb1_sdr_expansion_prepare_curve(&ctx,gpu,renderer,&id,&source,
            0,dv,&out,&desc,&p)==CB1_AI_INCOMPATIBLE);
        ++id.revision;
        ready(&ctx,gpu,renderer,&id,&source,dv,&out,&desc,NULL);
        read_wire(gpu,out.planes[0].texture,w,h,reset);
        assert(!memcmp(raw,reset,sizeof(raw)));
    }
    cb1_sdr_expansion_destroy(&ctx);
    pl_tex_destroy(gpu,&tex);
    pl_renderer_destroy(&renderer);
    reference_gpu_destroy(&ref);
    puts("SDR expansion profile: raw/neutral identity, same-wire HDR10, measured DV, curve knots, rejection and OFF");
    return 0;
}
