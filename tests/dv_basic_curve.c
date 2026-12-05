/* SPDX-License-Identifier: MIT */
#include "reference_test.h"
#include "hdr10_expert_fixture.h"

int main(void)
{
    struct reference_gpu gl=reference_gpu_create();
    pl_gpu gpu=gl.gl->gpu;
    struct dvbridge_renderer *r=dvbridge_renderer_create(gpu);
    assert(r);
    float samples[8*8*4];
    for (unsigned i=0;i<64;i++) {
        const float value=.12f*(i%8);
        samples[4*i]=samples[4*i+1]=samples[4*i+2]=value;
        samples[4*i+3]=1;
    }
    pl_tex input=reference_texture(gpu,8,8,samples), output=reference_texture(gpu,8,8,NULL);
    struct pl_frame frame=reference_frame(input,8,8);
    size_t bytes;
    AVDOVIMetadata *meta=expert_fixture(&bytes,false);
    *av_dovi_get_ext(meta,1)=(AVDOVIDmData){.level=6,.l6={.max_luminance=1000}};
    struct dvbridge_hdr10_session session;
    assert(dvbridge_hdr10_session_init(&session,meta,bytes));
    const struct dvbridge_hdr10_session saved=session;
    const struct dvbridge_geometry geometry={8,8,0,0,8,8,8,8};
    struct dvbridge_curve_config c={.revision=1,.source_hdr=true,.output_hdr10=true,
        .target_nits=1000,.sdr_white_nits=203,.num_points=3,.points={{0,0},{200,60},{10000,1000}}};
    float a[32],b[32],via_rgb[32],again[32];
    assert(dvbridge_render_hdr10_direct(r,&session,&frame,meta,bytes,0,0,geometry,output,false,false,16));
    reference_read(gpu,output,0,0,8,1,a);
    assert(dvbridge_render_commit(r));
    assert(dvbridge_render_hdr10_direct_curve(r,&session,&frame,meta,bytes,0,0,geometry,output,false,false,16,&c));
    reference_read(gpu,output,0,0,8,1,b);
    assert(dvbridge_render_commit(r));
    assert(memcmp(a,b,sizeof(a)));
    const float cap=pl_hdr_rescale(PL_HDR_NITS,PL_HDR_PQ,session.target.hdr.max_luma);
    assert(session.target.hdr.max_luma==1000);
    for (unsigned i=0;i<32;i++) {
        if(i%4!=3 && !(isfinite(b[i]) && b[i]>=0 && b[i]<=cap+2.0f/65535))
            fprintf(stderr,"channel %u A=%f B=%f cap=%f\n",i,a[i],b[i],cap);
        assert(i%4==3 || (isfinite(b[i]) && b[i]>=0 && b[i]<=cap+2.0f/65535));
    }
    assert(dvbridge_render_hdr10_rgb_curve(r,&session,&frame,meta,bytes,0,0,geometry,&c));
    assert(dvbridge_render_hdr10(r,output,false,false,16));
    reference_read(gpu,output,0,0,8,1,via_rgb);
    assert(dvbridge_render_commit(r));
    for(unsigned i=0;i<32;i++)
        assert(i%4==3 || fabsf(b[i]-via_rgb[i])<.001f);

    c.target_nits=2000;
    assert(!dvbridge_render_hdr10_direct_curve(r,&session,&frame,meta,bytes,0,0,geometry,output,false,false,16,&c));
    c.target_nits=1000;
    assert(!dvbridge_render_hdr10_direct_curve(r,&session,&frame,meta,bytes,0,0,geometry,output,false,false,8,&c));
    assert(dvbridge_render_hdr10_direct_curve(r,&session,&frame,meta,bytes,0,0,geometry,output,false,false,16,NULL));
    reference_read(gpu,output,0,0,8,1,again);
    assert(!memcmp(a,again,sizeof(a)));
    assert(!memcmp(&session,&saved,sizeof(saved)));

    assert(dvbridge_render_commit(r));
    c.num_points=0;
    c.processing.mask=PL_CB1_TWEAK_BIT(PL_CB1_TWEAK_EXPOSURE);
    c.processing.values[PL_CB1_TWEAK_EXPOSURE]=1;
    c.processing.quick=(struct pl_cb1_quick_tone){.black_nits=0,.white_nits=203,
        .peak_nits=1000,.shadow_end_nits=203,.shadow_strength=.7f,.domain_nits=1000};
    assert(dvbridge_render_hdr10_direct_curve(r,&session,&frame,meta,bytes,0,0,geometry,output,false,false,16,&c));
    reference_read(gpu,output,0,0,8,1,b);
    assert(memcmp(a,b,sizeof a));
    assert(dvbridge_render_commit(r));
    assert(dvbridge_render_hdr10_rgb_curve(r,&session,&frame,meta,bytes,0,0,geometry,&c));
    assert(dvbridge_render_hdr10(r,output,false,false,16));
    reference_read(gpu,output,0,0,8,1,via_rgb);
    for(unsigned i=0;i<32;i++)
        assert(i%4==3 || fabsf(b[i]-via_rgb[i])<.001f);
    assert(!memcmp(&session,&saved,sizeof saved));

    dvbridge_renderer_destroy(r);
    pl_tex_destroy(gpu,&output);
    pl_tex_destroy(gpu,&input);
    reference_gpu_destroy(&gl);
    av_free(meta);
    puts("PASS Dolby Vision Basic HDR10 curve: A/B/A, fixed session, 8-bit refusal");
}
