/* SPDX-License-Identifier: MIT */
#include "reference_test.h"
#include "hdr10_expert_fixture.h"

#ifdef CB1_HAS_HDR10_AI
static void generated_peak(pl_gpu gpu)
{
    struct dvbridge_retirement_owner *owner=dvbridge_retirement_owner_create(gpu);
    assert(owner);
    struct dvbridge_renderer *r=dvbridge_renderer_create_with_owner(owner);
    assert(r);
    float pixels[16*16*4];
    const float pq=.5f;
    for(unsigned i=0;i<16*16;i++){
        pixels[4*i]=pixels[4*i+1]=pixels[4*i+2]=pq;
        pixels[4*i+3]=1;
    }
    pl_tex texture=reference_texture(gpu,16,16,pixels);
    struct pl_frame source=reference_frame(texture,16,16);
    source.repr=pl_color_repr_rgb;source.color=pl_color_space_hdr10;
    source.color.hdr.max_luma=1000;
    const struct dvbridge_geometry g={16,16,0,0,16,16,16,16};
    const struct dvbridge_policy standard={.mode=DVBRIDGE_MODE_STANDARD,.revision=1};
    struct cb1_ai_result prediction={.id={1,1,1},.pts=0,
        .raw={.l1_min=0,.l1_max=3000,.l1_avg=1000,.l3_min=2048,.l3_max=2048,.l3_avg=2048}};
    const struct dvbridge_identity id={1,1,1};
    for(unsigned mode=0;mode<3;mode++){
        prediction.source_flags=mode==1?CB1_SOURCE_HDR10PLUS:0;
        source.color.transfer=mode==2?PL_COLOR_TRC_HLG:PL_COLOR_TRC_PQ;
        dvbridge_renderer_begin_studio_peak(r,&id);
        pl_tex film=dvbridge_render_hdr10_ai_rgb(r,&standard,&prediction,&source,&g);
        assert(film);
        float sample[4],peak=-1;
        reference_read(gpu,film,8,8,1,1,sample);
        glFinish();
        assert(dvbridge_renderer_read_studio_peak(r,&id,&peak) && peak>0);
        // Actual normalized film, independent of the generated L1 maximum.
        float expected=pl_hdr_rescale(PL_HDR_PQ,PL_HDR_NITS,sample[0]);
        fprintf(stderr,"generated mode %u peak %.5f, actual %.5f\n",mode,peak,expected);
        assert(fabsf(peak-expected)<.5f);
        dvbridge_renderer_begin_studio_peak(r,NULL);
        dvbridge_render_dv_policy_cancel(r);
        for(unsigned tries=0;;tries++){
            assert(tries<10000);
            if(dvbridge_render_dv_policy_poll(r)==DVBRIDGE_DV_IDLE)break;
            glFinish();
        }
    }
    pl_tex_destroy(gpu,&texture);
    dvbridge_renderer_destroy(r);
    assert(dvbridge_retirement_owner_destroy(&owner));
}
#endif

int main(void)
{
    struct reference_gpu gl=reference_gpu_create();
    pl_gpu gpu=gl.gl->gpu;
    struct dvbridge_renderer *r=dvbridge_renderer_create(gpu);
    assert(r);
    float pixels[16*16*4];
    for (unsigned i=0;i<16*16;i++) {
        const float value=.5f;
        pixels[4*i]=pixels[4*i+1]=pixels[4*i+2]=value;
        pixels[4*i+3]=1;
    }
    pl_tex input=reference_texture(gpu,16,16,pixels),output=reference_texture(gpu,16,16,NULL);
    struct pl_frame frame=reference_frame(input,16,16);
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    *av_dovi_get_ext(m,1)=(AVDOVIDmData){.level=6,.l6={.max_luminance=1000}};
    struct dvbridge_hdr10_session session;
    assert(dvbridge_hdr10_session_init(&session,m,bytes));
    const struct dvbridge_geometry g={16,16,0,0,16,16,16,16};
    struct dvbridge_identity id={4,5,6};
    const struct dvbridge_identity wrong={4,99,6};
    float a[16*16*4],b[16*16*4],peak=-1;
    assert(dvbridge_render_hdr10_direct(r,&session,&frame,m,bytes,0,0,g,output,false,false,16));
    reference_read(gpu,output,0,0,16,16,a);
    assert(dvbridge_render_commit(r));

    dvbridge_renderer_begin_studio_peak(r,&id);
    assert(dvbridge_render_hdr10_direct(r,&session,&frame,m,bytes,0,0,g,output,false,false,16));
    glFinish();
    assert(dvbridge_renderer_read_studio_peak(r,&id,&peak));
    assert(peak>0 && peak<=1000);
    assert(!dvbridge_renderer_read_studio_peak(r,&wrong,&peak));
    float mapped=-1;
    assert(dvbridge_renderer_read_studio_output_peak(r,&id,&mapped) && fabsf(mapped-peak)<.001f);
    assert(!dvbridge_renderer_read_studio_output_peak(r,&wrong,&mapped));
    reference_read(gpu,output,0,0,16,16,b);
    assert(!memcmp(a,b,sizeof(a)));
    assert(dvbridge_render_commit(r));
    dvbridge_renderer_begin_studio_peak(r,NULL);
    assert(!dvbridge_renderer_read_studio_peak(r,&id,&peak));
    assert(!dvbridge_renderer_read_studio_output_peak(r,&id,&mapped));

    // Calibrated Dolby Vision -> HDR10 still samples its own target hook.
    struct dvbridge_policy expert=reference_policy();
    expert.revision=id.revision;
    ++id.picture;
    assert(dvbridge_render_hdr10_policy_direct(r,&expert,&id,&frame,m,bytes,0,0,g,output,false,false,16));
    reference_read(gpu,output,0,0,16,16,a);
    assert(dvbridge_render_policy_commit(r,&id,output));
    ++id.picture;
    dvbridge_renderer_begin_studio_peak(r,&id);
    assert(dvbridge_render_hdr10_policy_direct(r,&expert,&id,&frame,m,bytes,0,0,g,output,false,false,16));
    glFinish();
    assert(dvbridge_renderer_read_studio_peak(r,&id,&peak) && peak>0 && peak<=expert.tv.peak_nits);
    reference_read(gpu,output,0,0,16,16,b);
    assert(!memcmp(a,b,sizeof(a)));
    assert(dvbridge_render_policy_commit(r,&id,output));
    dvbridge_renderer_begin_studio_peak(r,NULL);

    // Direct and staged DV -> SDR measure final display-linear light, not
    // the reconstructed PQ backing or the authored RPU scene metadata.
    struct dvbridge_policy sdr={.revision=id.revision,.mode=DVBRIDGE_MODE_SDR,
        .sdr={.preset=DVBRIDGE_SDR_CUSTOM,.peak_nits=200,.gamma=2.2,.gamut=DVBRIDGE_GAMUT_BT2020}};
    frame.repr.alpha=PL_ALPHA_NONE;
    ++id.picture;
    assert(dvbridge_render_sdr_policy_direct_curve(r,&sdr,&id,&frame,m,bytes,0,0,g,output,false,false,16,NULL));
    reference_read(gpu,output,0,0,16,16,a);
    assert(dvbridge_render_policy_commit(r,&id,output));
    ++id.picture;
    dvbridge_renderer_begin_studio_peak(r,&id);
    assert(dvbridge_render_sdr_policy_direct_curve(r,&sdr,&id,&frame,m,bytes,0,0,g,output,false,false,16,NULL));
    glFinish();
    assert(dvbridge_renderer_read_studio_peak(r,&id,&peak) && peak>0 && peak<=200);
    reference_read(gpu,output,0,0,16,16,b);
    assert(!memcmp(a,b,sizeof(a)));
    assert(dvbridge_render_policy_commit(r,&id,output));
    dvbridge_renderer_begin_studio_peak(r,NULL);
    ++id.picture;
    dvbridge_renderer_begin_studio_peak(r,&id);
    assert(dvbridge_render_sdr_policy_rgb(r,&sdr,&id,&frame,m,bytes,0,0,g));
    assert(dvbridge_render_sdr_policy_resolve(r,output,false,false,16));
    glFinish();
    float staged=-1;
    assert(dvbridge_renderer_read_studio_peak(r,&id,&staged) && fabsf(staged-peak)<.3f);
    assert(dvbridge_renderer_read_studio_output_peak(r,&id,&mapped) && fabsf(mapped-staged)<.001f);
    assert(dvbridge_render_policy_commit(r,&id,output));
    dvbridge_renderer_begin_studio_peak(r,NULL);

    // Legacy SDR expansion has one native linear target before PQ; the
    // same picture's diagnostic must survive a repeat prepare.
    const struct dvbridge_policy expansion={.revision=id.revision,.mode=DVBRIDGE_MODE_HDR10_BASIC};
    frame.repr=pl_color_repr_rgb;
    frame.repr.levels=PL_COLOR_LEVELS_FULL;
    frame.color.primaries=PL_COLOR_PRIM_BT_709;
    frame.color.transfer=PL_COLOR_TRC_GAMMA24;
    ++id.picture;
    assert(dvbridge_render_sdr_hdr10_curve(r,&expansion,&id,&frame,0,g,NULL));
    reference_read(gpu,dvbridge_render_texture(r),0,0,16,16,a);
    dvbridge_render_policy_cancel(r);
    ++id.picture;
    dvbridge_renderer_begin_studio_peak(r,&id);
    assert(dvbridge_render_sdr_hdr10_curve(r,&expansion,&id,&frame,0,g,NULL));
    glFinish();
    assert(dvbridge_renderer_read_studio_peak(r,&id,&peak) && peak>0 && peak<=1000);
    dvbridge_renderer_begin_studio_peak(r,&id);
    assert(dvbridge_renderer_read_studio_peak(r,&id,&staged) && peak==staged);
    reference_read(gpu,dvbridge_render_texture(r),0,0,16,16,b);
    assert(!memcmp(a,b,sizeof(a)));
    dvbridge_renderer_begin_studio_peak(r,NULL);
    dvbridge_render_policy_cancel(r);

    // Non-neutral per-channel calibration separates raw and output luminance.
    ++id.picture;
    struct dvbridge_curve_config graded={.revision=id.revision,.output_hdr10=true,
        .target_nits=1000,.sdr_white_nits=203,.gamut=DVBRIDGE_GAMUT_BT2020,
        .profile_id=12,.profile_revision=1,.processing={.profile_id=12,.profile_revision=1,
            .mask=PL_CB1_TWEAK_BIT(PL_CB1_TWEAK_GREEN_GAIN),
            .values={[PL_CB1_TWEAK_GREEN_GAIN]=1.5f}}};
    dvbridge_renderer_begin_studio_peak(r,&id);
    assert(dvbridge_render_sdr_hdr10_curve(r,&expansion,&id,&frame,0,g,&graded));
    glFinish();
    assert(dvbridge_renderer_read_studio_peak(r,&id,&staged) && fabsf(staged-peak)<.001f);
    assert(dvbridge_renderer_read_studio_output_peak(r,&id,&mapped) && mapped>staged);
    reference_read(gpu,dvbridge_render_texture(r),8,8,1,1,b);
    float observed=.2627f*pl_hdr_rescale(PL_HDR_PQ,PL_HDR_NITS,b[0])+
        .6780f*pl_hdr_rescale(PL_HDR_PQ,PL_HDR_NITS,b[1])+
        .0593f*pl_hdr_rescale(PL_HDR_PQ,PL_HDR_NITS,b[2]);
    assert(fabsf(mapped-observed)<.2f);
    dvbridge_renderer_begin_studio_peak(r,NULL);

    dvbridge_renderer_destroy(r);
    pl_tex_destroy(gpu,&input);pl_tex_destroy(gpu,&output);
#ifdef CB1_HAS_HDR10_AI
    generated_peak(gpu);
#endif
    av_free(m);reference_gpu_destroy(&gl);
    puts("PASS managed peak A/B and picture identity");
}
