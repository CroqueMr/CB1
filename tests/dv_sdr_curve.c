/* SPDX-License-Identifier: MIT */
#include "reference_test.h"
#include "hdr10_expert_fixture.h"
#include "dvbridge_metadata.h"

static void image_row(pl_gpu gpu, pl_tex target, float row[32])
{
    reference_read(gpu,target,0,0,8,1,row);
}

// Read the renderer's quantized output without a second framebuffer conversion.
static void check_video_codes(const float *direct, const float *staged, unsigned bits, bool limited)
{
    const unsigned maximum=(1u<<bits)-1;
    const unsigned black=limited ? 16u<<(bits-8) : 0;
    const unsigned white=limited ? 235u<<(bits-8) : maximum;
    for (unsigned c=0;c<3;c++) {
        float low=0, high=0;
        for (unsigned i=0;i<64;i++) {
            const float a=direct[4*i+c]*maximum, b=staged[4*i+c]*maximum;
            assert(isfinite(a) && isfinite(b));
            // Only allow float representation error around the same integer code.
            const float code=roundf(a);
            assert(fabsf(a-code)<.001f && fabsf(b-code)<.001f);
            assert(code>=black && code<=white);
            if (i%8==0) low+=code;
            if (i%8==7) high+=code;
        }
        // Dither can move individual pixels inward. Each column must still
        // reproduce the exact endpoint when averaged over the eight rows.
        assert(lroundf(low/8)==black && lroundf(high/8)==white);
    }
}

// Render whole dither tiles. A column from a ramp alone has a different
// subset of thresholds for each input code and can appear non-monotonic.
static void check_pq_floor(pl_gpu gpu)
{
    enum { W=64, N=W*W };
    struct dvbridge_renderer *r=dvbridge_renderer_create(gpu);
    assert(r);
    const struct dvbridge_geometry g={W,W,0,0,W,W,W,W};
    struct dvbridge_policy policy={.revision=1,.mode=DVBRIDGE_MODE_SDR,
        .sdr={.preset=DVBRIDGE_SDR_CUSTOM,.peak_nits=200,.black_nits=.1,
              .gamma=2.2,.gamut=DVBRIDGE_GAMUT_BT709}};
    struct dvbridge_identity id={1,1,1};
    float input[N*4], direct[N*4], staged[N*4];
    pl_tex out=reference_texture(gpu,W,W,NULL);
    size_t bytes;
    AVDOVIMetadata *meta=expert_fixture(&bytes,false);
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
    for(int hdr=0;hdr<2;hdr++){
        if(hdr){av_freep(&meta);bytes=0;}
        unsigned last[3][2][3]={0};
        for(int level=0;level<=8;level++){
            for(int i=0;i<N;i++){
                input[4*i]=(256.f+level)/4095;
                input[4*i+1]=input[4*i+2]=2048.f/4095;
                input[4*i+3]=1;
            }
            pl_tex tex=reference_texture(gpu,W,W,input);
            struct pl_frame frame=reference_frame(tex,W,W);
            if(hdr){
                frame.color=pl_color_space_hdr10;
                frame.color.hdr.min_luma=.005f;
                frame.repr=(struct pl_color_repr){.levels=PL_COLOR_LEVELS_LIMITED,
                    .sys=PL_COLOR_SYSTEM_BT_2020_NC};
            }
            frame.repr.alpha=PL_ALPHA_NONE;
            frame.repr.bits=(struct pl_bit_encoding){.sample_depth=12,.color_depth=12};
            for(unsigned bits=8;bits<=12;bits+=2)for(int limited=0;limited<=1;limited++){
                const unsigned max=(1u<<bits)-1, black=limited ? 16u<<(bits-8) : 0;
                ++id.picture;
                assert(dvbridge_render_sdr_policy_direct_curve(r,&policy,&id,&frame,meta,bytes,
                    0,0,g,out,false,limited,bits,NULL));
                reference_read(gpu,out,0,0,W,W,direct);
                assert(dvbridge_render_policy_commit(r,&id,out));
                ++id.picture;
                assert(dvbridge_render_sdr_policy_rgb(r,&policy,&id,&frame,meta,bytes,0,0,g));
                assert(dvbridge_render_sdr_policy_resolve_curve(r,out,false,limited,bits,NULL));
                reference_read(gpu,out,0,0,W,W,staged);
                assert(dvbridge_render_policy_commit(r,&id,out));
                for(unsigned channel=0;channel<3;channel++){
                    unsigned sum=0;
                    for(unsigned i=channel;i<N*4;i+=4){
                        const long code=lroundf(direct[i]*max);
                        assert(code>=black && code==lroundf(staged[i]*max));
                        if(!level)assert(code==black);
                        sum+=code-black;
                    }
                    unsigned *prev=&last[(bits-8)/2][limited][channel];
                    if(level)assert(sum>*prev);
                    *prev=sum;
                }
            }
            pl_tex_destroy(gpu,&tex);
        }
    }
    pl_tex_destroy(gpu,&out);
    dvbridge_renderer_destroy(r);
}

int main(void)
{
    struct reference_gpu gl = reference_gpu_create();
    pl_gpu gpu = gl.gl->gpu;
    check_pq_floor(gpu);
    struct dvbridge_renderer *r = dvbridge_renderer_create(gpu);
    assert(r);
    float pixels[8*8*4];
    for (unsigned i=0; i<64; ++i) {
        const float sample = .11f * (i % 8);
        pixels[4*i] = pixels[4*i+1] = pixels[4*i+2] = sample;
        pixels[4*i+3] = 1;
    }
    pl_tex input = reference_texture(gpu,8,8,pixels);
    pl_tex output = reference_texture(gpu,8,8,NULL);
    struct pl_frame frame = reference_frame(input,8,8);
    frame.repr.alpha = PL_ALPHA_NONE;
    size_t bytes;
    AVDOVIMetadata *meta = expert_fixture(&bytes,false);
    const struct dvbridge_policy policy = {
        .revision=1, .mode=DVBRIDGE_MODE_SDR,
        .sdr={.preset=DVBRIDGE_SDR_CUSTOM,.peak_nits=200,.black_nits=.1,
              .gamma=2.2,.gamut=DVBRIDGE_GAMUT_BT2020},
    };
    const struct dvbridge_geometry geometry = {8,8,0,0,8,8,8,8};
    struct dvbridge_identity id = {1,1,1};
    const struct dvbridge_curve_config curve = {
        .revision=1, .source_hdr=true, .target_nits=200, .sdr_white_nits=200,
        .num_points=3, .points={{0,0},{150,50},{10000,200}},
    };
    assert(dvbridge_render_sdr_policy_direct_eligible(r,&policy,&id,&frame,meta,bytes,
        0,0,geometry,output,16));
    float a[32], b[32], again[32], resolved[32];
    assert(dvbridge_render_hdr10_policy_direct(r,&policy,&id,&frame,meta,bytes,
        0,0,geometry,output,false,false,16));
    image_row(gpu,output,a);
    assert(dvbridge_render_policy_commit(r,&id,output));
    ++id.picture;
    assert(dvbridge_render_sdr_policy_direct_curve(r,&policy,&id,&frame,meta,bytes,
        0,0,geometry,output,false,false,16,&curve));
    image_row(gpu,output,b);
    const struct dvbridge_hdr10_policy_output *pending=dvbridge_render_policy_output(r);
    assert(pending && pending->resolved && !pending->hdr10.max_luminance);
    assert(pending->container.transfer==PL_COLOR_TRC_GAMMA22 &&
           pending->container.primaries==PL_COLOR_PRIM_BT_2020 &&
           pending->container.hdr.max_luma==200 && pending->container.hdr.min_luma==.1f);
    assert(dvbridge_render_policy_commit(r,&id,output));
    assert(memcmp(a,b,sizeof(a)));
    for (unsigned i=1; i<8; ++i) {
        for (unsigned c=0;c<3;c++) {
            const float value=b[4*i+c];
            // The unquantized PQ round trip can overshoot white by two 16-bit steps.
            const float upper=i==7 ? 1.0f+2.0f/65535.0f : 1.0f;
            assert(isfinite(value) && value>=0 && value<=upper);
        }
    }
    ++id.picture;
    assert(dvbridge_render_sdr_policy_rgb(r,&policy,&id,&frame,meta,bytes,0,0,geometry));
    assert(dvbridge_render_sdr_policy_resolve_curve(r,output,false,false,16,&curve));
    image_row(gpu,output,resolved);
    for (unsigned i=0; i<32; ++i)
        assert(i%4==3 || fabsf(resolved[i]-b[i])<.001f);
    assert(dvbridge_render_policy_commit(r,&id,output));

    for (unsigned bits=8;bits<=12;bits+=2) {
        for (int limited=0;limited<=1;limited++) {
            float direct[8*8*4], staged[8*8*4];
            ++id.picture;
            assert(dvbridge_render_sdr_policy_direct_curve(r,&policy,&id,&frame,meta,bytes,
                0,0,geometry,output,false,limited,bits,&curve));
            reference_read(gpu,output,0,0,8,8,direct);
            assert(dvbridge_render_policy_commit(r,&id,output));

            ++id.picture;
            assert(dvbridge_render_sdr_policy_rgb(r,&policy,&id,&frame,meta,bytes,0,0,geometry));
            assert(dvbridge_render_sdr_policy_resolve_curve(r,output,false,limited,bits,&curve));
            reference_read(gpu,output,0,0,8,8,staged);
            check_video_codes(direct,staged,bits,limited);
            assert(dvbridge_render_policy_commit(r,&id,output));
        }
    }

    struct dvbridge_curve_config wrong=curve;
    wrong.target_nits=100;
    ++id.picture;
    assert(!dvbridge_render_sdr_policy_direct_curve(r,&policy,&id,&frame,meta,bytes,
        0,0,geometry,output,false,false,16,&wrong));
    assert(dvbridge_render_sdr_policy_rgb(r,&policy,&id,&frame,meta,bytes,0,0,geometry));
    assert(!dvbridge_render_sdr_policy_resolve_curve(r,output,false,false,16,&wrong));
    assert(dvbridge_render_sdr_policy_direct_curve(r,&policy,&id,&frame,meta,bytes,
        0,0,geometry,output,false,false,16,NULL));
    image_row(gpu,output,again);
    assert(!memcmp(a,again,sizeof(a)));
    assert(dvbridge_render_policy_commit(r,&id,output));

    struct dvbridge_curve_config tweaks=curve;
    tweaks.num_points=0;
    tweaks.processing.mask=PL_CB1_TWEAK_BIT(PL_CB1_TWEAK_EXPOSURE);
    tweaks.processing.values[PL_CB1_TWEAK_EXPOSURE]=1;
    tweaks.processing.quick=(struct pl_cb1_quick_tone){.black_nits=.1f,.white_nits=200,
        .peak_nits=200,.shadow_end_nits=200,.shadow_strength=.7f,.domain_nits=200};
    ++id.picture;
    assert(dvbridge_render_sdr_policy_direct_curve(r,&policy,&id,&frame,meta,bytes,
        0,0,geometry,output,false,false,16,&tweaks));
    image_row(gpu,output,b);
    assert(memcmp(a,b,sizeof a));
    assert(dvbridge_render_policy_commit(r,&id,output));
    ++id.picture;
    assert(dvbridge_render_sdr_policy_rgb(r,&policy,&id,&frame,meta,bytes,0,0,geometry));
    assert(dvbridge_render_sdr_policy_resolve_curve(r,output,false,false,16,&tweaks));
    image_row(gpu,output,resolved);
    for (unsigned i=0;i<32;i++)
        assert(i%4==3 || fabsf(resolved[i]-b[i])<.001f);
    assert(dvbridge_render_policy_commit(r,&id,output));

    // Auto uses the same mapper and yields identical pixels. A custom peak
    // must reach the mapper along with the same gamma, gamut and black level.
    struct dvbridge_curve_config preset=curve;
    preset.num_points=0;
    preset.conversion_preset=true;
    ++id.picture;
    assert(dvbridge_render_sdr_policy_direct_curve(r,&policy,&id,&frame,meta,bytes,
        0,0,geometry,output,false,false,16,&preset));
    image_row(gpu,output,again);
    assert(!memcmp(a,again,sizeof(a)));
    assert(dvbridge_render_policy_commit(r,&id,output));

    struct dvbridge_policy custom=policy;
    custom.sdr.peak_nits=80;
    preset.target_nits=preset.sdr_white_nits=80;
    ++id.picture;
    assert(dvbridge_render_sdr_policy_direct_curve(r,&custom,&id,&frame,meta,bytes,
        0,0,geometry,output,false,false,16,&preset));
    image_row(gpu,output,b);
    pending=dvbridge_render_policy_output(r);
    assert(pending->container.hdr.max_luma==80 && pending->container.hdr.min_luma==.1f &&
           pending->container.primaries==PL_COLOR_PRIM_BT_2020 &&
           pending->container.transfer==PL_COLOR_TRC_GAMMA22);
    assert(memcmp(a,b,sizeof(a)));
    assert(dvbridge_render_policy_commit(r,&id,output));
    ++id.picture;
    assert(dvbridge_render_sdr_policy_rgb(r,&custom,&id,&frame,meta,bytes,0,0,geometry));
    assert(dvbridge_render_sdr_policy_resolve_curve(r,output,false,false,16,&preset));
    image_row(gpu,output,resolved);
    for (unsigned i=0; i<32; ++i)
        assert(i%4==3 || fabsf(resolved[i]-b[i])<.001f);
    assert(dvbridge_render_policy_commit(r,&id,output));

    // The full HDR domain reaches the source mapper, then output filters can
    // change the same frame on both the direct and staged SDR paths.
    struct dvbridge_curve_config compressor=preset;
    compressor.compressor=(struct pl_cb1_compressor){100,4,.5f};
    ++id.picture;
    assert(dvbridge_render_sdr_policy_direct_curve(r,&custom,&id,&frame,meta,bytes,
        0,0,geometry,output,false,false,16,&compressor));
    image_row(gpu,output,again);
    assert(memcmp(again,b,sizeof b));
    assert(dvbridge_render_policy_commit(r,&id,output));

    compressor.compressor.ratio=8;
    compressor.processing.quick=(struct pl_cb1_quick_tone){.black_nits=.1f,.white_nits=80,
        .peak_nits=80,.domain_nits=80,.range_count=1,
        .ranges={{0,0,0,2,0,PL_CB1_TONAL_OFFSET}}};
    ++id.picture;
    assert(dvbridge_render_sdr_policy_direct_curve(r,&custom,&id,&frame,meta,bytes,
        0,0,geometry,output,false,false,16,&compressor));
    image_row(gpu,output,b);
    assert(memcmp(again,b,sizeof b));
    assert(dvbridge_render_policy_commit(r,&id,output));

    ++id.picture;
    assert(dvbridge_render_sdr_policy_rgb(r,&custom,&id,&frame,meta,bytes,0,0,geometry));
    assert(dvbridge_render_sdr_policy_resolve_curve(r,output,false,false,16,&compressor));
    image_row(gpu,output,resolved);
    for (unsigned i=0; i<32; ++i)
        assert(i%4==3 || (isfinite(b[i]) && b[i]>=0 && b[i]<=1 && fabsf(resolved[i]-b[i])<.001f));
    assert(dvbridge_render_policy_commit(r,&id,output));

    compressor.compressor.knee_stops=-1;
    assert(!dvbridge_render_sdr_policy_direct_curve(r,&custom,&id,&frame,meta,bytes,
        0,0,geometry,output,false,false,16,&compressor));

    struct dvbridge_curve_config dynamic = preset;
    dynamic.hdr_mapping = (struct pl_cb1_hdr_mapping){
        .mode=PL_CB1_BASE_DYNAMIC_COMPRESSION, .target_peak=80,
        .dynamic={.strength=.5f, .threshold_nits=50, .fallback_peak=1000}};
    frame.color.transfer = PL_COLOR_TRC_PQ;
    frame.color.hdr.max_cll = 1500;
    for (unsigned i=0; i<3; ++i) {
        frame.color.hdr.max_luma = i ? 4000 : 0;
        if (i == 2) {
            *av_dovi_get_ext(meta,2) = (AVDOVIDmData){.level=6,.l6={.max_luminance=3300}};
            meta->num_ext_blocks = 3;
        }
        ++id.picture;
        assert(dvbridge_render_sdr_policy_rgb(r,&custom,&id,&frame,meta,bytes,0,0,geometry));
        assert(dvbridge_render_sdr_policy_resolve_curve(r,output,false,false,16,&dynamic));
        float scene, fallback, average;
        assert(dvbridge_renderer_studio_dynamic_peak(r,&scene,&fallback,&average));
        assert(fallback == (i == 0 ? 1500 : i == 1 ? 4000 : 3300));
        assert(dvbridge_render_policy_commit(r,&id,output));
    }

    dvbridge_renderer_destroy(r);
    pl_tex_destroy(gpu,&output);
    pl_tex_destroy(gpu,&input);
    reference_gpu_destroy(&gl);
    av_free(meta);
    puts("PASS Dolby Vision SDR curve A/B/A, direct and resolve, fixed target");
}
