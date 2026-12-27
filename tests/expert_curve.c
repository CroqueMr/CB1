/* SPDX-License-Identifier: MIT */
#include "reference_test.h"
#include "hdr10_expert_fixture.h"
#include "cb1_hdr10_expert.h"

static unsigned passes;
bool __real_pl_render_image(pl_renderer renderer, const struct pl_frame *image,
                            const struct pl_frame *target, const struct pl_render_params *params);
bool __wrap_pl_render_image(pl_renderer renderer, const struct pl_frame *image,
                            const struct pl_frame *target, const struct pl_render_params *params)
{
    passes++;
    return __real_pl_render_image(renderer,image,target,params);
}

static float to_nits(float pq)
{
    return pl_hdr_rescale(PL_HDR_PQ,PL_HDR_NITS,pq);
}

static float to_pq(float nits)
{
    return pl_hdr_rescale(PL_HDR_NITS,PL_HDR_PQ,nits);
}

/* Independent neutral-axis scalar reference for the three-point fixture. */
static float expected_adjusted(const struct cb1_hdr10_expert_plan *scene, float plain)
{
    struct pl_tone_map_params reference = scene->tone;
    reference.function = &pl_tone_map_st2094_10;
    reference.hdr = (struct pl_hdr_metadata){0};
    reference.input_min = reference.input_avg = 0;
    reference.input_avg_present=false;
    reference.input_max = 1;
    const float x = to_nits(plain);
    const float floor = to_nits(reference.output_min);
    const float knee = to_nits(pl_tone_map_sample(to_pq(200),&reference));
    const float peak = to_nits(reference.output_max);
    const float mapped = x < knee ? floor + (80-floor) * (x-floor)/(knee-floor) :
        80 + 920 * (x-knee)/(peak-knee);
    return to_pq(fminf(peak,fmaxf(floor,mapped)));
}

static void read_row(pl_gpu gpu, pl_tex tex, float row[32])
{
    reference_read(gpu, tex, 0, 0, 8, 1, row);
}

static void render_curve(struct dvbridge_renderer *r, const struct dvbridge_policy *policy,
                         struct dvbridge_identity *id, const struct pl_frame *frame,
                         const void *dovi, size_t bytes, pl_tex target,
                         const struct dvbridge_curve_config *curve)
{
    const unsigned previous_passes = passes;
    const struct dvbridge_geometry geometry = {8, 8, 0, 0, 8, 8, 8, 8};
    if (curve) {
        assert(dvbridge_render_hdr10_policy_direct_curve(r, policy, id, frame, dovi, bytes,
            0, 0, geometry, target, false, false, 16, curve));
    } else {
        assert(dvbridge_render_hdr10_policy_direct(r, policy, id, frame, dovi, bytes,
            0, 0, geometry, target, false, false, 16));
    }
    assert(passes == previous_passes+1);
    const struct dvbridge_hdr10_policy_output *out = dvbridge_render_policy_output(r);
    assert(out && out->hdr10.max_luminance == (unsigned)ceil(policy->tv.peak_nits) &&
           out->hdr10.min_luminance == (unsigned)llround(policy->expert_black_nits*10000));
    assert(out->container.transfer == PL_COLOR_TRC_PQ &&
           out->nominal_target.primaries == (policy->tv.gamut==DVBRIDGE_GAMUT_P3_D65 ?
               PL_COLOR_PRIM_DISPLAY_P3 : PL_COLOR_PRIM_BT_2020));
    assert(dvbridge_render_policy_commit(r, id, target));
    id->picture++;
}

int main(void)
{
    struct reference_gpu gl = reference_gpu_create();
    pl_gpu gpu = gl.gl->gpu;
    struct dvbridge_renderer *r = dvbridge_renderer_create(gpu);
    assert(r);
    float pixels[8*8*4];
    for (unsigned i=0; i<64; ++i) {
        const float sample = .11f * (i % 8);
        pixels[4*i] = pixels[4*i+1] = pixels[4*i+2] = sample;
        pixels[4*i+3] = 1;
    }
    pl_tex input = reference_texture(gpu, 8, 8, pixels);
    pl_tex output = reference_texture(gpu, 8, 8, NULL);
    struct pl_frame frame = reference_frame(input, 8, 8);
    size_t bytes;
    AVDOVIMetadata *meta = expert_fixture(&bytes, false);
    const struct dvbridge_policy policy = {
        .revision=1, .mode=DVBRIDGE_MODE_HDR10_EXPERT,
        .tv={1000,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020},
        .expert_black_nits=.1, .expert_output_bits=16,
    };
    struct dvbridge_identity id = {1, 1, 1};
    // The actual HDR10 render entry points must retain the CM4 decision,
    // including the fallback composition path used when direct output fails.
    const struct dvbridge_geometry cm4_geometry={8,8,0,0,8,8,8,8};
    for(unsigned direct=0;direct<2;direct++){
        float baseline[32],current[32];
        const enum cb1_cmv40_mode modes[]={CB1_CMV40_DISABLED,CB1_CMV40_AUTO2,
            CB1_CMV40_ALWAYS,CB1_CMV40_DISABLED};
        for(unsigned i=0;i<4;i++){
            const struct cb1_cmv40_options options={.mode=modes[i],.tv_peak=1000,.headroom=20};
            dvbridge_renderer_set_cmv40(r,&options);
            if(direct)
                assert(dvbridge_render_hdr10_policy_direct(r,&policy,&id,&frame,meta,bytes,
                    0,0,cm4_geometry,output,false,false,16));
            else{
                assert(dvbridge_render_hdr10_policy_rgb(r,&policy,&id,&frame,meta,bytes,0,0,cm4_geometry));
                assert(dvbridge_render_hdr10_policy_resolve(r,output,false,false,16));
            }
            const struct dvbridge_hdr10_policy_output *receipt=dvbridge_render_policy_output(r);
            const enum cb1_cmv40_status expected=modes[i]?CB1_CMV40_APPEND:CB1_CMV40_OFF;
            assert(receipt && receipt->creative.cmv40_status==expected);
            assert(dvbridge_renderer_cmv40_status(r)==expected);
            read_row(gpu,output,current);
            if(!i)memcpy(baseline,current,sizeof baseline);
            else assert(!memcmp(baseline,current,sizeof baseline));
            assert(dvbridge_render_policy_commit(r,&id,output));
            id.picture++;
        }
    }

    const struct dvbridge_curve_config curve = {
        .revision=1, .source_hdr=true, .output_hdr10=true, .target_nits=1000,
        .sdr_white_nits=203, .num_points=3, .points={{0,0}, {200,80}, {10000,1000}},
    };
    float before[32], adjusted[32], trimmed[32], again[32], rgb[32];
    render_curve(r,&policy,&id,&frame,meta,bytes,output,NULL);
    read_row(gpu,output,before);
    struct cb1_hdr10_expert_plan plan;
    assert(cb1_hdr10_expert_prepare(&plan,&policy,meta,bytes,false));

    render_curve(r,&policy,&id,&frame,meta,bytes,output,&curve);
    read_row(gpu,output,adjusted);

    assert(memcmp(adjusted,before,sizeof(before)));
    assert(fabsf(adjusted[0]-before[0]) <= 1.f/65535);
    for (unsigned i=1; i<8; ++i) {

        assert(adjusted[4*i]>=adjusted[4*i-4]);
        const float expected = expected_adjusted(&plan,before[4*i]);
        const long expected_code = lroundf(expected*65535), actual_code = lroundf(adjusted[4*i]*65535);
        if (labs(expected_code-actual_code)>3)
            fprintf(stderr,"sample %u A %.4f nits B %.4f nits expected %.4f nits code delta %ld\n",
                i,to_nits(before[4*i]),to_nits(adjusted[4*i]),to_nits(expected),actual_code-expected_code);
        assert(labs(expected_code-actual_code)<=3);

        for (unsigned c=0; c<3; ++c)
            assert(isfinite(adjusted[4*i+c]) && adjusted[4*i+c]>=adjusted[0] &&
                   adjusted[4*i+c]<=before[28]+1.f/65535);
    }
    assert(dvbridge_render_hdr10_policy_rgb_curve(r,&policy,&id,&frame,meta,bytes,0,0,
        (struct dvbridge_geometry){8,8,0,0,8,8,8,8},&curve));
    assert(dvbridge_render_hdr10_policy_resolve(r,output,false,false,16));
    read_row(gpu,output,rgb);

    for (unsigned i=0; i<32; ++i) {
        const long codes = lroundf(adjusted[i]*65535) - lroundf(rgb[i]*65535);
        if (i%4!=3 && labs(codes)>1)
            fprintf(stderr, "direct/resolve channel %u: %.9f %.9f delta %ld\n",i,adjusted[i],rgb[i],codes);
        assert(i%4==3 || labs(codes)<=1);
    }

    av_dovi_get_ext(meta,1)->l2.trim_slope=3072;
    render_curve(r,&policy,&id,&frame,meta,bytes,output,&curve);
    read_row(gpu,output,trimmed);
    assert(memcmp(adjusted,trimmed,sizeof(adjusted)));
    assert(fabsf(adjusted[0]-trimmed[0]) <= 1.f/65535);

    av_dovi_get_ext(meta,1)->l2.trim_slope=2048;
    struct dvbridge_curve_config empty = curve;
    empty.num_points = 0;

    struct dvbridge_curve_config wrong_target = curve;
    wrong_target.target_nits=1200;
    const struct dvbridge_geometry geometry={8,8,0,0,8,8,8,8};
    assert(!dvbridge_render_hdr10_policy_direct_curve(r,&policy,&id,&frame,meta,bytes,
        0,0,geometry,output,false,false,16,&wrong_target));
    assert(!dvbridge_render_hdr10_policy_direct_curve(r,&policy,&id,&frame,meta,bytes,
        0,0,geometry,output,false,false,8,&curve));
    render_curve(r,&policy,&id,&frame,meta,bytes,output,&empty);
    read_row(gpu,output,again);
    assert(!memcmp(before,again,sizeof(before)));

    empty.processing.mask=PL_CB1_TWEAK_BIT(PL_CB1_TWEAK_EXPOSURE);
    empty.processing.values[PL_CB1_TWEAK_EXPOSURE]=1;
    render_curve(r,&policy,&id,&frame,meta,bytes,output,&empty);
    read_row(gpu,output,adjusted);
    assert(memcmp(adjusted,before,sizeof before));
    for(unsigned i=1;i<8;i++) {
        const float expected=1000*pl_cb1_processing_luma(&empty.processing,to_nits(before[4*i])/1000);
        assert(fabsf(adjusted[4*i]-to_pq(expected))<.0015f);
    }
    assert(dvbridge_render_hdr10_policy_rgb_curve(r,&policy,&id,&frame,meta,bytes,0,0,geometry,&empty));
    assert(dvbridge_render_hdr10_policy_resolve(r,output,false,false,16));
    read_row(gpu,output,rgb);
    for(unsigned i=0;i<32;i++)
        assert(i%4==3 || fabsf(adjusted[i]-rgb[i])<=2.f/65535);

    struct dvbridge_policy wide = policy;
    wide.tv.peak_nits=2300.125;
    empty.target_nits=(float)wide.tv.peak_nits;
    empty.black_nits=(float)wide.expert_black_nits;
    empty.gamut=wide.tv.gamut;
    empty.processing=(struct pl_cb1_processing){.quick={
        .black_nits=empty.black_nits,.white_nits=203,.peak_nits=1000,.shadow_end_nits=203,
        .shadow_strength=.7,.highlight_start_nits=400,.highlight_strength=.5,.domain_nits=empty.target_nits}};
    render_curve(r,&wide,&id,&frame,meta,bytes,output,NULL);
    read_row(gpu,output,before);
    render_curve(r,&wide,&id,&frame,meta,bytes,output,&empty);
    read_row(gpu,output,adjusted);
    assert(memcmp(adjusted,before,sizeof before));
    for(unsigned i=0;i<8;i++) {
        const double expected=quick_nits_reference(&empty.processing.quick,to_nits(before[4*i]));
        const long error=labs(lroundf(adjusted[4*i]*65535)-lroundf(to_pq(expected)*65535));
        assert(error<=4);
    }
    assert(dvbridge_render_hdr10_policy_rgb_curve(r,&wide,&id,&frame,meta,bytes,0,0,geometry,&empty));
    assert(dvbridge_render_hdr10_policy_resolve(r,output,false,false,16));
    read_row(gpu,output,rgb);
    for(unsigned i=0;i<32;i++) assert(i%4==3 || fabsf(adjusted[i]-rgb[i])<=2.f/65535);

    struct dvbridge_curve_config bad=empty;
    bad.processing.quick.domain_nits=2300;
    assert(!dvbridge_render_hdr10_policy_direct_curve(r,&wide,&id,&frame,meta,bytes,0,0,geometry,output,false,false,16,&bad));
    bad=empty;bad.processing.quick.black_nits=.2;
    assert(!dvbridge_render_hdr10_policy_rgb_curve(r,&wide,&id,&frame,meta,bytes,0,0,geometry,&bad));
    bad=empty;bad.black_nits=.2;
    assert(!dvbridge_render_hdr10_policy_rgb_curve(r,&wide,&id,&frame,meta,bytes,0,0,geometry,&bad));
    bad=empty;bad.gamut=DVBRIDGE_GAMUT_BT709;
    assert(!dvbridge_render_hdr10_policy_rgb_curve(r,&wide,&id,&frame,meta,bytes,0,0,geometry,&bad));
    bad=empty;bad.processing.quick.peak_nits=3000;
    assert(!dvbridge_render_hdr10_policy_rgb_curve(r,&wide,&id,&frame,meta,bytes,0,0,geometry,&bad));
    render_curve(r,&wide,&id,&frame,meta,bytes,output,NULL);
    read_row(gpu,output,again);
    assert(!memcmp(again,before,sizeof before));

    // Quantization only is separate from the common RGB-linear correction.
    for(unsigned bits=10;bits<=12;bits+=2)for(unsigned limited=0;limited<2;limited++){
        wide.expert_output_bits=bits;wide.expert_output_limited=limited;
        const unsigned prev=passes;
        assert(dvbridge_render_hdr10_policy_direct_curve(r,&wide,&id,&frame,meta,bytes,0,0,geometry,output,false,limited,bits,&empty));
        assert(passes==prev+1);
        read_row(gpu,output,adjusted);
        assert(dvbridge_render_policy_commit(r,&id,output));id.picture++;
        assert(dvbridge_render_hdr10_policy_rgb_curve(r,&wide,&id,&frame,meta,bytes,0,0,geometry,&empty));
        assert(dvbridge_render_hdr10_policy_resolve(r,output,false,limited,bits));
        read_row(gpu,output,rgb);
        const float maximum=(1u<<bits)-1;
        for(unsigned i=0;i<32;i++) assert(i%4==3 || labs(lroundf(adjusted[i]*maximum)-lroundf(rgb[i]*maximum))<=1);
        assert(dvbridge_render_policy_commit(r,&id,output));id.picture++;
    }
    assert(!dvbridge_render_hdr10_policy_direct_curve(r,&wide,&id,&frame,meta,bytes,0,0,geometry,output,false,false,8,&empty));
    // A true linear red-channel cap, not merely an intensity clip in IPT.
    // A small red bias in very bright source pixels leaves red above the
    // target after the chromatic mapper, so the target trim clamps it.
    const AVDOVIDmData saved_l1=*av_dovi_get_ext(meta,0);
    av_dovi_get_ext(meta,0)->l1.max_pq=2000;
    av_dovi_get_ext(meta,0)->l1.avg_pq=1000;
    for(unsigned i=7;i<64;i+=8) {
        pixels[4*i]=.951f;
        pixels[4*i+1]=pixels[4*i+2]=.95f;
    }
    pl_tex cap_input=reference_texture(gpu,8,8,pixels);
    struct pl_frame cap_frame=frame;
    cap_frame.planes[0].texture=cap_input;
    const double peaks[]={187.5,2500,120.25};
    for(unsigned t=0;t<sizeof peaks/sizeof peaks[0];t++){
        struct dvbridge_policy narrow=policy;
        narrow.tv.peak_nits=peaks[t];
        struct dvbridge_curve_config calibrated={.revision=id.revision,.source_hdr=true,.output_hdr10=true,
            .target_nits=peaks[t],.sdr_white_nits=peaks[t],.black_nits=.1,.gamut=wide.tv.gamut,
            .profile_id=72,.profile_revision=t+1};
        static const float grid[]={.2f,0,0,.8f,1,1};
        // Both endpoints are valid binary32 inputs, even one ULP apart.
        calibrated.processing=(struct pl_cb1_processing){.profile_id=72,.profile_revision=t+1,
            .lut_count=2,.lut=grid,.lut_min={t?nextafterf(1,0):.99998f,0,0},.lut_max={1,1,1}};
        render_curve(r,&narrow,&id,&cap_frame,meta,bytes,output,NULL);
        read_row(gpu,output,before);
        assert(fabsf(before[28]-to_pq(peaks[t]))<3.f/65535);
        assert(to_nits(before[4])<peaks[t]*.8);
        render_curve(r,&narrow,&id,&cap_frame,meta,bytes,output,&calibrated);
        read_row(gpu,output,adjusted);
        fprintf(stderr,"CLF cap %.2f nits, low %.6f high %.6f want %.6f\n",
            peaks[t],to_nits(adjusted[4]),to_nits(adjusted[28]),peaks[t]*.8);
        assert(fabsf(adjusted[28]-to_pq(peaks[t]*.8))<4.f/65535);
        assert(fabsf(adjusted[4]-to_pq(peaks[t]*.2))<4.f/65535);
        for(unsigned c=1;c<3;c++)assert(fabsf(adjusted[28+c]-before[28+c])<=2.f/65535);
        assert(dvbridge_render_hdr10_policy_rgb_curve(r,&narrow,&id,&cap_frame,meta,bytes,0,0,geometry,&calibrated));
        assert(dvbridge_render_hdr10_policy_resolve(r,output,false,false,16));
        read_row(gpu,output,rgb);
        for(unsigned i=0;i<32;i++)assert(i%4==3 || fabsf(adjusted[i]-rgb[i])<=2.f/65535);
        assert(dvbridge_render_policy_commit(r,&id,output));id.picture++;
    }
    pl_tex_destroy(gpu,&cap_input);
    *av_dovi_get_ext(meta,0)=saved_l1;

    // The manual P3 reference is graded in its own linear primaries, with
    // output conversion to BT.2020/PQ and a correctly paired FEL.
    wide.tv.gamut=empty.gamut=DVBRIDGE_GAMUT_P3_D65;
    wide.expert_output_bits=16;wide.expert_output_limited=false;
    av_dovi_get_header(meta)->disable_residual_flag=0;
    av_dovi_get_mapping(meta)->nlq_method_idc=AV_DOVI_NLQ_LINEAR_DZ;
    for(unsigned c=0;c<3;c++)av_dovi_get_mapping(meta)->nlq[c]=(AVDOVINLQParams){
        .vdr_in_max=2048,.nlq_offset=512,.linear_deadzone_slope=16};
    float el_samples[8*8*4];
    for(unsigned i=0;i<8*8*4;i++)el_samples[i]=(i%4==3)?1:513.f/1023;
    pl_tex el=reference_texture(gpu,8,8,el_samples);
    struct pl_frame enhancement=reference_frame(el,8,8);
    assert(!dvbridge_render_hdr10_policy_direct_curve(r,&wide,&id,&frame,meta,bytes,0,0,geometry,output,false,false,16,&empty));
    frame.enhancement_layer=&enhancement;
    assert(!dvbridge_render_hdr10_policy_direct_curve(r,&wide,&id,&frame,meta,bytes,0,1,geometry,output,false,false,16,&empty));
    render_curve(r,&wide,&id,&frame,meta,bytes,output,NULL);
    read_row(gpu,output,before);
    assert(dvbridge_render_hdr10_policy_rgb_curve(r,&wide,&id,&frame,meta,bytes,0,0,geometry,&empty));
    assert(dvbridge_render_policy_output(r)->fel_reconstructed);
    assert(dvbridge_render_hdr10_policy_resolve(r,output,false,false,16));
    read_row(gpu,output,rgb);
    render_curve(r,&wide,&id,&frame,meta,bytes,output,&empty);
    read_row(gpu,output,adjusted);
    assert(memcmp(before,adjusted,sizeof before));
    for(unsigned i=0;i<32;i++) assert(i%4==3 || fabsf(adjusted[i]-rgb[i])<=2.f/65535);
    render_curve(r,&wide,&id,&frame,meta,bytes,output,NULL);
    read_row(gpu,output,again);
    assert(!memcmp(before,again,sizeof before));
    pl_tex_destroy(gpu,&el);
    dvbridge_renderer_destroy(r);
    pl_tex_destroy(gpu,&output);
    pl_tex_destroy(gpu,&input);
    reference_gpu_destroy(&gl);
    av_free(meta);
    puts("PASS calibrated Dolby Vision HDR10 curve: A/B/A, floor, L2, direct/resolve");
}
